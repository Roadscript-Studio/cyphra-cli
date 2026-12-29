#include "cli_image_io.hpp"

#include <opencv2/imgcodecs.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace roadscript::cli {
    namespace {
        namespace fs = std::filesystem;

        constexpr std::size_t kMaxExifBytes = 1u << 20;

        std::uint32_t be32(const unsigned char *p) {
            return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | p[3];
        }

        std::uint32_t le32(const unsigned char *p) {
            return (std::uint32_t(p[3]) << 24) | (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[1]) << 8) | p[0];
        }

        bool readAt(std::ifstream &in, std::uint64_t offset, unsigned char *out, std::size_t length) {
            in.clear();
            in.seekg(static_cast<std::streamoff>(offset));
            in.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(length));
            return static_cast<std::size_t>(in.gcount()) == length;
        }

        // Orientation from a TIFF structure (the body of an EXIF block), with every offset bounds-checked.
        int orientationFromTiff(const unsigned char *data, std::size_t size) {
            if (size < 8) {
                return 1;
            }
            const bool little = data[0] == 'I' && data[1] == 'I';
            if (!little && !(data[0] == 'M' && data[1] == 'M')) {
                return 1;
            }
            const auto u16 = [&](std::size_t at) -> std::uint32_t {
                return little ? data[at] | (data[at + 1] << 8) : (data[at] << 8) | data[at + 1];
            };
            const auto u32 = [&](std::size_t at) { return little ? le32(data + at) : be32(data + at); };
            if (u16(2) != 42) {
                return 1;
            }
            const std::size_t ifd = u32(4);
            if (ifd > size - 2) {
                return 1;
            }
            const std::size_t count = u16(ifd);
            for (std::size_t i = 0; i < count; ++i) {
                const std::size_t entry = ifd + 2 + i * 12;
                if (entry + 12 > size) {
                    break;
                }
                if (u16(entry) == 0x0112) {
                    const std::uint32_t type = u16(entry + 2);
                    const std::uint32_t value = type == 4 ? u32(entry + 8) : u16(entry + 8);
                    return (type == 3 || type == 4) && value >= 1 && value <= 8 ? static_cast<int>(value) : 1;
                }
            }
            return 1;
        }

        // An EXIF block may or may not begin with the "Exif\0\0" marker used inside JPEG files.
        int orientationFromExifBlock(const std::vector<unsigned char> &block) {
            const bool marked = block.size() >= 6 && std::memcmp(block.data(), "Exif\0\0", 6) == 0;
            const std::size_t skip = marked ? 6 : 0;
            return orientationFromTiff(block.data() + skip, block.size() - skip);
        }

        int orientationFromJpeg(std::ifstream &in) {
            std::uint64_t at = 2;
            std::array<unsigned char, 4> h{};
            for (int segments = 0; segments < 1024 && readAt(in, at, h.data(), 2); ++segments) {
                if (h[0] != 0xff) {
                    return 1;
                }
                const unsigned char marker = h[1];
                if (marker == 0xff) {
                    ++at;
                    continue;
                }
                if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) {
                    at += 2;
                    continue;
                }
                if (marker == 0xd9 || marker == 0xda || !readAt(in, at + 2, h.data() + 2, 2)) {
                    return 1;
                }
                const std::size_t length = (std::size_t(h[2]) << 8) | h[3];
                if (length < 2) {
                    return 1;
                }
                if (marker == 0xe1 && length >= 8) {
                    std::vector<unsigned char> block(length - 2);
                    if (!readAt(in, at + 4, block.data(), block.size())) {
                        return 1;
                    }
                    if (std::memcmp(block.data(), "Exif\0\0", 6) == 0) {
                        return orientationFromExifBlock(block);
                    }
                }
                at += 2 + length;
            }
            return 1;
        }

        int orientationFromPng(std::ifstream &in) {
            std::uint64_t at = 8;
            std::array<unsigned char, 8> h{};
            for (int chunks = 0; chunks < 100000 && readAt(in, at, h.data(), h.size()); ++chunks) {
                const std::size_t length = be32(h.data());
                if (std::memcmp(h.data() + 4, "eXIf", 4) == 0) {
                    if (length > kMaxExifBytes) {
                        return 1;
                    }
                    std::vector<unsigned char> block(length);
                    return readAt(in, at + 8, block.data(), block.size()) ? orientationFromExifBlock(block) : 1;
                }
                if (std::memcmp(h.data() + 4, "IEND", 4) == 0) {
                    return 1;
                }
                at += 12 + static_cast<std::uint64_t>(length);
            }
            return 1;
        }

        int orientationFromWebp(std::ifstream &in) {
            std::uint64_t at = 12;
            std::array<unsigned char, 8> h{};
            for (int chunks = 0; chunks < 100000 && readAt(in, at, h.data(), h.size()); ++chunks) {
                const std::size_t length = le32(h.data() + 4);
                if (std::memcmp(h.data(), "EXIF", 4) == 0) {
                    if (length > kMaxExifBytes) {
                        return 1;
                    }
                    std::vector<unsigned char> block(length);
                    return readAt(in, at + 8, block.data(), block.size()) ? orientationFromExifBlock(block) : 1;
                }
                at += 8 + static_cast<std::uint64_t>(length) + (length & 1);
            }
            return 1;
        }
        // The checksum PNG puts after each chunk, over its type and data.
        std::uint32_t pngChecksum(const unsigned char *data, std::size_t size) {
            std::uint32_t crc = 0xffffffffu;
            for (std::size_t i = 0; i < size; ++i) {
                crc ^= data[i];
                for (int bit = 0; bit < 8; ++bit) {
                    crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
                }
            }
            return crc ^ 0xffffffffu;
        }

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
    } // namespace

    std::optional<PngHeader> readPngHeader(const std::string &path) {
        std::ifstream in(path, std::ios::binary);
        std::array<unsigned char, 29> start{}; // signature, then IHDR: length, type and 13 bytes of data
        if (!in || !readAt(in, 0, start.data(), start.size()) ||
            std::memcmp(start.data(), "\x89PNG\r\n\x1a\n", 8) != 0 || std::memcmp(start.data() + 12, "IHDR", 4) != 0) {
            return std::nullopt;
        }
        PngHeader header;
        header.bitDepth = start[24];
        header.colorType = start[25];
        const int depth = header.bitDepth;
        if (header.colorType != 0 || (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16)) {
            return header;
        }
        // tRNS comes before the image data. Every step moves forward, so the file's length bounds the walk.
        std::uint64_t at = 8;
        std::array<unsigned char, 8> chunk{};
        while (readAt(in, at, chunk.data(), chunk.size())) {
            const std::uint32_t length = be32(chunk.data());
            if (std::memcmp(chunk.data() + 4, "IDAT", 4) == 0 || std::memcmp(chunk.data() + 4, "IEND", 4) == 0) {
                break;
            }
            if (std::memcmp(chunk.data() + 4, "tRNS", 4) == 0 && length == 2) {
                std::array<unsigned char, 10> body{}; // type, two bytes of data, checksum
                if (!readAt(in, at + 4, body.data(), body.size())) {
                    break;
                }
                if (pngChecksum(body.data(), 6) == be32(body.data() + 6)) {
                    // Only the low bits that the depth has count, as the PNG specification requires.
                    header.transparentGrey = static_cast<int>(((body[4] << 8) | body[5]) & ((1u << depth) - 1u));
                    break;
                }
            }
            at += 12 + static_cast<std::uint64_t>(length);
        }
        return header;
    }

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
        std::ifstream in(path, std::ios::binary);
        std::array<unsigned char, 12> h{};
        if (!in || !readAt(in, 0, h.data(), h.size())) {
            return 1;
        }
        if (h[0] == 0xff && h[1] == 0xd8) {
            return orientationFromJpeg(in);
        }
        if (std::memcmp(h.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
            return orientationFromPng(in);
        }
        if (std::memcmp(h.data(), "RIFF", 4) == 0 && std::memcmp(h.data() + 8, "WEBP", 4) == 0) {
            return orientationFromWebp(in);
        }
        return 1;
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
        // IMREAD_UNCHANGED keeps alpha and depth and never applies EXIF orientation itself, so it is applied once, here.
        // The codec libraries allocate with malloc, which the OpenCV and C++ failure hooks do not see. errno tells a
        // refused allocation apart from a file that cannot be decoded.
        errno = 0;
        cv::Mat stored = cv::imread(path, cv::IMREAD_UNCHANGED);
        if (stored.empty()) {
            result.status = errno == ENOMEM ? ImageLoadStatus::OutOfMemory : ImageLoadStatus::Undecodable;
            return result;
        }
        result.orientation = readExifOrientation(path);
        result.image = applyExifOrientation(stored, result.orientation);
        // The decoder returns a grey-scale PNG's samples alone and drops the value that tRNS makes transparent.
        if (result.image.type() == CV_8UC1) {
            const std::optional<PngHeader> png = readPngHeader(path);
            if (png && png->transparentGrey && png->bitDepth <= 8) {
                result.image = greyWithTransparency(result.image, png->bitDepth, *png->transparentGrey);
            }
        }
        return result;
    }
} // namespace roadscript::cli
