#include "cli_resource_policy.hpp"

#include <algorithm>
#include <limits>

namespace roadscript::cli::resource {
    namespace {
        // Peak memory per source pixel, on top of a fixed allowance. Each is above every measurement of that kind of
        // operation at ordinary widths, across the input formats; the measurements are kept with the release records.
        constexpr std::uint64_t kFixedBytes = std::uint64_t{64} << 20;
        constexpr std::uint64_t kInformation = 8;
        constexpr std::uint64_t kInformationDeep = 16; // 16-bit samples
        constexpr std::uint64_t kClassicDecode = 20;
        constexpr std::uint64_t kClassicSearch = 32;
        constexpr std::uint64_t kClassicEmbed = 32;
        constexpr std::uint64_t kMosaicDecode = 64;
        constexpr std::uint64_t kMosaicEmbed = 96;
        constexpr std::uint64_t kWebpEncode = 56; // the lossless WebP encoder needs much more than the others

        // Very wide pictures need more. The colour conversions work on a band of 64 rows at a time (on the whole picture
        // when it is lower), so their buffers grow with the width, and past a width of 32,768 they outgrow the figures
        // above. That band is then counted on its own, per pixel in it. Up to that width the band is at most 2 million
        // pixels, which the fixed allowance covers.
        constexpr std::uint64_t kBandRows = 64;
        constexpr std::uint64_t kWideSide = 32768;
        constexpr std::uint64_t kClassicEmbedBand = 48;
        constexpr std::uint64_t kClassicRecoveryBand = 24;
        // Recovery also reads the picture turned. When a side is under this, each turn is converted afresh, so a tall
        // narrow picture then costs what a wide low one does.
        constexpr std::uint64_t kTurnedSide = 64;

        // The largest pictures measured: 8000 x 6000, 6000 x 4000 and 4000 x 3000.
        constexpr std::uint64_t kMeasuredClassicPixels = 48'000'000;
        constexpr std::uint64_t kMeasuredMosaicPixels = 24'000'000;
        constexpr std::uint64_t kMeasuredWebpPixels = 12'000'000;

        std::uint64_t bytesPerPixel(Operation operation, const ImageFacts &image, OutputKind output) {
            switch (operation) {
                case Operation::Information:
                    return image.bytesPerSample == 1 ? kInformation : kInformationDeep;
                case Operation::ClassicDecode: return kClassicDecode;
                case Operation::ClassicSearch: return kClassicSearch;
                case Operation::ClassicEmbed:
                    return output == OutputKind::Webp ? std::max(kClassicEmbed, kWebpEncode) : kClassicEmbed;
                case Operation::MosaicDecode: return kMosaicDecode;
                case Operation::MosaicEmbed:
                    return output == OutputKind::Webp ? std::max(kMosaicEmbed, kWebpEncode) : kMosaicEmbed;
            }
            return kMosaicEmbed;
        }

        std::optional<std::uint64_t> product(std::uint64_t a, std::uint64_t b) {
            if (a != 0 && b > std::numeric_limits<std::uint64_t>::max() / a) {
                return std::nullopt;
            }
            return a * b;
        }

        std::optional<std::uint64_t> sum(std::uint64_t a, std::uint64_t b) {
            if (b > std::numeric_limits<std::uint64_t>::max() - a) {
                return std::nullopt;
            }
            return a + b;
        }

        // The extra memory for the band of a very wide picture; 0 for every other shape and operation.
        std::optional<std::uint64_t> bandBytes(Operation operation, std::uint64_t width, std::uint64_t height) {
            const bool recovery = operation == Operation::ClassicDecode || operation == Operation::ClassicSearch;
            if (!recovery && operation != Operation::ClassicEmbed) {
                return 0;
            }
            if (recovery && std::min(width, height) < kTurnedSide) {
                const std::uint64_t longer = std::max(width, height);
                height = std::min(width, height);
                width = longer;
            }
            if (width <= kWideSide) {
                return 0;
            }
            const std::optional<std::uint64_t> band = product(width, std::min(height, kBandRows));
            return band ? product(*band, recovery ? kClassicRecoveryBand : kClassicEmbedBand) : std::nullopt;
        }
    } // namespace

    std::optional<Estimate> estimateMemory(Operation operation, const ImageFacts &image, OutputKind output) {
        const std::optional<std::uint64_t> pixels = product(image.width, image.height);
        if (!pixels || *pixels == 0) {
            return std::nullopt;
        }
        std::optional<std::uint64_t> bytes = product(*pixels, bytesPerPixel(operation, image, output));
        if (bytes) {
            bytes = sum(*bytes, kFixedBytes);
        }
        if (bytes) {
            bytes = sum(*bytes, image.wholeFileBytes);
        }
        const std::optional<std::uint64_t> band = bandBytes(operation, image.width, image.height);
        if (bytes) {
            bytes = band ? sum(*bytes, *band) : std::nullopt;
        }
        // `embed` reads its output back by the same recovery as `extract`, which for a tall narrow picture can need more
        // than the writing did. The larger of the two is the peak: they do not happen at once.
        if (bytes && operation == Operation::ClassicEmbed) {
            const std::optional<Estimate> readBack = estimateMemory(Operation::ClassicDecode, image, OutputKind::None);
            bytes = readBack ? std::optional<std::uint64_t>(std::max(*bytes, readBack->bytes)) : std::nullopt;
        }
        if (!bytes) {
            return std::nullopt;
        }
        const bool mosaic = operation == Operation::MosaicDecode || operation == Operation::MosaicEmbed;
        const std::uint64_t measured = mosaic ? kMeasuredMosaicPixels
                                              : (output == OutputKind::Webp ? kMeasuredWebpPixels
                                                                            : kMeasuredClassicPixels);
        return Estimate{*bytes, *pixels > measured};
    }

    std::uint64_t preferredBudgetBytes(std::uint64_t installedBytes) {
        // Exact for any size, without the product overflowing.
        return installedBytes / 100 * kPreferredMemoryPercent + installedBytes % 100 * kPreferredMemoryPercent / 100;
    }

    bool Decision::has(Finding finding) const {
        return std::find(findings.begin(), findings.end(), finding) != findings.end();
    }

    Decision decide(const Situation &situation) {
        Decision decision;
        const bool installedKnown = situation.system.installedBytes.has_value();
        decision.installedBytes = installedKnown ? *situation.system.installedBytes : kAssumedInstalledBytes;
        decision.installedAssumed = !installedKnown;
        decision.budgetBytes = preferredBudgetBytes(decision.installedBytes);
        decision.preferredPixels = situation.mosaic ? kMosaicPreferredPixels : kClassicPreferredPixels;
        if (situation.image) {
            decision.estimate = estimateMemory(situation.operation, *situation.image, situation.output);
        }
        const auto settle = [&](Verdict verdict) {
            decision.verdict = verdict;
            return decision;
        };
        const auto note = [&](Finding finding) { decision.findings.push_back(finding); };

        // A limit set on the command line comes first, as it always has.
        if (situation.overUserLimit) {
            note(Finding::UserLimit);
            return settle(Verdict::RefusedUserLimit);
        }

        // Then what no permission can change.
        if (!situation.supportedPixels) {
            note(Finding::UnsupportedPixels);
        }
        if (situation.image) {
            const std::uint64_t width = situation.image->width;
            const std::uint64_t height = situation.image->height;
            const std::uint64_t readable = situation.image->png ? kPngMaxSide : kDecoderMaxSide;
            if (width > readable || height > readable) {
                note(Finding::DecoderSide);
            }
            if (width != 0 && height > kDecoderMaxPixels / width) {
                note(Finding::DecoderPixels);
            }
            const std::uint64_t limit = situation.output == OutputKind::Webp   ? kWebpMaxSide
                                        : situation.output == OutputKind::Jpeg ? kJpegMaxSide
                                        : situation.output == OutputKind::Png  ? kPngMaxSide
                                                                               : 0;
            if (limit != 0 && (width > limit || height > limit)) {
                note(Finding::OutputSide);
            }
        }
        if (!decision.findings.empty()) {
            return settle(Verdict::RefusedTechnical);
        }

        if (!situation.image || situation.image->width == 0 || situation.image->height == 0) {
            note(Finding::SizeUnknown);
            return settle(Verdict::InsufficientInformation);
        }
        if (!decision.estimate) {
            note(Finding::EstimateUnavailable);
            return settle(Verdict::InsufficientInformation);
        }
        const std::uint64_t needed = decision.estimate->bytes;

        // Then what this computer should not be asked to do.
        if (situation.system.pressure == MemoryPressure::Critical) {
            note(Finding::CriticalPressure);
        }
        const std::optional<std::uint64_t> total = sum(needed, situation.retainedBytes);
        if (!total || *total > decision.installedBytes) {
            note(Finding::ExceedsInstalled);
        }
        if (!decision.findings.empty()) {
            return settle(Verdict::RefusedSystem);
        }

        // Then the preferences. The memory budget is judged on the operation itself, so that the same picture is treated
        // the same wherever it comes in a workflow.
        const std::uint64_t pixels = situation.image->width * situation.image->height; // within the ceiling above
        if (situation.watermarking && pixels > decision.preferredPixels) {
            note(Finding::PreferredResolution);
        }
        if (needed > decision.budgetBytes) {
            note(Finding::PreferredMemory);
        }
        const bool overPreference = !decision.findings.empty();
        if (overPreference && !situation.authorized) {
            return settle(Verdict::NeedsConfirmation);
        }

        if (needed >= kNoticeBytes) {
            note(Finding::LargeMemory);
        }
        if (situation.output == OutputKind::Webp && pixels >= kSlowWebpPixels) {
            note(Finding::SlowOutput);
        }
        if (situation.system.pressure == MemoryPressure::Warning && needed >= kPressureNoticeBytes) {
            note(Finding::PressureWarning);
        }
        if (!installedKnown) {
            note(Finding::MemoryUnknown);
        }
        return settle(decision.findings.empty() ? Verdict::Allowed : Verdict::AllowedWithNotice);
    }
} // namespace roadscript::cli::resource
