// The resource policy and its estimator with made-up figures, and the two points where a command applies them.
// With RSE_POLICY_ONLY it holds the policy and estimator alone, which need neither the Engine nor OpenCV.
#include "apps/cli/cli_resource_policy.hpp"
#ifndef RSE_POLICY_ONLY
#include "apps/cli/cli_resource_gate.hpp"

#include <opencv2/imgcodecs.hpp>
#endif

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <unistd.h>

namespace cli = roadscript::cli;
namespace resource = roadscript::cli::resource;
using resource::Finding;
using resource::Operation;
using resource::OutputKind;
using resource::Verdict;

namespace {
    int gChecks = 0;
    int gFailures = 0;

    void check(bool ok, const std::string &what) {
        ++gChecks;
        if (!ok) {
            ++gFailures;
            std::cout << "[FAIL] " << what << "\n";
        }
    }

    constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
    constexpr std::uint64_t kGiB = std::uint64_t{1} << 30;
    constexpr std::uint64_t kFixed = 64 * kMiB;

    resource::ImageFacts facts(std::uint64_t width, std::uint64_t height, int bytesPerSample = 1,
                               std::uint64_t wholeFile = 0) {
        return resource::ImageFacts{width, height, bytesPerSample, wholeFile};
    }

    resource::Situation situation(Operation operation, std::uint64_t width, std::uint64_t height,
                                  std::uint64_t installed = 64 * kGiB) {
        resource::Situation s;
        s.operation = operation;
        s.image = facts(width, height);
        s.watermarking = operation != Operation::Information;
        s.mosaic = operation == Operation::MosaicDecode || operation == Operation::MosaicEmbed;
        s.system.installedBytes = installed;
        s.system.pressure = cli::MemoryPressure::Normal;
        return s;
    }

    std::uint64_t bytesFor(Operation operation, const resource::ImageFacts &image,
                           OutputKind output = OutputKind::None) {
        const auto estimate = resource::estimateMemory(operation, image, output);
        return estimate ? estimate->bytes : 0;
    }

    void testEstimator() {
        const auto million = facts(1000, 1000);
        const struct {
            Operation operation;
            OutputKind output;
            std::uint64_t perPixel;
        } table[] = {
            {Operation::Information, OutputKind::None, 8},     {Operation::ClassicDecode, OutputKind::None, 20},
            {Operation::ClassicSearch, OutputKind::None, 32},  {Operation::ClassicEmbed, OutputKind::Png, 32},
            {Operation::ClassicEmbed, OutputKind::Jpeg, 32},   {Operation::ClassicEmbed, OutputKind::Bmp, 32},
            {Operation::ClassicEmbed, OutputKind::Webp, 56},   {Operation::MosaicDecode, OutputKind::None, 64},
            {Operation::MosaicEmbed, OutputKind::Png, 96},     {Operation::MosaicEmbed, OutputKind::Webp, 96},
        };
        for (const auto &row : table) {
            check(bytesFor(row.operation, million, row.output) == kFixed + row.perPixel * 1'000'000,
                  "estimate of operation " + std::to_string(static_cast<int>(row.operation)) + " output " +
                      std::to_string(static_cast<int>(row.output)));
        }
        check(bytesFor(Operation::Information, facts(1000, 1000, 2)) == kFixed + 16'000'000, "16-bit information");
        check(bytesFor(Operation::Information, facts(1000, 1000, 0)) == kFixed + 16'000'000,
              "an unknown depth counts as 16-bit");
        check(bytesFor(Operation::ClassicDecode, facts(1000, 1000, 1, 5'000'000)) == kFixed + 25'000'000,
              "a file held whole is counted");

        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(0, 10), OutputKind::Png), "no width");
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(10, 0), OutputKind::Png), "no height");
        const std::uint64_t huge = std::numeric_limits<std::uint64_t>::max();
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(huge / 2, 3), OutputKind::Png),
              "pixel count overflow");
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(huge / 16, 1), OutputKind::Png),
              "bytes overflow");
        // Products that wrap round to a small figure, which nothing later would notice.
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts((std::uint64_t{1} << 62) + 1, 4),
                                        OutputKind::Png),
              "a pixel count that wraps to 4");
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(huge / 32 + 2, 1), OutputKind::Png),
              "a byte count that wraps to a few");
        check(!resource::estimateMemory(Operation::Information, facts((huge - 8) / 8, 1), OutputKind::None),
              "allowance overflow");
        check(!resource::estimateMemory(Operation::ClassicDecode, facts(1000, 1000, 1, huge), OutputKind::None),
              "file size overflow");

        const auto beyond = [](Operation operation, std::uint64_t width, std::uint64_t height, OutputKind output) {
            return resource::estimateMemory(operation, facts(width, height), output)->beyondMeasured;
        };
        check(!beyond(Operation::ClassicEmbed, 8000, 6000, OutputKind::Png), "48 MP Classic was measured");
        check(beyond(Operation::ClassicEmbed, 8000, 6001, OutputKind::Png), "over 48 MP Classic was not");
        check(!beyond(Operation::MosaicEmbed, 6000, 4000, OutputKind::Png), "24 MP Mosaic was measured");
        check(beyond(Operation::MosaicDecode, 6000, 4001, OutputKind::None), "over 24 MP Mosaic was not");
        check(!beyond(Operation::ClassicEmbed, 4000, 3000, OutputKind::Webp), "12 MP WebP was measured");
        check(beyond(Operation::ClassicEmbed, 4000, 3001, OutputKind::Webp), "over 12 MP WebP was not");
    }

    void testPreferences() {
        struct Size {
            std::uint64_t width, height, pixels;
            bool over;
        };
        const auto atResolution = [](Operation operation, const std::string &method, const Size &size) {
            const auto d = resource::decide(situation(operation, size.width, size.height));
            check(size.width * size.height == size.pixels &&
                      (d.verdict == Verdict::NeedsConfirmation) == size.over && d.mayProceed() != size.over &&
                      d.has(Finding::PreferredResolution) == size.over && !d.has(Finding::PreferredMemory),
                  method + " preferred resolution at " + std::to_string(size.pixels) + " pixels");
        };
        for (const Size &size : {Size{8000, 6000, 48'000'000, false}, Size{8064, 6048, 48'771'072, false},
                                 Size{310559, 161, 49'999'999, false}, Size{10000, 5000, 50'000'000, false},
                                 Size{14041, 3561, 50'000'001, true}}) {
            atResolution(Operation::ClassicEmbed, "Classic", size);
        }
        for (const Size &size : {Size{6000, 4000, 24'000'000, false}, Size{5712, 4284, 24'470'208, false},
                                 Size{5001, 4999, 24'999'999, false}, Size{5000, 5000, 25'000'000, false},
                                 Size{5101, 4901, 25'000'001, true}}) {
            atResolution(Operation::MosaicEmbed, "Mosaic", size);
        }
        // What was measured has not moved with the preferences.
        check(resource::estimateMemory(Operation::ClassicEmbed, facts(8064, 6048), OutputKind::Png)->beyondMeasured,
              "48.8 MP Classic is past what was measured");
        check(resource::estimateMemory(Operation::MosaicEmbed, facts(5712, 4284), OutputKind::Png)->beyondMeasured,
              "24.5 MP Mosaic is past what was measured");
        // Within the resolution and still over the memory budget, on a smaller computer.
        {
            auto d = resource::decide(situation(Operation::MosaicEmbed, 5000, 5000, 8 * kGiB));
            check(d.verdict == Verdict::NeedsConfirmation && d.has(Finding::PreferredMemory) &&
                      !d.has(Finding::PreferredResolution),
                  "25 MP Mosaic is over the budget of 8 GiB");
            d = resource::decide(situation(Operation::ClassicEmbed, 10000, 5000, 4 * kGiB));
            check(d.verdict == Verdict::NeedsConfirmation && d.has(Finding::PreferredMemory) &&
                      !d.has(Finding::PreferredResolution),
                  "50 MP Classic is over the budget of 4 GiB");
        }
        {
            auto s = situation(Operation::Information, 9000, 6000);
            const auto d = resource::decide(s);
            check(d.mayProceed() && !d.has(Finding::PreferredResolution),
                  "ordinary information is not held to the watermarking resolution");
        }

        const std::uint64_t needed = bytesFor(Operation::ClassicDecode, facts(1000, 1000));
        auto s = situation(Operation::ClassicDecode, 1000, 1000, needed * 4 + 4);
        check(resource::decide(s).verdict == Verdict::Allowed, "just under the preferred memory");
        s.system.installedBytes = needed * 4;
        check(resource::decide(s).verdict == Verdict::Allowed, "equal to the preferred memory");
        s.system.installedBytes = needed * 4 - 4;
        auto d = resource::decide(s);
        check(d.verdict == Verdict::NeedsConfirmation && d.has(Finding::PreferredMemory) &&
                  !d.has(Finding::PreferredResolution),
              "just over the preferred memory");
        s.authorized = true;
        check(resource::decide(s).mayProceed(), "permission passes the preferred memory");
        check(resource::preferredBudgetBytes(16 * kGiB) == 4 * kGiB, "a quarter of 16 GiB is 4 GiB");
        check(resource::preferredBudgetBytes(100) == 25, "a quarter of 100 bytes");

        auto big = situation(Operation::ClassicEmbed, 9000, 6000);
        big.authorized = true;
        d = resource::decide(big);
        check(d.mayProceed() && d.has(Finding::LargeMemory), "permission passes the preferred resolution, with a note");
    }

    void testSystem() {
        const std::uint64_t needed = bytesFor(Operation::ClassicDecode, facts(1000, 1000));
        auto s = situation(Operation::ClassicDecode, 1000, 1000, needed);
        s.authorized = true;
        check(resource::decide(s).mayProceed(), "exactly the installed memory is not refused");
        s.system.installedBytes = needed - 1;
        auto d = resource::decide(s);
        check(d.verdict == Verdict::RefusedSystem && d.has(Finding::ExceedsInstalled),
              "more than installed is refused despite permission");
        s.authorized = false;
        check(resource::decide(s).verdict == Verdict::RefusedSystem, "and without being asked about first");

        s = situation(Operation::ClassicDecode, 100, 100);
        s.system.pressure = cli::MemoryPressure::Critical;
        s.authorized = true;
        d = resource::decide(s);
        check(d.verdict == Verdict::RefusedSystem && d.has(Finding::CriticalPressure),
              "critical pressure is refused despite permission");

        s = situation(Operation::ClassicDecode, 4000, 3000);
        s.system.pressure = cli::MemoryPressure::Warning;
        d = resource::decide(s);
        check(d.verdict == Verdict::Allowed || d.has(Finding::PressureWarning), "a warning is not a refusal");
        s = situation(Operation::ClassicEmbed, 6000, 4000);
        s.system.pressure = cli::MemoryPressure::Warning;
        d = resource::decide(s);
        check(d.verdict == Verdict::AllowedWithNotice && d.has(Finding::PressureWarning), "a warning is noted");
        s.system.pressure = cli::MemoryPressure::Unknown;
        check(resource::decide(s).verdict == Verdict::Allowed, "unknown pressure changes nothing");

        s = situation(Operation::ClassicDecode, 1000, 1000);
        s.system.installedBytes.reset();
        d = resource::decide(s);
        check(d.installedBytes == 8 * kGiB && d.budgetBytes == 2 * kGiB && d.has(Finding::MemoryUnknown) &&
                  d.installedAssumed && d.mayProceed(),
              "unknown memory is taken as 8 GiB and said so");
        check(!resource::decide(situation(Operation::ClassicDecode, 1000, 1000)).installedAssumed,
              "a figure that was read is not called assumed");
        // Refusals and questions return before any note, so the assumption travels with the decision itself.
        s = situation(Operation::ClassicEmbed, 17000, 17000);
        s.system.installedBytes.reset();
        d = resource::decide(s);
        check(d.verdict == Verdict::RefusedSystem && d.installedAssumed, "a refusal knows the figure is assumed");

        // What a workflow still holds counts against the computer, not against the preference.
        s = situation(Operation::ClassicDecode, 1000, 1000, needed * 4);
        s.retainedBytes = needed * 3;
        check(resource::decide(s).verdict == Verdict::Allowed, "held memory that fits");
        s.retainedBytes = needed * 3 + 1;
        check(resource::decide(s).verdict == Verdict::RefusedSystem, "held memory that does not fit");
        s.retainedBytes = std::numeric_limits<std::uint64_t>::max();
        check(resource::decide(s).verdict == Verdict::RefusedSystem, "held memory that overflows the sum");
    }

    void testPrecedence() {
        auto s = situation(Operation::ClassicEmbed, 2'000'000, 1000);
        s.authorized = true;
        auto d = resource::decide(s);
        check(d.verdict == Verdict::RefusedTechnical && d.has(Finding::DecoderSide), "a side past the decoder");
        s = situation(Operation::ClassicEmbed, 40000, 30000);
        s.authorized = true;
        d = resource::decide(s);
        check(d.verdict == Verdict::RefusedTechnical && d.has(Finding::DecoderPixels), "pixels past the decoder");
        s = situation(Operation::ClassicEmbed, 32768, 32768);
        s.authorized = true;
        check(resource::decide(s).verdict != Verdict::RefusedTechnical, "exactly the decoder's pixel ceiling");
        s = situation(Operation::ClassicEmbed, 100, 100);
        s.supportedPixels = false;
        s.authorized = true;
        check(resource::decide(s).verdict == Verdict::RefusedTechnical, "unsupported pixels despite permission");
        for (const auto &[output, limit] : {std::pair<OutputKind, std::uint64_t>{OutputKind::Webp, 16383},
                                            {OutputKind::Jpeg, 65500}, {OutputKind::Png, 1'000'000}}) {
            s = situation(Operation::ClassicEmbed, limit, 16);
            s.output = output;
            check(resource::decide(s).mayProceed(), "the encoder's limit itself");
            s.image->width = limit + 1;
            s.authorized = true;
            d = resource::decide(s);
            check(d.verdict == Verdict::RefusedTechnical && d.has(Finding::OutputSide), "past the encoder's limit");
        }

        // Everything wrong at once: the user's limit, then what cannot be done, then the computer, then preferences.
        s = situation(Operation::ClassicEmbed, 2'000'000, 1000, kGiB);
        s.overUserLimit = true;
        s.authorized = true;
        check(resource::decide(s).verdict == Verdict::RefusedUserLimit, "the user's limit comes first");
        s.overUserLimit = false;
        check(resource::decide(s).verdict == Verdict::RefusedTechnical, "then what cannot be done");
        s = situation(Operation::ClassicEmbed, 9000, 6000, kGiB);
        check(resource::decide(s).verdict == Verdict::RefusedSystem, "then the computer, before any question");

        s = situation(Operation::ClassicEmbed, 10, 10);
        s.image.reset();
        s.authorized = true;
        d = resource::decide(s);
        check(d.verdict == Verdict::InsufficientInformation && d.has(Finding::SizeUnknown), "no size");
        s.image = facts(0, 0);
        check(resource::decide(s).verdict == Verdict::InsufficientInformation, "an empty size");
        s.image = facts(1000, 1000, 1, std::numeric_limits<std::uint64_t>::max());
        d = resource::decide(s);
        check(d.verdict == Verdict::InsufficientInformation && d.has(Finding::EstimateUnavailable),
              "a figure that cannot be counted");
    }

    // Very wide pictures, and tall narrow ones that recovery turns. Ordinary shapes keep the plain figures.
    void testShapes() {
        struct Plain {
            Operation operation;
            std::uint64_t perPixel;
        };
        const Plain plain[] = {{Operation::ClassicDecode, 20}, {Operation::ClassicSearch, 32},
                               {Operation::ClassicEmbed, 32}};
        const auto name = [](Operation operation, std::uint64_t width, std::uint64_t height) {
            return "operation " + std::to_string(static_cast<int>(operation)) + " on " + std::to_string(width) + " x " +
                   std::to_string(height);
        };
        const auto expect = [&](Operation operation, std::uint64_t width, std::uint64_t height, std::uint64_t bytes) {
            check(bytesFor(operation, facts(width, height), OutputKind::Png) == bytes,
                  name(operation, width, height) + " is " + std::to_string(bytes) + ", not " +
                      std::to_string(bytesFor(operation, facts(width, height), OutputKind::Png)));
        };

        // Ordinary shapes, and everything up to the boundaries, are as they were.
        for (const auto &[width, height] : {std::pair<std::uint64_t, std::uint64_t>{4000, 3000}, {8000, 6000},
                                            {32768, 32768}, {30000, 800}, {32768, 64}, {32768, 16}, {16, 32768},
                                            {48, 32768}, {65, 500}}) {
            for (const Plain &row : plain) {
                expect(row.operation, width, height, kFixed + row.perPixel * width * height);
            }
        }

        // Past a width of 32,768 the band of at most 64 rows is counted: 48 bytes a pixel of it to embed, 24 to recover.
        for (const std::uint64_t height : {16ULL, 48ULL, 63ULL, 64ULL, 65ULL, 128ULL, 1000ULL}) {
            const std::uint64_t width = 100'000, band = width * (height < 64 ? height : 64);
            expect(Operation::ClassicEmbed, width, height, kFixed + 32 * width * height + 48 * band);
            expect(Operation::ClassicDecode, width, height, kFixed + 20 * width * height + 24 * band);
            expect(Operation::ClassicSearch, width, height, kFixed + 32 * width * height + 24 * band);
        }
        expect(Operation::ClassicEmbed, 32769, 64, kFixed + 80ULL * 32769 * 64);
        expect(Operation::ClassicDecode, 32769, 64, kFixed + 44ULL * 32769 * 64);
        expect(Operation::ClassicEmbed, 1'000'000, 48, kFixed + 80ULL * 48'000'000);
        expect(Operation::ClassicDecode, 1'000'000, 48, kFixed + 44ULL * 48'000'000);
        expect(Operation::ClassicSearch, 1'000'000, 48, kFixed + 56ULL * 48'000'000);

        // Tall: only recovery turns the picture, and only under 64 pixels does a turn cost a conversion of its own.
        for (const auto &[width, height] : {std::pair<std::uint64_t, std::uint64_t>{16, 1'000'000}, {48, 250'000},
                                            {63, 200'000}, {48, 32769}}) {
            expect(Operation::ClassicDecode, width, height, kFixed + 44 * width * height);
            expect(Operation::ClassicSearch, width, height, kFixed + 56 * width * height);
        }
        for (const auto &[width, height] : {std::pair<std::uint64_t, std::uint64_t>{64, 200'000}, {250, 64'000}}) {
            expect(Operation::ClassicDecode, width, height, kFixed + 20 * width * height);
            expect(Operation::ClassicSearch, width, height, kFixed + 32 * width * height);
            expect(Operation::ClassicEmbed, width, height, kFixed + 32 * width * height);
        }
        // Embedding reads its output back, which for a tall narrow picture is the larger part.
        expect(Operation::ClassicEmbed, 16, 1'000'000, kFixed + 44ULL * 16'000'000);
        expect(Operation::ClassicEmbed, 63, 30000, kFixed + 32ULL * 63 * 30000);

        // Every other operation is unaffected, and so is what each output format does.
        expect(Operation::Information, 1'000'000, 16, kFixed + 8ULL * 16'000'000);
        expect(Operation::MosaicDecode, 1'000'000, 16, kFixed + 64ULL * 16'000'000);
        expect(Operation::MosaicEmbed, 1'000'000, 16, kFixed + 96ULL * 16'000'000);
        for (const OutputKind output : {OutputKind::Jpeg, OutputKind::Bmp, OutputKind::None}) {
            check(bytesFor(Operation::ClassicEmbed, facts(65000, 64), output) == kFixed + 80ULL * 65000 * 64,
                  "the output format does not change a wide estimate");
        }
        check(bytesFor(Operation::ClassicEmbed, facts(100'000, 64), OutputKind::Webp) ==
                  kFixed + (56ULL + 48) * 6'400'000,
              "the WebP figure and the band are both counted");
        check(bytesFor(Operation::ClassicDecode, facts(100'000, 64, 1, 5'000'000), OutputKind::None) ==
                  kFixed + 44ULL * 6'400'000 + 5'000'000,
              "a file held whole and the band are both counted");

        // No shape is estimated below its plain figure.
        bool lower = false;
        for (const std::uint64_t width : {1ULL, 16ULL, 63ULL, 64ULL, 1000ULL, 32768ULL, 32769ULL, 1'000'000ULL}) {
            for (const std::uint64_t height : {1ULL, 16ULL, 63ULL, 64ULL, 1000ULL, 32768ULL, 32769ULL, 1'000'000ULL}) {
                for (const Plain &row : plain) {
                    lower = lower || bytesFor(row.operation, facts(width, height), OutputKind::Png) <
                                         kFixed + row.perPixel * width * height;
                }
            }
        }
        check(!lower, "no estimate is below the plain figure");

        // The band cannot wrap round either: the plain part fits and the sum with the band does not.
        const std::uint64_t huge = std::numeric_limits<std::uint64_t>::max();
        check(!resource::estimateMemory(Operation::ClassicEmbed, facts(huge / 4096, 64), OutputKind::Png),
              "a wide estimate that overflows when the band is added");
        check(!resource::estimateMemory(Operation::ClassicDecode, facts(63, huge / 2048), OutputKind::None),
              "a turned estimate that overflows");

        // Every recorded measurement is within its estimate: width, height, operation, peak MiB.
        struct Measured {
            std::uint64_t width, height;
            Operation operation;
            double mib;
        };
        constexpr Operation D = Operation::ClassicDecode, S = Operation::ClassicSearch, E = Operation::ClassicEmbed;
        const Measured measured[] = {
            {4000, 4000, E, 341.0},     {4000, 4000, D, 133.5},     {4000, 4000, S, 302.2},
            {64000, 250, E, 454.7},     {64000, 250, D, 237.3},     {64000, 250, S, 408.1},
            {250000, 64, E, 747.3},     {250000, 64, D, 494.8},     {250000, 64, S, 662.8},
            {1000000, 16, E, 751.3},    {1000000, 16, D, 497.2},    {1000000, 16, S, 663.1},
            {16, 1000000, E, 333.7},    {16, 1000000, D, 134.9},    {16, 1000000, D, 563.3},
            {16, 1000000, S, 662.7},    {64, 250000, E, 335.9},     {64, 250000, S, 296.2},
            {250, 64000, E, 349.5},     {250, 64000, S, 314.2},     {1000000, 48, E, 2806.6},
            {1000000, 48, D, 1482.5},   {1000000, 48, S, 1985.1},   {65536, 16, E, 52.8},
            {100000, 32, E, 153.5},     {100000, 32, S, 135.3},     {100000, 64, E, 304.2},
            {100000, 64, D, 200.1},     {100000, 64, S, 266.5},     {100000, 128, E, 410.7},
            {100000, 256, E, 708.3},    {200000, 32, E, 304.8},     {200000, 64, E, 605.0},
            {200000, 64, D, 446.9},     {200000, 64, S, 532.5},     {200000, 63, D, 440.3},
            {200000, 65, E, 609.7},     {200000, 96, E, 709.2},     {200000, 128, E, 816.2},
            {200000, 128, D, 496.0},    {30000, 800, E, 557.0},     {60000, 400, E, 559.1},
            {120000, 200, E, 737.2},    {120000, 200, S, 670.9},    {65000, 64, E, 203.1},
            {48, 250000, D, 418.9},     {63, 200000, D, 440.2},     {63, 200000, S, 523.5},
            {64, 200000, D, 153.7},     {32768, 64, E, 97.7},
        };
        for (const Measured &m : measured) {
            check(static_cast<double>(bytesFor(m.operation, facts(m.width, m.height), OutputKind::Png)) >=
                      m.mib * static_cast<double>(kMiB),
                  "within its estimate: " + name(m.operation, m.width, m.height));
        }

        // The corrected figure is what the preferences and the computer's protection go by.
        const std::uint64_t needed = kFixed + 80ULL * 48'000'000;
        auto s = situation(Operation::ClassicEmbed, 1'000'000, 48, needed * 4);
        check(resource::decide(s).mayProceed(), "a wide picture equal to the preferred memory");
        s.system.installedBytes = needed * 4 - 4;
        auto d = resource::decide(s);
        check(d.verdict == Verdict::NeedsConfirmation && d.has(Finding::PreferredMemory) &&
                  !d.has(Finding::PreferredResolution),
              "a wide picture just over the preferred memory");
        s.system.installedBytes = needed;
        s.authorized = true;
        check(resource::decide(s).mayProceed(), "a wide picture that just fits the computer");
        s.system.installedBytes = needed - 1;
        check(resource::decide(s).verdict == Verdict::RefusedSystem,
              "a wide picture past the computer is refused despite permission");
    }

    // PNG holds less than the other formats, reading and writing, on either side.
    void testPngSides() {
        const auto judged = [](std::uint64_t width, std::uint64_t height, OutputKind output, bool pngSource) {
            auto s = situation(Operation::ClassicEmbed, width, height);
            s.output = output;
            s.image->png = pngSource;
            s.authorized = true;
            return resource::decide(s);
        };
        for (const auto &[width, height] : {std::pair<std::uint64_t, std::uint64_t>{1'000'001, 16},
                                            {16, 1'000'001}}) {
            auto d = judged(width, height, OutputKind::Png, false);
            check(d.verdict == Verdict::RefusedTechnical && d.has(Finding::OutputSide) &&
                      !d.has(Finding::DecoderSide),
                  "a PNG output past its side limit");
            d = judged(width, height, OutputKind::None, true);
            check(d.verdict == Verdict::RefusedTechnical && d.has(Finding::DecoderSide),
                  "a PNG input past its side limit");
            check(judged(width, height, OutputKind::Bmp, false).mayProceed(), "BMP in and out goes further");
        }
        check(judged(1'000'000, 16, OutputKind::Png, true).mayProceed() &&
                  judged(16, 1'000'000, OutputKind::Png, true).mayProceed(),
              "exactly the PNG side limit, in and out");
        check(judged(1'048'576, 16, OutputKind::Bmp, false).mayProceed() &&
                  judged(1'048'577, 16, OutputKind::Bmp, false).has(Finding::DecoderSide),
              "other formats are read to their own limit");
    }

    // How the estimate moves as a picture grows.
    void testContinuity() {
        const auto estimated = [](Operation operation, std::uint64_t width, std::uint64_t height) {
            return resource::estimateMemory(operation, facts(width, height), OutputKind::Png)->bytes;
        };
        for (const Operation operation : {Operation::ClassicDecode, Operation::ClassicSearch, Operation::ClassicEmbed}) {
            bool wider = true, taller = true;
            for (const std::uint64_t height : {64u, 65u, 500u}) {
                std::uint64_t last = 0;
                for (const std::uint64_t width : {1000u, 32767u, 32768u, 32769u, 40000u, 100000u, 1000000u}) {
                    const std::uint64_t now = estimated(operation, width, height);
                    wider = wider && now >= last;
                    last = now;
                }
            }
            std::uint64_t last = 0;
            for (const std::uint64_t height : {64u, 65u, 128u, 1000u, 10000u}) {
                const std::uint64_t now = estimated(operation, 100000, height);
                taller = taller && now >= last;
                last = now;
            }
            check(wider, "a wider picture is never estimated lower");
            check(taller, "a taller wide picture is never estimated lower");
            // The one step in the model, where a wide picture's band starts to be counted, stays far below any budget.
            for (const std::uint64_t height : {64u, 1000u}) {
                check(estimated(operation, 32769, height) - estimated(operation, 32768, height) < 101'000'000,
                      "the step at 32,768 is under 101 MB");
            }
        }
    }

#ifndef RSE_POLICY_ONLY
    // What is decoded is judged again. The header is made to say less than the file holds.
    void testRevalidation() {
        const std::filesystem::path path =
            std::filesystem::temp_directory_path() / ("rse-resource-" + std::to_string(getpid()) + ".png");
        cv::imwrite(path.string(), cv::Mat(1000, 1000, CV_16UC3, cv::Scalar(1, 2, 3)));

        cli::CommandIR command;
        command.kind = cli::CommandKind::Info;
        command.options.inputPath = path.string();
        command.options.json = true;
        const cli::ImageInspection truth = cli::inspectImage(path.string());
        cli::ImageInspection forged = truth;
        forged.decoded.bytesPerSample = 1;

        const std::uint64_t claimed = kFixed + 8'000'000; // what 8-bit would need
        const auto admitted = [&](const cli::ImageInspection &header, bool allow, std::string &said) {
            command.options.allowLargeImage = allow;
            std::ostringstream out;
            std::streambuf *previous = std::cout.rdbuf(out.rdbuf());
            auto s = cli::describeSituation(command, header, Operation::Information, false);
            s.system.installedBytes = (claimed + 1'000'000) * 4;
            s.system.pressure = cli::MemoryPressure::Normal;
            cli::Admission admission;
            const auto first = cli::admitInput(command, header, s, admission);
            std::optional<int> status = first;
            if (!first) {
                status = cli::loadAdmitted(command, header, admission).refused;
            }
            std::cout.rdbuf(previous);
            said = out.str();
            return std::pair(first, status);
        };

        std::string said;
        auto [first, status] = admitted(forged, false, said);
        check(!first && status == 1 && said.find("confirmation_required") != std::string::npos,
              "a picture that needs more than its header said is judged again: " + said);
        std::tie(first, status) = admitted(truth, false, said);
        check(first == 1, "the true header is refused before decoding");
        std::tie(first, status) = admitted(forged, true, said);
        check(!first && !status, "permission for this command still holds after decoding");

        cli::ImageInspection unreadable = truth;
        unreadable.readable = false;
        cli::Admission admission;
        check(!cli::admitInput(command, unreadable, resource::Situation{}, admission),
              "a file that cannot be opened is left to the loader");
        std::filesystem::remove(path);
    }
#endif
} // namespace

int main() {
    testEstimator();
    testPreferences();
    testSystem();
    testPrecedence();
    testShapes();
    testPngSides();
    testContinuity();
#ifndef RSE_POLICY_ONLY
    testRevalidation();
#endif
    std::cout << "cli resource policy: " << (gChecks - gFailures) << "/" << gChecks << " checks passed\n";
    return gFailures == 0 ? 0 : 1;
}
