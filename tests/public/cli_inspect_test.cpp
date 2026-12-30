// What the header inspection reports, on files written byte by byte. Needs neither the Engine nor OpenCV.
#include "apps/cli/cli_image_inspect.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
namespace cli = roadscript::cli;

namespace {
    int gChecks = 0;
    int gFailures = 0;
    fs::path gDir;

    void check(bool ok, const std::string &what) {
        ++gChecks;
        if (!ok) {
            ++gFailures;
            std::cout << "[FAIL] " << what << "\n";
        }
    }

    std::string le(std::uint32_t value, int bytes) {
        std::string out;
        for (int i = 0; i < bytes; ++i) out += static_cast<char>(value >> (8 * i));
        return out;
    }

    std::string be32(std::uint32_t value) {
        std::string out;
        for (int i = 3; i >= 0; --i) out += static_cast<char>(value >> (8 * i));
        return out;
    }

    std::string chunk(const std::string &type, const std::string &data, bool badChecksum = false) {
        const std::string body = type + data;
        std::uint32_t crc = 0xffffffffu;
        for (const char c : body) {
            crc ^= static_cast<unsigned char>(c);
            for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
        }
        return be32(static_cast<std::uint32_t>(data.size())) + body + be32(crc ^ 0xffffffffu ^ (badChecksum ? 1u : 0u));
    }

    cli::ImageInspection inspect(const std::string &bytes) {
        const fs::path path = gDir / "picture";
        std::ofstream(path, std::ios::binary) << bytes;
        return cli::inspectImage(path.string());
    }

    std::string png(std::uint32_t width, std::uint32_t height, int colorType, const std::string &before = {},
                    const std::string &after = {}) {
        return std::string("\x89PNG\r\n\x1a\n", 8) +
            chunk("IHDR", be32(width) + be32(height) +
                              std::string{'\x08', static_cast<char>(colorType), '\0', '\0', '\0'}) +
            before + chunk("IDAT", "x") + after + chunk("IEND", {});
    }

    void testPng() {
        const cli::ImageInspection plain = inspect(png(640, 480, 2));
        check(plain.format == cli::ImageFormat::Png && plain.source.size && plain.source.size->width == 640 &&
                  plain.source.size->height == 480 && plain.decoded.channels == 3,
              "a PNG's size and channels");
        const std::string value{'\0', '\x07'};
        const auto seen = [&](const std::string &before, const std::string &after = {}) {
            return inspect(png(4, 4, 0, before, after)).source;
        };
        check(seen(chunk("tRNS", value)).transparentGrey == 7 && !seen(chunk("tRNS", value)).damagedTransparency,
              "a valid tRNS chunk");
        check(seen(chunk("tRNS", value, true)).damagedTransparency, "a tRNS chunk with a bad checksum");
        check(seen(chunk("tRNS", "x")).damagedTransparency, "a tRNS chunk of the wrong length");
        check(seen({}, chunk("tRNS", value)).damagedTransparency, "a tRNS chunk after the image data");
        check(!seen({}).damagedTransparency, "no tRNS chunk");
        check(!seen(chunk("tRNS", value, true) + chunk("tRNS", value)).damagedTransparency,
              "a damaged tRNS chunk before a valid one");
    }

    // A 32-bit BMP header with a long header and the four masks; no pixels are needed to inspect it.
    std::string bmp(std::uint32_t header, const std::array<std::uint32_t, 4> &masks) {
        std::string out = "BM" + le(0, 4) + le(0, 4) + le(14 + header, 4) + le(header, 4) + le(2, 4) + le(2, 4) +
                          le(1, 2) + le(32, 2) + le(3, 4) + std::string(20, '\0');
        for (const std::uint32_t mask : masks) out += le(mask, 4);
        out.resize(14 + header + 16, '\0');
        return out;
    }

    void testBmpMasks() {
        constexpr std::uint32_t r = 0x00ff0000, g = 0x0000ff00, b = 0x000000ff, a = 0xff000000;
        for (const std::uint32_t header : {56u, 108u, 124u}) {
            const std::string name = std::to_string(header) + "-byte header: ";
            const auto masked = [&](const std::array<std::uint32_t, 4> &masks) {
                return inspect(bmp(header, masks)).source;
            };
            const cli::SourceMetadata alpha = masked({r, g, b, a});
            check(!alpha.maskedBytes && alpha.transparency == true, name + "declared alpha");
            const cli::SourceMetadata none = masked({r, g, b, 0});
            check(none.maskedBytes == std::array<int, 3>{2, 1, 0} && none.transparency == false, name + "no alpha mask");
            for (const auto &bad : {std::array<std::uint32_t, 4>{0, g, b, a}, {r, 0, b, a}, {r, g, 0, a},
                                    {r, r, b, 0}, {0x00f0000f, g, 0x000f00f0, 0}, {r, g, b, b}, {r, g, b, 0x81000000}}) {
                const cli::SourceMetadata source = masked(bad);
                check(source.maskedBytes && (*source.maskedBytes)[0] < 0, name + "unusable masks");
            }
        }
    }

    void testStamp() {
        const fs::path path = gDir / "stamped";
        std::ofstream(path, std::ios::binary) << "first";
        const auto before = cli::fileStamp(path.string());
        check(before && before == cli::fileStamp(path.string()), "an untouched file keeps its stamp");
        const auto written = fs::last_write_time(path);
        std::ofstream(path, std::ios::binary) << "other"; // the same length
        fs::last_write_time(path, written);
        check(before != cli::fileStamp(path.string()), "a rewrite with the old time put back changes the stamp");
        check(!cli::fileStamp((gDir / "absent").string()), "no stamp for a file that is not there");
    }
} // namespace

int main() {
    gDir = fs::temp_directory_path() / ("rse-inspect-" + std::to_string(getpid()));
    fs::create_directories(gDir);
    testPng();
    testBmpMasks();
    testStamp();
    fs::remove_all(gDir);
    std::cout << "cli inspect: " << gChecks - gFailures << "/" << gChecks << " checks passed\n";
    return gFailures == 0 ? 0 : 1;
}
