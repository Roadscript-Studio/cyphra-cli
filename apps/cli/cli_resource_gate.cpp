#include "cli_resource_gate.hpp"

#include "cli_command_spec.hpp"
#include "cli_failure.hpp"
#include "cli_ir_validation.hpp"
#include "cli_parse.hpp"
#include "cli_print.hpp"
#include "cli_report.hpp"
#include "cli_system_memory.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <unistd.h>

namespace roadscript::cli {
    namespace {
        using resource::Decision;
        using resource::Finding;
        using resource::Operation;
        using resource::OutputKind;
        using resource::Verdict;

        OutputKind outputKind(const CommandIR &command) {
            if (command.kind != CommandKind::Embed) {
                return OutputKind::None;
            }
            // The image library picks its writer from the letters and digits after the last dot, in any case.
            const std::string extension = std::filesystem::path(command.options.outputPath).extension().string();
            std::string format;
            for (std::size_t i = 1; i < extension.size() && std::isalnum(static_cast<unsigned char>(extension[i])); ++i) {
                format += static_cast<char>(std::tolower(static_cast<unsigned char>(extension[i])));
            }
            if (format == "webp") return OutputKind::Webp;
            if (format == "jpg" || format == "jpeg" || format == "jpe") return OutputKind::Jpeg;
            if (format == "bmp" || format == "dib") return OutputKind::Bmp;
            return OutputKind::Png;
        }

        std::string dimensionsAndPixels(const resource::ImageFacts &image) {
            return formatDimensions(static_cast<int>(image.width), static_cast<int>(image.height));
        }

        // "about 1.6 GiB", or with `what`, "about 1.6 GiB of memory". Past the measured sizes it says so.
        std::string estimateText(const resource::Estimate &estimate, const std::string &what = {}) {
            return "about " + formatMemorySize(estimate.bytes) + what +
                   (estimate.beyondMeasured ? " (larger than the sizes this was measured on)" : "");
        }

        std::string methodName(const resource::Situation &situation) {
            return situation.mosaic ? "Mosaic" : "Classic";
        }

        // A budget taken from an assumed memory size says so wherever it is given.
        std::string budgetText(const Decision &decision) {
            std::string text = formatMemorySize(decision.budgetBytes);
            if (decision.installedAssumed) {
                text += " (of an assumed " + formatMemorySize(decision.installedBytes) +
                        ": the installed memory could not be read)";
            }
            return text;
        }

        // "preferred resolution of 50 MP for Classic", "preferred memory budget of 4.0 GiB", or both.
        std::string exceededPreferences(const resource::Situation &situation, const Decision &decision) {
            std::string text;
            if (decision.has(Finding::PreferredResolution)) {
                text = "preferred resolution of " +
                       formatMegapixels(static_cast<long long>(decision.preferredPixels)) + " for " +
                       methodName(situation);
            }
            if (decision.has(Finding::PreferredMemory)) {
                text += (text.empty() ? "" : " and ") + std::string("preferred memory budget of ") + budgetText(decision);
            }
            return text;
        }

        void printResourceRows(const CommandIR &command, const resource::Situation &situation,
                               const Decision &decision) {
            printKeyValue(std::cerr, "Dimensions", dimensionsAndPixels(*situation.image));
            if (situation.watermarking) {
                printKeyValue(std::cerr, "Protocol", methodName(situation));
            }
            printKeyValue(std::cerr, "Command", std::string(commandCanonicalName(command.kind)));
            printKeyValue(std::cerr, "Estimated memory", estimateText(*decision.estimate));
            if (decision.has(Finding::PreferredResolution)) {
                printKeyValue(std::cerr, "Preferred resolution",
                              formatMegapixels(static_cast<long long>(decision.preferredPixels)));
            }
            if (decision.has(Finding::PreferredMemory)) {
                printKeyValue(std::cerr, "Preferred memory", budgetText(decision));
            }
        }

        // Puts the question. Only "y" or "yes" is a yes; an empty line, the end of input or anything else is a no.
        bool confirmed() {
            holdProgress(true);
            std::cerr << "Continue? [y/N] " << std::flush;
            std::string answer;
            const bool answered = static_cast<bool>(std::getline(std::cin, answer));
            holdProgress(false);
            if (!answered) {
                std::cerr << "\n";
                return false;
            }
            const auto first = answer.find_first_not_of(" \t\r");
            const auto last = answer.find_last_not_of(" \t\r");
            answer = first == std::string::npos ? std::string() : answer.substr(first, last - first + 1);
            std::transform(answer.begin(), answer.end(), answer.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return answer == "y" || answer == "yes";
        }

        void sayNotices(const CommandIR &command, const Decision &decision, Admission &admission) {
            if (command.options.noResourceNotices) {
                return;
            }
            for (const Finding finding : decision.findings) {
                if (std::find(admission.said.begin(), admission.said.end(), finding) != admission.said.end()) {
                    continue;
                }
                std::string text;
                switch (finding) {
                    case Finding::LargeMemory:
                        text = "This is expected to use " + estimateText(*decision.estimate, " of memory") + ".";
                        break;
                    case Finding::SlowOutput:
                        text = "Writing a large WebP image can take much longer than PNG.";
                        break;
                    case Finding::PressureWarning:
                        text = "The system reports memory pressure; closing other programs may help.";
                        break;
                    case Finding::MemoryUnknown:
                        text = "This computer's memory size could not be read, so " +
                               formatMemorySize(resource::kAssumedInstalledBytes) + " is assumed.";
                        break;
                    default:
                        continue; // a preference that was passed with permission needs no notice of its own
                }
                admission.said.push_back(finding);
                printNoteLine(std::cerr, text);
            }
        }

        int refuse(const CommandIR &command, const resource::Situation &situation, const Decision &decision) {
            const bool json = command.options.json;
            const auto &image = situation.image;
            switch (decision.verdict) {
                case Verdict::RefusedUserLimit:
                    return checkImageGuardrails(static_cast<long long>(image->width),
                                                static_cast<long long>(image->height), command);
                case Verdict::RefusedTechnical:
                    if (decision.has(Finding::UnsupportedPixels)) {
                        return reportFailure(json, error_code::kInvalidImage, "unsupported image format");
                    }
                    if (decision.has(Finding::DecoderSide) || decision.has(Finding::DecoderPixels)) {
                        const bool pngSide = image->png && (image->width > resource::kPngMaxSide ||
                                                            image->height > resource::kPngMaxSide);
                        return reportFailure(json, error_code::kImageTooLarge, "the image is too large to decode.",
                                             pngSide ? "PNG files are read up to " + formatCount(resource::kPngMaxSide) +
                                                           " pixels on a side."
                                                     : std::string());
                    }
                    {
                        const bool png = situation.output == OutputKind::Png;
                        const bool webp = situation.output == OutputKind::Webp;
                        const std::string format = png ? "PNG" : webp ? "WebP" : "JPEG";
                        const std::uint64_t holds = png    ? resource::kPngMaxSide
                                                    : webp ? resource::kWebpMaxSide
                                                           : resource::kJpegMaxSide;
                        // What to use instead has to be able to hold the picture itself.
                        const bool pastPng = image->width > resource::kPngMaxSide ||
                                             image->height > resource::kPngMaxSide;
                        return reportFailure(
                            json, error_code::kEncodingFailed,
                            "failed to save output image: " + command.options.outputPath +
                                " (the image could not be encoded as " +
                                std::filesystem::path(command.options.outputPath).extension().string() + ": " +
                                format + (png ? " files are written up to " : " holds at most ") + formatCount(holds) +
                                " pixels on a side, and this image is " + formatCount(image->width) +
                                (json ? " x " : " \u00d7 ") + formatCount(image->height) + ")",
                            pastPng ? "Use a .bmp output for this image." : "Use a .png output for this image.");
                    }
                case Verdict::RefusedSystem: {
                    const std::string note = command.options.allowLargeImage
                        ? "--allow-large-image does not change this." : std::string();
                    if (decision.has(Finding::CriticalPressure)) {
                        return reportFailure(json, error_code::kResourceRefused,
                                             "the system reports critical memory pressure, so the image was not "
                                             "processed. Close other programs and try again.", note);
                    }
                    const std::string installed = decision.installedAssumed
                        ? formatMemorySize(decision.installedBytes) +
                              " assumed for this computer, whose memory size could not be read"
                        : formatMemorySize(decision.installedBytes) + " in this computer";
                    return reportFailure(json, error_code::kResourceRefused,
                                         "this image needs " + estimateText(*decision.estimate, " of memory") +
                                             ", more than the " + installed + ". It was not processed.",
                                         note);
                }
                default:
                    return reportFailure(json, error_code::kResourceRefused,
                                         "the memory this image needs could not be worked out, so it was not "
                                         "processed.");
            }
        }
    } // namespace

    bool mayAskForConfirmation(const CommonOptions &options) {
        if (options.json || options.nonInteractive || options.inWorkflow) {
            return false;
        }
        if (!isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) {
            return false;
        }
        const char *ci = std::getenv("CI");
        if (ci != nullptr && *ci != '\0' && std::strcmp(ci, "0") != 0 && std::strcmp(ci, "false") != 0) {
            return false;
        }
        // A background job that reads its terminal is stopped by the system, which looks like waiting.
        const pid_t foreground = tcgetpgrp(STDIN_FILENO);
        return foreground == -1 || foreground == getpgrp();
    }

    resource::Situation describeSituation(const CommandIR &command, const ImageInspection &header,
                                          Operation operation, bool watermarking) {
        const CommonOptions &options = command.options;
        resource::Situation situation;
        situation.operation = operation;
        situation.output = outputKind(command);
        situation.mosaic = roadscript::watermark::isMosaicProtocol(options.protocol);
        situation.watermarking = watermarking;
        situation.authorized = options.allowLargeImage;
        situation.system = querySystemMemory();
        situation.retainedBytes = options.inWorkflow ? currentMemoryFootprint() : 0;
        if (const std::optional<ImageSize> size = header.orientedSize()) {
            resource::ImageFacts image;
            image.width = size->width;
            image.height = size->height;
            image.bytesPerSample = header.decoded.bytesPerSample.value_or(0);
            image.wholeFileBytes = header.format == ImageFormat::Webp ? header.fileBytes : 0;
            image.png = header.format == ImageFormat::Png;
            situation.image = image;
            const auto over = [](const std::optional<long long> &limit, std::uint64_t value) {
                return limit && value > static_cast<std::uint64_t>(*limit);
            };
            situation.overUserLimit = over(options.maxWidth, image.width) || over(options.maxHeight, image.height) ||
                                      over(options.maxPixels, static_cast<std::uint64_t>(image.width) * image.height);
        }
        return situation;
    }

    std::optional<int> settleAdmission(const CommandIR &command, const resource::Situation &situation,
                                       Admission &admission) {
        const Decision decision = resource::decide(situation);
        if (decision.verdict == Verdict::NeedsConfirmation) {
            const std::string exceeded = exceededPreferences(situation, decision);
            if (!mayAskForConfirmation(command.options)) {
                const std::string how = command.options.inWorkflow
                    ? "To process it anyway, run the workflow with --allow-large-image."
                    : "To process it anyway, add --allow-large-image.";
                const std::string reason = "this image is over the " + exceeded + ". It was not processed.";
                if (command.options.json) {
                    printJsonError(std::cout,
                                   reason + " Estimated memory: " + estimateText(*decision.estimate) + ". " + how,
                                   error_code::kConfirmationRequired);
                } else {
                    printHumanError(std::cerr, reason);
                    printResourceRows(command, situation, decision);
                    printNoteLine(std::cerr, how);
                }
                return kExitFailure;
            }
            const auto asked = std::chrono::steady_clock::now();
            printWarningLine(std::cerr, "This image is over the " + exceeded + ".");
            printResourceRows(command, situation, decision);
            printTextLine(std::cerr, "Processing it may use a lot of memory and time, and slow other programs. "
                                     "The estimate does not guarantee that it will succeed.");
            const bool yes = confirmed();
            admission.waited += std::chrono::steady_clock::now() - asked;
            if (!yes) {
                std::cerr << "Not processed. Nothing was written.\n";
                return kExitFailure;
            }
            resource::Situation granted = situation;
            granted.authorized = true;
            granted.system.pressure = querySystemMemory().pressure; // time has passed at the question
            return settleAdmission(command, granted, admission);
        }
        if (!decision.mayProceed()) {
            return refuse(command, situation, decision);
        }
        admission.situation = situation;
        admission.granted = situation.authorized;
        admission.approvedBytes = decision.estimate ? decision.estimate->bytes : 0;
        admission.approvedPixels = situation.image ? situation.image->width * situation.image->height : 0;
        sayNotices(command, decision, admission);
        return std::nullopt;
    }

    std::optional<int> admitInput(const CommandIR &command, const ImageInspection &header,
                                  const resource::Situation &situation, Admission &admission) {
        if (!header.readable) {
            return std::nullopt;
        }
        return settleAdmission(command, situation, admission);
    }

    std::optional<int> refuseImpossible(const CommandIR &command, const ImageInspection &header,
                                        resource::Situation situation) {
        if (!header.readable) {
            return std::nullopt;
        }
        situation.authorized = true; // preferences are judged with the operation that is really going to run
        const Decision decision = resource::decide(situation);
        if (decision.mayProceed()) {
            return std::nullopt;
        }
        return refuse(command, situation, decision);
    }

    std::optional<int> stopUnderCriticalPressure(const CommandIR &command) {
        if (querySystemMemory().pressure != MemoryPressure::Critical) {
            return std::nullopt;
        }
        return reportFailure(command.options.json, error_code::kResourceRefused,
                             "the system reported critical memory pressure while the image was being processed, so it "
                             "was stopped before the output was saved. Nothing was written. Close other programs and "
                             "try again.",
                             command.options.allowLargeImage ? "--allow-large-image does not change this." : "");
    }

    AdmittedImage loadAdmitted(const CommandIR &command, const ImageInspection &header, Admission &admission) {
        AdmittedImage result;
        result.loaded = loadOrientedImage(header);
        if (result.loaded.samplesAboveMaximum) {
            printWarningLine(std::cerr, "Some samples are above the maximum value the file declares. They were read as "
                                        "that maximum.");
        }
        if (result.loaded.status != ImageLoadStatus::Ok || !admission.situation.image) {
            return result;
        }
        resource::Situation actual = admission.situation;
        actual.system.pressure = querySystemMemory().pressure; // decoding takes time, and memory
        actual.image->width = static_cast<std::uint64_t>(result.loaded.image.cols);
        actual.image->height = static_cast<std::uint64_t>(result.loaded.image.rows);
        actual.image->bytesPerSample = static_cast<int>(result.loaded.image.elemSize1());
        // A permission covers what it was given for. A picture that turns out to need more is judged afresh.
        const auto estimate = resource::estimateMemory(actual.operation, *actual.image, actual.output);
        const bool covered = admission.granted && estimate && estimate->bytes <= admission.approvedBytes &&
                             actual.image->width * actual.image->height <= admission.approvedPixels;
        actual.authorized = covered || command.options.allowLargeImage;
        result.refused = settleAdmission(command, actual, admission);
        return result;
    }
} // namespace roadscript::cli
