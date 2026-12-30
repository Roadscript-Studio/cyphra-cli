#pragma once

#include "cli_types.hpp"

#include <cstdint>
#include <iosfwd>
#include <memory>
#include <string>

// What the command handlers report: sizes in the units people know, message capacity, and which stage is running.
namespace roadscript::cli {
    // Memory in binary units, rounded up: "380 MiB", "1.6 GiB".
    std::string formatMemorySize(std::uint64_t bytes);
    // Decimal units, as file managers show them.
    std::string formatFileSize(std::uintmax_t bytes);
    // "1.92 MP", "12 MP": at most two decimals, without trailing zeros.
    std::string formatMegapixels(long long pixels);
    // "1600 \u00d7 1200 (1.92 MP)"
    std::string formatDimensions(int width, int height);
    // "30", "22.5": no trailing zeros.
    std::string formatNumber(double value);
    // "24,000,000"
    std::string formatCount(unsigned long long value);
    // The share of the capacity used, as the Website workbench writes it: "0%" for an empty message, "<1%" for a tiny
    // one, never "100%" unless every bit is used, and above 100% for a message that does not fit.
    std::string formatCapacityUsed(long long requiredBits, long long capacityBits, bool emptyMessage, bool fits);
    // The file's size, or 0 when it cannot be read.
    std::uintmax_t fileSizeOrZero(const std::string &path);

    // How a path is shown in results: relative to the current folder when the file is inside it, otherwise in full.
    // For display only; nothing opens, compares or reports this string as data.
    std::string displayPath(const std::string &path);

    // The "Input", "Dimensions" and "File size" rows that every result starts with.
    void printImageRows(std::ostream &out, const std::string &path, int width, int height);

    struct ClassicCapacity {
        int totalBits = 0;       // everything the image can carry
        int totalBytes = 0;
        int overheadBytes = 0;   // what the protocol adds to every message
        int maxMessageBytes = 0; // the longest message that fits
    };

    // Taken from the Engine's own capacity and message planning, so the figures follow it.
    ClassicCapacity classicCapacity(int width, int height, bool keyedShuffle);

    // Says which stage is running, on standard error and only where a person is watching a terminal: never with --json,
    // redirected or piped output, or in CI. A stage of a large picture is named as it starts. Any other stage is named
    // once it has run for a second, and a stage still running says so every ten seconds, with the time it has taken.
    // Whole lines only: no cursor control, no percentages and no estimates, since completion cannot be measured.
    class Stages {
    public:
        explicit Stages(const CommonOptions &options);
        ~Stages();
        Stages(const Stages &) = delete;
        Stages &operator=(const Stages &) = delete;

        void reading(std::uintmax_t fileBytes);
        void setImage(int width, int height);
        void begin(const char *stage);
        // Nothing more is said until the next stage begins.
        void end();

    private:
        struct Watcher;
        void start(const std::string &stage, bool now);

        bool interactive_ = false;
        bool large_ = false;
        std::string label_; // "Step 2 of 3: " in a workflow
        std::unique_ptr<Watcher> watcher_;
    };

    // While a question is waiting for its answer, no progress is written.
    void holdProgress(bool held);
} // namespace roadscript::cli
