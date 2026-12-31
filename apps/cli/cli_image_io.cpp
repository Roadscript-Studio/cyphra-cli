#include "cli_image_io.hpp"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string_view>
#include <vector>

namespace roadscript::cli {
    namespace {
        namespace fs = std::filesystem;

        // `grey` holds the file's samples, as they are at 8 bits and scaled exactly to 0..255 below that (the decoder
        // repeats their bits), so scaling the transparent sample the same way makes the comparison exact.
        cv::Mat greyWithTransparency(const cv::Mat &grey, int bitDepth, int transparentSample) {
            const int transparent = transparentSample * (255 / ((1 << bitDepth) - 1));
            cv::Mat out(grey.rows, grey.cols, CV_8UC4);
            for (int y = 0; y < grey.rows; ++y) {
                const std::uint8_t *in = grey.ptr<std::uint8_t>(y);
                cv::Vec4b *pixel = out.ptr<cv::Vec4b>(y);
                for (int x = 0; x < grey.cols; ++x) {
                    pixel[x] = cv::Vec4b(in[x], in[x], in[x], in[x] == transparent ? 0 : 255);
                }
            }
            return out;
        }

        // The decoder reads every BMP that has the 12-byte header of OS/2 1.x as grey: on that path it never looks at
        // the colours. The same palette and pixel rows behind the 40-byte Windows header are read in full, so such a
        // file is given that header, in memory. The decoder still does the decoding. Empty when it cannot be read.
        cv::Mat decodeOs2Bmp(const std::string &path) {
            std::ifstream in(path, std::ios::binary);
            std::array<unsigned char, 26> head{};
            if (!in.read(reinterpret_cast<char *>(head.data()), head.size())) {
                return {};
            }
            const auto get16 = [&head](std::size_t at) {
                return static_cast<std::uint32_t>(head[at] | head[at + 1] << 8);
            };
            const std::uint64_t pixelsAt = get16(10) | static_cast<std::uint64_t>(get16(12)) << 16;
            const std::uint32_t width = get16(18);
            const std::uint32_t height = get16(20);
            const std::uint32_t bits = get16(24);
            if (width == 0 || height == 0 || (bits != 1 && bits != 4 && bits != 8 && bits != 24 && bits != 32)) {
                return {};
            }
            const std::uint32_t entries = bits <= 8 ? 1u << bits : 0;
            std::array<unsigned char, 256 * 3> palette{};
            if (!in.read(reinterpret_cast<char *>(palette.data()), entries * 3)) {
                return {};
            }

            // Only the rows the size calls for are copied, or as many of their bytes as the file has.
            const std::uint64_t rowBytes = (static_cast<std::uint64_t>(width) * bits + 31) / 32 * 4;
            const std::uint64_t fileBytes = static_cast<std::uint64_t>(in.seekg(0, std::ios::end).tellg());
            const std::uint64_t pixelBytes =
                pixelsAt < fileBytes ? std::min(fileBytes - pixelsAt, rowBytes * height) : 0;
            const std::size_t rowsAt = 54 + entries * 4;
            if (!in || rowsAt + pixelBytes > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
                return {};
            }

            std::vector<unsigned char> windows(rowsAt + static_cast<std::size_t>(pixelBytes));
            const auto put32 = [&windows](std::size_t at, std::uint64_t value) {
                for (int i = 0; i < 4; ++i) {
                    windows[at + i] = static_cast<unsigned char>(value >> (8 * i));
                }
            };
            windows[0] = 'B';
            windows[1] = 'M';
            put32(2, windows.size());
            put32(10, rowsAt);
            put32(14, 40);
            put32(18, width);
            put32(22, height); // positive: bottom row first, as with the old header
            put32(26, 1 | bits << 16); // one plane
            for (std::uint32_t i = 0; i < entries; ++i) {
                std::copy_n(palette.data() + i * 3, 3, windows.data() + 54 + i * 4);
            }
            in.seekg(static_cast<std::streamoff>(pixelsAt));
            if (pixelBytes != 0 && !in.read(reinterpret_cast<char *>(windows.data() + rowsAt),
                                            static_cast<std::streamsize>(pixelBytes))) {
                return {};
            }
            return cv::imdecode(windows, cv::IMREAD_UNCHANGED);
        }

        // Behind a BMP header of less than 56 bytes the decoder does not read the colour masks: it hands over the four
        // stored bytes of each pixel as though they were blue, green, red and alpha. The colours are put in order in
        // that same buffer, three bytes to a pixel from the start of each row, so nothing as large as the picture is
        // allocated. The fourth byte is no part of such a picture.
        cv::Mat orderColours(cv::Mat pixels, const std::array<int, 3> &bytes) {
            for (int y = 0; y < pixels.rows; ++y) {
                std::uint8_t *row = pixels.ptr<std::uint8_t>(y);
                for (int x = 0; x < pixels.cols; ++x) {
                    const std::uint8_t *stored = row + 4 * x;
                    const std::uint8_t red = stored[bytes[0]];
                    const std::uint8_t green = stored[bytes[1]];
                    const std::uint8_t blue = stored[bytes[2]];
                    std::uint8_t *out = row + 3 * x;
                    out[0] = blue;
                    out[1] = green;
                    out[2] = red;
                }
            }
            // Three channels over the same memory, with the rows where they were.
            return pixels.reshape(1).colRange(0, pixels.cols * 3).reshape(3);
        }

        // The decoder hands over a colour PAM in the order the file stores it, red first, when every channel is kept;
        // every other format arrives blue first. Red and blue are exchanged in place, so nothing is allocated.
        void blueFirst(cv::Mat &pixels) {
            const int channels = pixels.channels();
            for (int y = 0; y < pixels.rows; ++y) {
                std::uint8_t *pixel = pixels.ptr<std::uint8_t>(y);
                for (int x = 0; x < pixels.cols; ++x, pixel += channels) {
                    std::swap(pixel[0], pixel[2]);
                }
            }
        }

        // Scales samples that end at `maximum` to 0..255, in place, as the decoder itself does for text-format PNM: the
        // result is rounded down, and a sample above the maximum counts as the maximum. True if any sample was above it.
        bool toFullRange(cv::Mat &pixels, int maximum) {
            std::array<std::uint8_t, 256> full{};
            for (int value = 0; value < 256; ++value) {
                full[value] = static_cast<std::uint8_t>(std::min(value, maximum) * 255 / maximum);
            }
            const int samples = pixels.cols * pixels.channels();
            bool above = false;
            for (int y = 0; y < pixels.rows; ++y) {
                std::uint8_t *row = pixels.ptr<std::uint8_t>(y);
                for (int i = 0; i < samples; ++i) {
                    above |= row[i] > maximum;
                    row[i] = full[row[i]];
                }
            }
            return above;
        }
    } // namespace

    bool isSupportedOutputPath(const std::string &path) {
        const std::string extension = fs::path(path).extension().string();
        // The image library picks its writer from the letters and digits after the last dot, in any case, so that part
        // of the name is what counts here as well.
        std::string format;
        for (std::size_t i = 1; i < extension.size() && std::isalnum(static_cast<unsigned char>(extension[i])); ++i) {
            format += static_cast<char>(std::tolower(static_cast<unsigned char>(extension[i])));
        }
        static constexpr std::array<std::string_view, 8> kWritable{
            "png", "apng", "jpg", "jpeg", "jpe", "webp", "bmp", "dib"};
        if (std::find(kWritable.begin(), kWritable.end(), format) == kWritable.end()) {
            return false;
        }
        try {
            return cv::haveImageWriter(path);
        } catch (const cv::Exception &) {
            return false;
        }
    }

    std::string unsupportedOutputMessage(const std::string &path) {
        return "cannot write " + path + ": unsupported output format. Supported formats: PNG, JPEG, WebP and BMP.";
    }

    int readExifOrientation(const std::string &path) {
        return inspectImage(path).source.orientation;
    }

    cv::Mat applyExifOrientation(const cv::Mat &image, int orientation) {
        cv::Mat out;
        switch (orientation) {
            case 2:
                cv::flip(image, out, 1);
                break;
            case 3:
                cv::rotate(image, out, cv::ROTATE_180);
                break;
            case 4:
                cv::flip(image, out, 0);
                break;
            case 5:
                cv::transpose(image, out);
                break;
            case 6:
                cv::rotate(image, out, cv::ROTATE_90_CLOCKWISE);
                break;
            case 7: {
                cv::Mat transposed;
                cv::transpose(image, transposed);
                cv::flip(transposed, out, -1);
                break;
            }
            case 8:
                cv::rotate(image, out, cv::ROTATE_90_COUNTERCLOCKWISE);
                break;
            default:
                return image;
        }
        return out;
    }

    bool jpegIsIncomplete(const std::string &path) {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            return false;
        }
        std::ifstream in(path, std::ios::binary);
        std::streambuf *buffer = in.rdbuf();
        const auto next = [buffer]() { return buffer->sbumpc(); };
        constexpr int kEnd = std::char_traits<char>::eof();
        if (next() != 0xFF || next() != 0xD8) {
            return false;
        }
        int marker = -1; // a marker code already read, while leaving compressed data
        while (true) {
            if (marker < 0) {
                int byte = next();
                while (byte != kEnd && byte != 0xFF) { // decoders skip stray bytes between segments
                    byte = next();
                }
                while (byte == 0xFF) {
                    byte = next();
                }
                if (byte == kEnd) {
                    return true;
                }
                marker = byte;
            }
            const int code = marker;
            marker = -1;
            if (code == 0xD9) {
                return false; // end of image
            }
            if (code == 0x00 || code == 0x01 || (code >= 0xD0 && code <= 0xD8)) {
                continue; // no length follows
            }
            const int high = next();
            const int low = next();
            if (high == kEnd || low == kEnd) {
                return true;
            }
            const int length = (high << 8) | low;
            if (length < 2) {
                return false; // malformed: left to the decoder
            }
            for (int i = 0; i < length - 2; ++i) {
                if (next() == kEnd) {
                    return true;
                }
            }
            if (code != 0xDA) {
                continue;
            }
            // Compressed data follows a start-of-scan segment, up to the next marker that is not a restart.
            while (marker < 0) {
                int byte = next();
                if (byte == kEnd) {
                    return true;
                }
                if (byte != 0xFF) {
                    continue;
                }
                while (byte == 0xFF) {
                    byte = next();
                }
                if (byte == kEnd) {
                    return true;
                }
                if (byte != 0x00 && !(byte >= 0xD0 && byte <= 0xD7)) {
                    marker = byte;
                }
            }
        }
    }

    LoadedImage loadOrientedImage(const std::string &path) {
        return loadOrientedImage(inspectImage(path));
    }

    LoadedImage loadOrientedImage(const ImageInspection &inspected) {
        const std::string &path = inspected.path;
        LoadedImage result;
        std::error_code ec;
        if (!fs::exists(path, ec)) {
            result.status = ImageLoadStatus::NotFound;
            return result;
        }
        if (!fs::is_regular_file(path, ec)) {
            result.status = ImageLoadStatus::NotAFile;
            return result;
        }
        const std::optional<std::array<int, 3>> &maskedBytes = inspected.source.maskedBytes;
        // Refused before anything the size of the picture is allocated: unusable BMP masks, and a PAM with a maximum
        // of 1, whose one byte a sample the decoder reads as one bit a sample.
        if ((maskedBytes && (*maskedBytes)[0] < 0) || isOneBitPam(inspected)) {
            result.status = ImageLoadStatus::Undecodable;
            return result;
        }
        // IMREAD_UNCHANGED keeps alpha and depth and never applies EXIF orientation itself, so it is applied once, here.
        // The codec libraries allocate with malloc, which the OpenCV and C++ failure hooks do not see. errno tells a
        // refused allocation apart from a file that cannot be decoded.
        errno = 0;
        cv::Mat stored = inspected.source.os2Header ? decodeOs2Bmp(path) : cv::imread(path, cv::IMREAD_UNCHANGED);
        if (stored.empty()) {
            result.status = errno == ENOMEM ? ImageLoadStatus::OutOfMemory : ImageLoadStatus::Undecodable;
            return result;
        }
        if (inspected.readable) {
            const bool changed = fileStamp(path) != inspected.stamp;
            const std::optional<ImageSize> &size = inspected.source.size;
            if (changed || (size && (static_cast<std::uint32_t>(stored.cols) != size->width ||
                                     static_cast<std::uint32_t>(stored.rows) != size->height))) {
                result.status = ImageLoadStatus::Inconsistent;
                return result;
            }
        }
        if (maskedBytes) {
            if (stored.type() != CV_8UC4) {
                result.status = ImageLoadStatus::Inconsistent;
                return result;
            }
            stored = orderColours(stored, *maskedBytes);
        }
        if (inspected.format == ImageFormat::Pam && stored.depth() == CV_8U && stored.channels() >= 3) {
            blueFirst(stored);
        }
        if (inspected.source.unscaledMaximum && stored.depth() == CV_8U) {
            result.samplesAboveMaximum = toFullRange(stored, *inspected.source.unscaledMaximum);
        }
        result.orientation = inspected.source.orientation;
        result.image = applyExifOrientation(stored, result.orientation);
        // The decoder returns a grey-scale PNG's samples alone and drops the value that tRNS makes transparent.
        const SourceMetadata &source = inspected.source;
        if (result.image.type() == CV_8UC1 && source.transparentGrey && source.bitsPerSample &&
            *source.bitsPerSample <= 8) {
            result.image = greyWithTransparency(result.image, *source.bitsPerSample, *source.transparentGrey);
        }
        return result;
    }
} // namespace roadscript::cli
