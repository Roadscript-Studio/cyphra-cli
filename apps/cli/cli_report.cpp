#include "cli_report.hpp"

#include "cli_print.hpp"

#include "roadscript/watermark/api.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <system_error>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace roadscript::cli {
    namespace {
        // The protocol stores the message length in 16 bits.
        constexpr int kProtocolMaxMessageBytes = 65535;
        // Reading or processing files and images this large takes long enough to be worth naming.
        constexpr std::uintmax_t kSlowFileBytes = 5'000'000;
        constexpr long long kSlowPixels = 8'000'000;

        std::string oneDecimal(double value, const char *unit) {
            char text[48];
            std::snprintf(text, sizeof text, "%.1f %s", value, unit);
            return text;
        }
    } // namespace

    std::string formatFileSize(std::uintmax_t bytes) {
        if (bytes < 1000) {
            return std::to_string(bytes) + " bytes";
        }
        const double size = static_cast<double>(bytes);
        if (bytes < 1'000'000) {
            return oneDecimal(size / 1e3, "kB");
        }
        return bytes < 1'000'000'000 ? oneDecimal(size / 1e6, "MB") : oneDecimal(size / 1e9, "GB");
    }

    std::string formatMemorySize(std::uint64_t bytes) {
        constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
        constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
        char text[48];
        if (bytes < 1000 * kMiB) {
            const std::uint64_t mebibytes = bytes / kMiB + (bytes % kMiB != 0 ? 1 : 0);
            std::snprintf(text, sizeof text, "%llu MiB", static_cast<unsigned long long>((mebibytes + 9) / 10 * 10));
        } else {
            // Rounded up to a tenth, so that a figure is never given as smaller than it is.
            const std::uint64_t tenths = bytes / kGiB * 10 + (bytes % kGiB * 10 + kGiB - 1) / kGiB;
            std::snprintf(text, sizeof text, "%llu.%llu GiB", static_cast<unsigned long long>(tenths / 10),
                          static_cast<unsigned long long>(tenths % 10));
        }
        return text;
    }

    std::string formatMegapixels(long long pixels) {
        if (pixels > 0 && pixels < 5'000) {
            return "<0.01 MP";
        }
        char text[48];
        std::snprintf(text, sizeof text, "%.2f", static_cast<double>(pixels) / 1e6);
        std::string number = text;
        number.erase(number.find_last_not_of('0') + 1);
        if (!number.empty() && number.back() == '.') {
            number.pop_back();
        }
        return number + " MP";
    }

    std::string formatDimensions(int width, int height) {
        return std::to_string(width) + " \u00d7 " + std::to_string(height) + " (" +
               formatMegapixels(static_cast<long long>(width) * static_cast<long long>(height)) + ")";
    }

    std::string formatNumber(double value) {
        char text[48];
        std::snprintf(text, sizeof text, "%g", value);
        return text;
    }

    std::string formatCount(unsigned long long value) {
        std::string digits = std::to_string(value);
        for (std::size_t at = digits.size(); at > 3; at -= 3) {
            digits.insert(at - 3, ",");
        }
        return digits;
    }

    std::string formatCapacityUsed(long long requiredBits, long long capacityBits, bool emptyMessage, bool fits) {
        if (emptyMessage) {
            return "0%";
        }
        if (capacityBits <= 0) {
            return "not available";
        }
        const double percent = 100.0 * static_cast<double>(requiredBits) / static_cast<double>(capacityBits);
        if (!fits) {
            return std::to_string(std::max<long long>(101, static_cast<long long>(std::ceil(percent)))) + "%";
        }
        if (percent >= 100.0) {
            return "100%";
        }
        if (percent < 1.0) {
            return "<1%";
        }
        return std::to_string(std::min<long long>(99, std::llround(percent))) + "%";
    }

    std::uintmax_t fileSizeOrZero(const std::string &path) {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(path, ec);
        return ec ? 0 : size;
    }

    std::string displayPath(const std::string &path) {
        namespace fs = std::filesystem;
        if (path.empty()) {
            return path;
        }
        std::error_code ec;
        const fs::path given(path);
        const fs::path here = fs::current_path(ec);
        if (ec) {
            return path;
        }
        // Only the folder is resolved, so that a symbolic link keeps its own name.
        const fs::path absolute = fs::absolute(given, ec);
        if (ec) {
            return path;
        }
        const fs::path folder = fs::weakly_canonical(absolute.parent_path(), ec);
        if (ec) {
            return path;
        }
        const fs::path resolved = folder / absolute.filename();
        const fs::path relative = resolved.lexically_relative(here);
        if (!relative.empty() && *relative.begin() != "..") {
            return relative.string();
        }
        return given.is_absolute() ? path : resolved.string();
    }

    void printImageRows(std::ostream &out, const std::string &path, int width, int height) {
        printKeyValue(out, "Input", displayPath(path));
        printKeyValue(out, "Dimensions", formatDimensions(width, height));
        if (const std::uintmax_t bytes = fileSizeOrZero(path); bytes != 0) {
            printKeyValue(out, "File size", formatFileSize(bytes));
        }
    }

    ClassicCapacity classicCapacity(int width, int height, bool keyedShuffle) {
        ClassicCapacity capacity;
        capacity.totalBits = roadscript::watermark::capacityBitsForBGRA(width, height, keyedShuffle);
        capacity.totalBytes = capacity.totalBits / 8;
        capacity.overheadBytes = roadscript::watermark::planClassicMessage(std::string(), false).requiredBytes;
        capacity.maxMessageBytes =
            std::clamp(capacity.totalBytes - capacity.overheadBytes, 0, kProtocolMaxMessageBytes);
        return capacity;
    }

    Stages::Stages(const CommonOptions &options) {
#if defined(_WIN32)
        const bool terminal = _isatty(2) != 0;
#else
        const bool terminal = isatty(STDERR_FILENO) != 0;
#endif
        interactive_ = terminal && !options.json && !options.inWorkflow;
    }

    void Stages::reading(std::uintmax_t fileBytes) const {
        if (interactive_ && fileBytes >= kSlowFileBytes) {
            std::cerr << "Reading image...\n";
        }
    }

    void Stages::setImage(int width, int height) {
        large_ = static_cast<long long>(width) * static_cast<long long>(height) >= kSlowPixels;
    }

    void Stages::begin(const char *stage) const {
        if (interactive_ && large_) {
            std::cerr << stage << "...\n";
        }
    }
} // namespace roadscript::cli
