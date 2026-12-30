#pragma once

#include "cli_system_memory.hpp"

#include <cstdint>
#include <optional>
#include <vector>

// Whether an image operation should run: how much memory it is expected to need, and how that and the picture compare
// with what cannot be done, with what this computer has and with the preferred limits. It only decides: nothing here
// reads a file, asks the system, or talks to anyone, so every rule can be tested with made-up figures.
namespace roadscript::cli::resource {
    // What is done to the picture, as far as memory goes. `embed` includes reading its output back to verify it.
    enum class Operation { Information, ClassicDecode, ClassicSearch, ClassicEmbed, MosaicDecode, MosaicEmbed };

    // The formats `embed` writes whose own limits or memory use matter here.
    enum class OutputKind { None, Png, Jpeg, Webp, Bmp };

    struct ImageFacts {
        std::uint64_t width = 0; // as the picture is meant to be seen
        std::uint64_t height = 0;
        int bytesPerSample = 0;           // 1 or 2; 0 when not known, which counts as 2
        std::uint64_t wholeFileBytes = 0; // the file's size when the decoder holds all of it in memory (WebP), else 0
        bool png = false;                 // the file is a PNG, which is read to a lower side limit than other formats
    };

    // ---- cannot be overridden ----
    inline constexpr std::uint64_t kDecoderMaxSide = std::uint64_t{1} << 20;
    inline constexpr std::uint64_t kDecoderMaxPixels = std::uint64_t{1} << 30;
    inline constexpr std::uint64_t kWebpMaxSide = 16383;
    inline constexpr std::uint64_t kJpegMaxSide = 65500;
    inline constexpr std::uint64_t kPngMaxSide = 1'000'000; // the PNG library's, reading and writing, both sides

    // ---- preferences: `--allow-large-image` goes past them ----
    inline constexpr std::uint64_t kClassicPreferredPixels = 50'000'000;
    inline constexpr std::uint64_t kMosaicPreferredPixels = 25'000'000;
    inline constexpr std::uint64_t kPreferredMemoryPercent = 25; // of installed memory

    // What is assumed when the installed memory cannot be read: the smallest Apple silicon configuration.
    inline constexpr std::uint64_t kAssumedInstalledBytes = std::uint64_t{8} << 30;

    // ---- passive notices ----
    inline constexpr std::uint64_t kNoticeBytes = std::uint64_t{1} << 30;
    inline constexpr std::uint64_t kPressureNoticeBytes = std::uint64_t{512} << 20;
    inline constexpr std::uint64_t kSlowWebpPixels = 12'000'000;

    struct Estimate {
        std::uint64_t bytes = 0; // peak memory of the whole process for this operation
        bool beyondMeasured = false; // the picture is larger than any this kind of operation was measured on
    };

    // Nothing when the figure cannot be worked out: no size, or one too large to count.
    std::optional<Estimate> estimateMemory(Operation operation, const ImageFacts &image, OutputKind output);

    enum class Verdict {
        Allowed,
        AllowedWithNotice,
        NeedsConfirmation,       // over a preference and within everything else
        RefusedUserLimit,        // --max-pixels, --max-width or --max-height
        RefusedTechnical,        // no permission can make it work
        RefusedSystem,           // this computer should not be asked to
        InsufficientInformation, // the size, or the memory needed, cannot be established
    };

    enum class Finding {
        UserLimit,
        UnsupportedPixels,
        DecoderSide,
        DecoderPixels,
        OutputSide,
        SizeUnknown,
        EstimateUnavailable,
        CriticalPressure,
        ExceedsInstalled,
        PreferredResolution,
        PreferredMemory,
        LargeMemory,
        SlowOutput,
        PressureWarning,
        MemoryUnknown,
    };

    struct Situation {
        Operation operation = Operation::Information;
        OutputKind output = OutputKind::None;
        std::optional<ImageFacts> image; // absent: the header does not give a size
        bool mosaic = false;
        bool watermarking = false; // embeds or recovers, so the preferred resolution applies
        bool supportedPixels = true;
        bool overUserLimit = false;
        SystemMemory system;
        std::uint64_t retainedBytes = 0; // memory earlier steps of a workflow still hold
        bool authorized = false;         // --allow-large-image, or a confirmation just given
    };

    struct Decision {
        Verdict verdict = Verdict::Allowed;
        std::vector<Finding> findings; // everything that applies to the verdict, in order of weight
        std::optional<Estimate> estimate;
        std::uint64_t installedBytes = 0;
        bool installedAssumed = false; // the figure above is the assumption, so it is never stated as this computer's
        std::uint64_t budgetBytes = 0; // the preferred memory budget
        std::uint64_t preferredPixels = 0;

        bool has(Finding finding) const;
        // True when the operation may start now.
        bool mayProceed() const { return verdict == Verdict::Allowed || verdict == Verdict::AllowedWithNotice; }
    };

    // The preferred memory budget on a computer with this much installed.
    std::uint64_t preferredBudgetBytes(std::uint64_t installedBytes);

    Decision decide(const Situation &situation);
} // namespace roadscript::cli::resource
