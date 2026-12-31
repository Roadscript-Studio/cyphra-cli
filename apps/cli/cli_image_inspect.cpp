#include "cli_image_inspect.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sys/stat.h>
#include <vector>

// Each reader below follows the decoder that will later read the same file (OpenCV 5.1.0 and the libraries it bundles),
// so that the two agree about the picture's size.
namespace roadscript::cli {
    namespace {
        namespace fs = std::filesystem;

        constexpr std::size_t kMaxExifBytes = 1u << 20;
        constexpr int kMaxChunks = 100000; // PNG and WebP
        constexpr int kOrientationMarkers = 1024; // how far into a JPEG an EXIF block is looked for
        constexpr std::uint32_t kMaxSide = 0x7fffffffu;
        constexpr int kEnd = std::char_traits<char>::eof();

        std::uint32_t be32(const unsigned char *p) {
            return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | p[3];
        }

        std::uint32_t le16(const unsigned char *p) {
            return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8);
        }

        std::uint32_t le24(const unsigned char *p) {
            return le16(p) | (std::uint32_t(p[2]) << 16);
        }

        std::uint32_t le32(const unsigned char *p) {
            return le24(p) | (std::uint32_t(p[3]) << 24);
        }

        bool readAt(std::ifstream &in, std::uint64_t offset, unsigned char *out, std::size_t length) {
            in.clear();
            in.seekg(static_cast<std::streamoff>(offset));
            in.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(length));
            return static_cast<std::size_t>(in.gcount()) == length;
        }

        void setSize(ImageInspection &result, std::uint64_t width, std::uint64_t height) {
            if (width >= 1 && height >= 1 && width <= kMaxSide && height <= kMaxSide) {
                result.source.size =
                    ImageSize{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
            }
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

        int orientationFromChunk(std::ifstream &in, std::uint64_t at, std::size_t length) {
            if (length > kMaxExifBytes) {
                return 1;
            }
            std::vector<unsigned char> block(length);
            return readAt(in, at, block.data(), block.size()) ? orientationFromExifBlock(block) : 1;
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

        void inspectPng(std::ifstream &in, ImageInspection &result) {
            std::array<unsigned char, 29> start{}; // signature, then IHDR: length, type and 13 bytes of data
            if (!readAt(in, 0, start.data(), start.size()) || be32(start.data() + 8) != 13 ||
                std::memcmp(start.data() + 12, "IHDR", 4) != 0) {
                return;
            }
            setSize(result, be32(start.data() + 16), be32(start.data() + 20));
            const int depth = start[24];
            const int colorType = start[25];
            const bool knownDepth = depth == 1 || depth == 2 || depth == 4 || depth == 8 || depth == 16;
            result.source.progressive = start[28] == 1;
            switch (colorType) {
                case 0: result.source.color = ColorModel::Grey; break;
                case 2: result.source.color = ColorModel::Rgb; break;
                case 3: result.source.color = ColorModel::Palette; break;
                case 4: result.source.color = ColorModel::GreyAlpha; break;
                case 6: result.source.color = ColorModel::Rgba; break;
                default: break;
            }

            // Every step moves forward, so the file's length bounds the walk.
            std::uint64_t at = 8;
            std::array<unsigned char, 8> chunk{};
            std::uint32_t paletteEntries = 0;
            bool transparent = colorType == 4 || colorType == 6;
            bool imageData = false;
            bool exifSeen = false;
            bool damaged = false; // a tRNS chunk that was passed over
            for (int chunks = 0; chunks < kMaxChunks && readAt(in, at, chunk.data(), chunk.size()); ++chunks) {
                const std::uint32_t length = be32(chunk.data());
                const auto is = [&](const char *type) { return std::memcmp(chunk.data() + 4, type, 4) == 0; };
                if (is("IEND")) {
                    break;
                }
                if (is("IDAT")) {
                    imageData = true;
                } else if (is("eXIf") && !exifSeen) {
                    // Honoured wherever it is, before or after the image data.
                    exifSeen = true;
                    result.source.orientation = orientationFromChunk(in, at + 8, length);
                } else if (!imageData && is("acTL")) {
                    result.source.animated = true;
                } else if (!imageData && is("PLTE") && length <= 768 && length % 3 == 0) {
                    paletteEntries = length / 3;
                } else if (imageData && !transparent && is("tRNS")) {
                    damaged = true; // too late: it has to come before the image data
                } else if (!imageData && !transparent && is("tRNS")) {
                    const bool usable = (colorType == 0 && length == 2) || (colorType == 2 && length == 6) ||
                                        (colorType == 3 && length >= 1 && length <= paletteEntries);
                    std::vector<unsigned char> body(usable ? 4 + length + 4 : 0); // type, data, checksum
                    if (usable && readAt(in, at + 4, body.data(), body.size()) &&
                        pngChecksum(body.data(), 4 + length) == be32(body.data() + 4 + length)) {
                        transparent = true;
                        if (colorType == 0 && knownDepth) {
                            // Only the low bits that the depth has count, as the PNG specification requires.
                            result.source.transparentGrey =
                                static_cast<int>(((body[4] << 8) | body[5]) & ((1u << depth) - 1u));
                        }
                    } else {
                        damaged = true;
                    }
                }
                at += 12 + static_cast<std::uint64_t>(length);
            }

            result.source.damagedTransparency = damaged && !transparent;

            if (knownDepth && result.source.color != ColorModel::Unknown) {
                result.source.bitsPerSample = depth;
                result.source.transparency = transparent;
                result.decoded.channels = colorType == 0 ? 1 : (transparent ? 4 : 3);
                result.decoded.bytesPerSample = depth == 16 ? 2 : 1;
            }
        }

        // EXIF is looked for only near the start and only while the marker structure is intact.
        int orientationFromJpeg(std::ifstream &in) {
            std::uint64_t at = 2;
            std::array<unsigned char, 4> h{};
            for (int segments = 0; segments < kOrientationMarkers && readAt(in, at, h.data(), 2); ++segments) {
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

        // The frame header: one forward pass over the marker segments that come before the compressed data, stepping
        // over what the decoder steps over.
        void inspectJpeg(std::ifstream &in, ImageInspection &result) {
            std::streambuf *buffer = in.rdbuf();
            buffer->pubseekpos(2); // past the start-of-image marker
            const auto next = [buffer]() { return buffer->sbumpc(); };
            const auto skip = [buffer](std::streamoff count) {
                buffer->pubseekoff(count, std::ios::cur, std::ios::in);
            };

            int byte = next();
            while (byte != kEnd) {
                if (byte != 0xff) { // decoders skip stray bytes between segments
                    byte = next();
                    continue;
                }
                const int marker = next();
                if (marker == 0xff) { // fill byte
                    byte = marker;
                    continue;
                }
                if (marker == 0x00 || marker == 0x01 || (marker >= 0xd0 && marker <= 0xd8)) {
                    byte = next();
                    continue;
                }
                if (marker == kEnd || marker == 0xd9 || marker == 0xda) {
                    break;
                }
                const int high = next();
                const int low = next();
                if (high == kEnd || low == kEnd) {
                    break;
                }
                // An impossible length (below 2) leaves nothing to skip: the decoder carries on after it.
                std::streamoff remaining = std::max(((high << 8) | low) - 2, 0);

                const bool startOfFrame = marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 &&
                                          marker != 0xcc;
                if (startOfFrame && !result.source.bitsPerSample && remaining >= 6) {
                    std::array<char, 6> frame{}; // precision, height, width, number of components
                    if (buffer->sgetn(frame.data(), 6) != 6) {
                        break;
                    }
                    remaining -= 6;
                    const auto *f = reinterpret_cast<const unsigned char *>(frame.data());
                    setSize(result, (f[3] << 8) | f[4], (f[1] << 8) | f[2]);
                    result.source.bitsPerSample = f[0];
                    result.source.progressive = marker == 0xc2 || marker == 0xc6 || marker == 0xca || marker == 0xce;
                    result.source.transparency = false;
                    result.source.color = f[5] == 1 ? ColorModel::Grey
                                          : f[5] == 3 ? ColorModel::Rgb
                                          : f[5] == 4 ? ColorModel::Cmyk
                                                      : ColorModel::Unknown;
                    if (f[0] == 8) {
                        result.decoded.channels = f[5] > 1 ? 3 : 1;
                        result.decoded.bytesPerSample = 1;
                    }
                }
                skip(remaining);
                byte = next();
            }
        }

        // A WebP picture: usually a RIFF file, but the decoder also accepts the chunk or the lossless bitstream alone.
        bool looksLikeWebp(const unsigned char *h, std::size_t size) {
            if (size < 32) { // the decoder asks for this much
                return false;
            }
            if (std::memcmp(h, "RIFF", 4) == 0) {
                return std::memcmp(h + 8, "WEBP", 4) == 0;
            }
            return std::memcmp(h, "VP8 ", 4) == 0 || std::memcmp(h, "VP8L", 4) == 0 || (h[0] == 0x2f && h[4] >> 5 == 0);
        }

        void inspectWebp(std::ifstream &in, const unsigned char *h, ImageInspection &result) {
            const bool riff = std::memcmp(h, "RIFF", 4) == 0;
            const unsigned char *chunk = riff ? h + 12 : h;
            bool alpha = false;
            if (riff && std::memcmp(chunk, "VP8X", 4) == 0) {
                if (le32(chunk + 4) != 10) {
                    return;
                }
                alpha = (chunk[8] & 0x10) != 0;
                result.source.animated = (chunk[8] & 0x02) != 0;
                setSize(result, le24(chunk + 12) + 1u, le24(chunk + 15) + 1u); // the canvas
            } else if (std::memcmp(chunk, "VP8 ", 4) == 0) {
                const unsigned char *frame = chunk + 8;
                if ((frame[0] & 1) != 0 || std::memcmp(frame + 3, "\x9d\x01\x2a", 3) != 0) {
                    return;
                }
                setSize(result, le16(frame + 6) & 0x3fffu, le16(frame + 8) & 0x3fffu);
            } else {
                const unsigned char *stream = std::memcmp(chunk, "VP8L", 4) == 0 ? chunk + 8 : (riff ? nullptr : h);
                if (stream == nullptr || stream[0] != 0x2f) {
                    return;
                }
                const std::uint32_t bits = le32(stream + 1);
                if (bits >> 29 != 0) { // version
                    return;
                }
                alpha = ((bits >> 28) & 1u) != 0;
                setSize(result, (bits & 0x3fffu) + 1u, ((bits >> 14) & 0x3fffu) + 1u);
            }
            result.source.bitsPerSample = 8;
            result.source.color = alpha ? ColorModel::Rgba : ColorModel::Rgb;
            result.source.transparency = alpha;
            result.decoded.channels = alpha ? 4 : 3;
            result.decoded.bytesPerSample = 1;

            if (!riff) {
                return;
            }
            std::uint64_t at = 12;
            std::array<unsigned char, 8> head{};
            for (int chunks = 0; chunks < kMaxChunks && readAt(in, at, head.data(), head.size()); ++chunks) {
                const std::size_t length = le32(head.data() + 4);
                if (std::memcmp(head.data(), "EXIF", 4) == 0) {
                    result.source.orientation = orientationFromChunk(in, at + 8, length);
                    break;
                }
                at += 8 + static_cast<std::uint64_t>(length) + (length & 1);
            }
        }

        // The colour masks of a BI_BITFIELDS file with a 40- or 52-byte header are the 12 bytes from offset 54, and the
        // pixels start after them.
        std::array<int, 3> bmpMaskedBytes(std::ifstream &in, std::uint32_t headerSize, std::uint32_t pixelsAt) {
            constexpr std::array<int, 3> kUnusable{-1, -1, -1};
            std::array<unsigned char, 12> masks{};
            if ((headerSize != 40 && headerSize != 52) || pixelsAt < 54 + masks.size() ||
                !readAt(in, 54, masks.data(), masks.size())) {
                return kUnusable;
            }
            std::array<int, 3> bytes = kUnusable;
            for (int colour = 0; colour < 3; ++colour) {
                const std::uint32_t mask = le32(masks.data() + colour * 4);
                for (int i = 0; i < 4; ++i) {
                    if (mask == 0xFFu << (8 * i)) {
                        bytes[colour] = i;
                    }
                }
            }
            if (bytes[0] < 0 || bytes[1] < 0 || bytes[2] < 0 || bytes[0] == bytes[1] || bytes[0] == bytes[2] ||
                bytes[1] == bytes[2]) {
                return kUnusable;
            }
            return bytes;
        }

        // A header of 56 bytes or more holds red, green, blue and alpha masks from offset 54, which the decoder applies.
        // It ignores all of them when a colour mask is empty, and reads overlapping or broken ones as written, so such
        // files are not decoded. An empty alpha mask means the picture has no alpha channel.
        std::optional<std::array<int, 3>> bmpLongHeaderMasks(std::ifstream &in) {
            constexpr std::array<int, 3> kUnusable{-1, -1, -1};
            std::array<unsigned char, 16> bytes{};
            if (!readAt(in, 54, bytes.data(), bytes.size())) {
                return kUnusable;
            }
            std::uint32_t taken = 0;
            for (int channel = 0; channel < 4; ++channel) {
                const std::uint32_t mask = le32(bytes.data() + channel * 4);
                if (mask == 0) {
                    if (channel < 3) {
                        return kUnusable;
                    }
                    return std::array<int, 3>{2, 1, 0}; // the decoder hands over blue, green, red and an opaque byte
                }
                const std::uint32_t low = mask & (~mask + 1u);
                if ((mask & (mask + low)) != 0 || (mask & taken) != 0) { // bits with a gap, or bits used twice
                    return kUnusable;
                }
                taken |= mask;
            }
            return std::nullopt; // the decoder reads these as they are meant
        }

        void inspectBmp(std::ifstream &in, ImageInspection &result) {
            std::array<unsigned char, 34> h{};
            if (!readAt(in, 0, h.data(), 26)) {
                return;
            }
            const std::uint32_t headerSize = le32(h.data() + 14);
            std::int64_t width = 0;
            std::int64_t height = 0;
            std::uint32_t bits = 0;
            std::uint32_t compression = 0;
            if (headerSize == 12) {
                result.source.os2Header = true;
                width = le16(h.data() + 18);
                height = le16(h.data() + 20);
                bits = le32(h.data() + 22) >> 16;
            } else if (headerSize >= 36 && headerSize <= kMaxSide && readAt(in, 0, h.data(), h.size())) {
                width = static_cast<std::int32_t>(le32(h.data() + 18));
                height = static_cast<std::int32_t>(le32(h.data() + 22));
                bits = le32(h.data() + 26) >> 16;
                compression = le32(h.data() + 30);
            } else {
                return;
            }
            if (width > 0 && height != 0 && height != std::numeric_limits<std::int32_t>::min()) {
                setSize(result, static_cast<std::uint64_t>(width),
                        static_cast<std::uint64_t>(height < 0 ? -height : height)); // negative: top row first
            }
            if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) {
                return;
            }
            result.source.bitsPerSample = static_cast<int>(bits);
            result.decoded.bytesPerSample = 1;
            int channels = bits == 32 && compression != 0 ? 4 : 3;
            if (bits == 32 && compression == 3) {
                result.source.maskedBytes = headerSize < 56 ? bmpMaskedBytes(in, headerSize, le32(h.data() + 10))
                                                            : bmpLongHeaderMasks(in);
            }
            if (bits <= 8) {
                // Grey when every palette entry is, as the decoder judges it.
                result.source.color = ColorModel::Palette;
                std::uint32_t entries = 1u << bits;
                std::uint32_t entryBytes = 4;
                std::array<unsigned char, 1024> palette{};
                if (headerSize == 12) {
                    entryBytes = 3; // the old header gives every entry, in three bytes
                    if (!readAt(in, 26, palette.data(), entries * entryBytes)) {
                        return;
                    }
                } else {
                    std::array<unsigned char, 4> used{}; // how many entries the file gives; 0 means all
                    if (!readAt(in, 46, used.data(), used.size())) {
                        return;
                    }
                    entries = le32(used.data()) == 0 ? entries : le32(used.data());
                    if (entries > 256) {
                        return;
                    }
                    readAt(in, 14 + static_cast<std::uint64_t>(headerSize), palette.data(), entries * entryBytes);
                }
                channels = 1;
                for (std::uint32_t i = 0; i < (1u << bits); ++i) {
                    const unsigned char *entry = palette.data() + i * entryBytes;
                    if (entry[0] != entry[1] || entry[1] != entry[2]) {
                        channels = 3;
                    }
                }
            } else {
                result.source.color = channels == 4 ? ColorModel::Rgba : ColorModel::Rgb;
            }
            result.source.transparency = channels == 4;
            result.decoded.channels = channels;
            if (result.source.maskedBytes) { // the decoder hands over four bytes, but no alpha is declared
                result.source.color = ColorModel::Rgb;
                result.source.transparency = false;
            }
        }

        // A number in a PBM, PGM or PPM header, with blank space and "#" comments before it. The character that ends
        // the number is consumed, as the decoder consumes it.
        bool readNetpbmNumber(std::streambuf *buffer, std::uint32_t &value) {
            int code = buffer->sbumpc();
            while (code != kEnd && !std::isdigit(code)) {
                if (code == '#') {
                    do {
                        code = buffer->sbumpc();
                    } while (code != kEnd && code != '\n' && code != '\r');
                    code = buffer->sbumpc();
                } else if (std::isspace(code)) {
                    code = buffer->sbumpc();
                } else {
                    return false;
                }
            }
            std::uint64_t number = 0;
            while (code != kEnd && std::isdigit(code)) {
                number = number * 10 + static_cast<std::uint64_t>(code - '0');
                if (number > kMaxSide) {
                    return false;
                }
                code = buffer->sbumpc();
            }
            value = static_cast<std::uint32_t>(number);
            return code != kEnd;
        }

        void inspectPnm(std::ifstream &in, int kind, ImageInspection &result) {
            std::streambuf *buffer = in.rdbuf();
            buffer->pubseekpos(2);
            const bool bitmap = kind == 1 || kind == 4;
            const bool colour = kind == 3 || kind == 6;
            std::uint32_t width = 0;
            std::uint32_t height = 0;
            std::uint32_t maximum = 1;
            if (!readNetpbmNumber(buffer, width) || !readNetpbmNumber(buffer, height) ||
                (!bitmap && !readNetpbmNumber(buffer, maximum)) || maximum < 1 || maximum > 65535) {
                return;
            }
            setSize(result, width, height);
            result.source.bitsPerSample = bitmap ? 1 : (maximum > 255 ? 16 : 8);
            result.source.color = colour ? ColorModel::Rgb : ColorModel::Grey;
            result.source.transparency = false;
            result.decoded.channels = colour ? 3 : 1;
            result.decoded.bytesPerSample = maximum > 255 ? 2 : 1;
            if ((kind == 5 || kind == 6) && maximum < 255) {
                result.source.unscaledMaximum = static_cast<int>(maximum);
            }
        }

        // One line of a PAM header, split as the decoder splits it. False where the decoder would give up.
        bool readPamLine(std::streambuf *buffer, std::string &name, std::string &value) {
            constexpr std::size_t kName = 8;
            constexpr std::size_t kValue = 255;
            name.clear();
            value.clear();
            int code = buffer->sbumpc();
            // Blank space, including blank lines, is skipped.
            while (code != kEnd && std::isspace(code)) {
                code = buffer->sbumpc();
            }
            if (code == '#') {
                while (code != kEnd && code != '\n' && code != '\r') {
                    code = buffer->sbumpc();
                }
                return code != kEnd;
            }
            while (code != kEnd && !std::isspace(code) && name.size() < kName) {
                name.push_back(static_cast<char>(code));
                code = buffer->sbumpc();
            }
            // The decoder reads the name and the value as C strings, so a zero byte ends either of them.
            if (code == kEnd || !std::isspace(code) || (!name.empty() && name.front() == '\0')) {
                return false;
            }
            name.resize(std::min(name.size(), name.find('\0')));
            if (code == '\n' || code == '\r') {
                return true;
            }
            do {
                code = buffer->sbumpc();
            } while (code != kEnd && std::isspace(code));
            while (code != kEnd && code != '\n' && code != '\r' && value.size() < kValue) {
                value.push_back(static_cast<char>(code));
                code = buffer->sbumpc();
            }
            if (code != '\n' && code != '\r') {
                return false;
            }
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
                value.pop_back();
            }
            value.resize(std::min(value.size(), value.find('\0')));
            return true;
        }

        std::optional<std::uint32_t> pamNumber(const std::string &value) {
            std::uint64_t number = 0; // an empty value counts as 0, as the decoder counts it
            for (const char c : value) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    return std::nullopt;
                }
                number = number * 10 + static_cast<std::uint64_t>(c - '0');
                if (number >= kMaxSide) {
                    return std::nullopt;
                }
            }
            return static_cast<std::uint32_t>(number);
        }

        void inspectPam(std::ifstream &in, ImageInspection &result) {
            std::streambuf *buffer = in.rdbuf();
            buffer->pubseekpos(2);
            const int newline = buffer->sbumpc();
            if (newline != '\n' && newline != '\r') {
                return;
            }
            std::optional<std::uint32_t> width;
            std::optional<std::uint32_t> height;
            std::optional<std::uint32_t> depth;
            std::optional<std::uint32_t> maximum;
            std::string name;
            std::string value;
            while (true) {
                if (!readPamLine(buffer, name, value)) {
                    return;
                }
                if (name.empty() || name == "TUPLTYPE") {
                    continue;
                }
                if (name == "ENDHDR") {
                    break;
                }
                std::optional<std::uint32_t> *field = name == "WIDTH" ? &width
                                                      : name == "HEIGHT" ? &height
                                                      : name == "DEPTH" ? &depth
                                                      : name == "MAXVAL" ? &maximum
                                                                         : nullptr;
                if (field == nullptr || field->has_value()) { // unknown or repeated
                    return;
                }
                // The decoder accepts a negative MAXVAL and reads 8-bit samples, as for any maximum up to 255.
                const bool negative = field == &maximum && value.size() > 1 && value[0] == '-';
                *field = pamNumber(negative ? value.substr(1) : value);
                if (negative && field->has_value()) {
                    *field = 0;
                }
                if (!field->has_value()) {
                    return;
                }
            }
            if (!width || !height || !depth || !maximum || *maximum > 65535 || *depth < 1 || *depth > 4) {
                return;
            }
            setSize(result, *width, *height);
            result.source.bitsPerSample = *maximum == 1 ? 1 : (*maximum > 255 ? 16 : 8);
            result.source.color = *depth == 1 ? ColorModel::Grey
                                  : *depth == 2 ? ColorModel::GreyAlpha
                                  : *depth == 3 ? ColorModel::Rgb
                                                : ColorModel::Rgba;
            result.source.transparency = *depth == 2 || *depth == 4;
            result.decoded.channels = static_cast<int>(*depth);
            result.decoded.bytesPerSample = *maximum > 255 ? 2 : 1;
            if (*maximum > 1 && *maximum < 255) {
                result.source.unscaledMaximum = static_cast<int>(*maximum);
            }
        }
    } // namespace

    std::optional<ImageSize> ImageInspection::orientedSize() const {
        if (!source.size) {
            return std::nullopt;
        }
        return source.orientation >= 5 && source.orientation <= 8
            ? ImageSize{source.size->height, source.size->width}
            : *source.size;
    }

    std::optional<std::uint64_t> ImageInspection::pixelCount() const {
        if (!source.size) {
            return std::nullopt;
        }
        return std::uint64_t(source.size->width) * source.size->height; // both below 2^31
    }

    std::optional<std::uint64_t> ImageInspection::decodedBytes() const {
        const std::optional<std::uint64_t> pixels = pixelCount();
        if (!pixels || !decoded.channels || !decoded.bytesPerSample) {
            return std::nullopt;
        }
        const std::uint64_t perPixel = static_cast<std::uint64_t>(*decoded.channels) *
                                       static_cast<std::uint64_t>(*decoded.bytesPerSample);
        if (*pixels > std::numeric_limits<std::uint64_t>::max() / perPixel) {
            return std::nullopt;
        }
        return *pixels * perPixel;
    }

    std::optional<FileStamp> fileStamp(const std::string &path) {
        struct stat info{};
        if (::stat(path.c_str(), &info) != 0) {
            return std::nullopt;
        }
#if defined(__APPLE__)
        const struct timespec modified = info.st_mtimespec;
        const struct timespec changed = info.st_ctimespec;
#else
        const struct timespec modified = info.st_mtim;
        const struct timespec changed = info.st_ctim;
#endif
        return FileStamp{static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino),
                         static_cast<std::uint64_t>(info.st_size), modified.tv_sec, modified.tv_nsec,
                         changed.tv_sec, changed.tv_nsec};
    }

    ImageInspection inspectImage(const std::string &path) {
        ImageInspection result;
        result.path = path;
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            return result;
        }
        result.stamp = fileStamp(path);
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            return result;
        }
        result.readable = true;
        const std::uintmax_t bytes = fs::file_size(path, ec);
        result.fileBytes = ec ? 0 : static_cast<std::uint64_t>(bytes);

        std::array<unsigned char, 32> h{};
        in.read(reinterpret_cast<char *>(h.data()), static_cast<std::streamsize>(h.size()));
        const std::size_t got = static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0));
        in.clear();

        if (got >= 8 && std::memcmp(h.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
            result.format = ImageFormat::Png;
            inspectPng(in, result);
        } else if (got >= 3 && h[0] == 0xff && h[1] == 0xd8 && h[2] == 0xff) {
            result.format = ImageFormat::Jpeg;
            result.source.orientation = orientationFromJpeg(in);
            in.clear();
            inspectJpeg(in, result);
        } else if (got >= 2 && h[0] == 'B' && h[1] == 'M') {
            result.format = ImageFormat::Bmp;
            inspectBmp(in, result);
        } else if (got >= 3 && h[0] == 'P' && h[1] >= '1' && h[1] <= '6' && std::isspace(h[2])) {
            result.format = ImageFormat::Pnm;
            inspectPnm(in, h[1] - '0', result);
        } else if (got >= 3 && h[0] == 'P' && h[1] == '7' && std::isspace(h[2])) {
            result.format = ImageFormat::Pam;
            inspectPam(in, result);
        } else if (looksLikeWebp(h.data(), got)) {
            result.format = ImageFormat::Webp;
            inspectWebp(in, h.data(), result);
        }
        return result;
    }
} // namespace roadscript::cli
