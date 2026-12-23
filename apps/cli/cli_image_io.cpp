#include "cli_image_io.hpp"

#include <opencv2/imgcodecs.hpp>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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
    } // namespace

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
        cv::Mat stored = cv::imread(path, cv::IMREAD_UNCHANGED);
        if (stored.empty()) {
            result.status = ImageLoadStatus::Undecodable;
            return result;
        }
        result.orientation = readExifOrientation(path);
        result.image = applyExifOrientation(stored, result.orientation);
        return result;
    }
} // namespace roadscript::cli
