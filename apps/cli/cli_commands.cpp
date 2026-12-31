#include "cli_commands.hpp"

#include "cli_debug_artifacts.hpp"
#include "cli_diagnostics.hpp"
#include "cli_dsl_runtime.hpp"
#include "cli_failure.hpp"
#include "cli_file_safety.hpp"
#include "cli_image_encode.hpp"
#include "cli_image_io.hpp"
#include "cli_ir_validation.hpp"
#include "cli_parse.hpp"
#include "cli_print.hpp"
#include "cli_report.hpp"
#include "cli_resource_gate.hpp"
#include "cli_snr.hpp"
#include "cli_text_safety.hpp"

#include "roadscript/watermark/api.hpp"
#include "roadscript/watermark/core.hpp"
#include "roadscript/watermark/extract.hpp"
#include "roadscript/watermark/mosaic_info.hpp"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace roadscript::cli {
    namespace {
        std::optional<ColorMode> prescanColorMode(int argc, char **argv) {
            std::optional<ColorMode> parsed;
            for (int i = 1; i < argc; ++i) {
                if (argv[i] == nullptr || std::string_view(argv[i]) != "--color") {
                    continue;
                }
                if (i + 1 >= argc || argv[i + 1] == nullptr) {
                    return std::nullopt;
                }
                const std::string value = argv[++i];
                if (value == "auto") {
                    parsed = ColorMode::Auto;
                } else if (value == "always") {
                    parsed = ColorMode::Always;
                } else if (value == "never") {
                    parsed = ColorMode::Never;
                } else {
                    return std::nullopt;
                }
            }
            return parsed;
        }

        namespace fs = std::filesystem;

        std::string loadFailureMessage(ImageLoadStatus status, const std::string &path) {
            const std::string base = "failed to load input image: " + path;
            switch (status) {
                case ImageLoadStatus::NotFound:
                    return base + " (the file does not exist)";
                case ImageLoadStatus::NotAFile:
                    return base + " (not a regular file)";
                case ImageLoadStatus::Inconsistent:
                    return base + " (it changed while being read, or its header does not match its contents)";
                default:
                    return base + " (not a readable image in a supported format)";
            }
        }

        int reportLoadFailure(bool jsonMode, const LoadedImage &loaded, const std::string &path,
                              const std::string &example, const std::string &note = {}) {
            if (allocationFailed() || loaded.status == ImageLoadStatus::OutOfMemory) {
                return reportOutOfMemory(jsonMode, "Nothing was written.");
            }
            const std::string_view code = loaded.status == ImageLoadStatus::NotFound
                ? error_code::kInputNotFound
                : error_code::kInvalidImage;
            reportFailure(jsonMode, code, loadFailureMessage(loaded.status, path), note);
            if (!jsonMode) {
                printTryLine(std::cerr, example);
            }
            return 1;
        }

        constexpr const char *kUnsupportedPixels = "unsupported image format";
        constexpr const char *kUnsupportedEmbedPixels =
            "unsupported image format (8-bit grayscale, color or color with alpha only)";

        constexpr const char *kUnreadableMasks =
            "the BMP colour masks are missing, overlapping or broken, so the picture's colours cannot be read reliably. "
            "Nothing was decoded.";
        constexpr const char *kOneBitPam =
            "PAM images with a maximum value of 1 are not read correctly. Nothing was decoded.";
        constexpr const char *kDamagedTransparency =
            "The PNG's transparency entry (tRNS) is damaged or misplaced and was ignored, so the pixels it was meant to "
            "make transparent are read as opaque.";

        // What the header must give before anything is decoded: a size, without which neither the limits the user set
        // nor the memory needed can be judged, and which the decoder needs too. The limits are applied to it here, so
        // that a picture over a limit is refused before any pixel buffer exists. Returns 0 to go on.
        int checkHeader(const ImageInspection &header, const CommandIR &command, const std::string &example) {
            const CommonOptions &options = command.options;
            if (!header.readable) {
                return 0; // a file that cannot be opened is reported by the loader
            }
            if (const std::optional<ImageSize> size = header.orientedSize()) {
                if (const int status = checkImageGuardrails(size->width, size->height, command)) {
                    return status;
                }
                if (header.source.maskedBytes && (*header.source.maskedBytes)[0] < 0) {
                    return reportFailure(options.json, error_code::kInvalidImage, kUnreadableMasks,
                                         "Save the picture again as a PNG or a 24-bit BMP.");
                }
                if (isOneBitPam(header)) {
                    return reportFailure(options.json, error_code::kInvalidImage, kOneBitPam,
                                         "Save the picture again as a PNG.");
                }
                return 0;
            }
            LoadedImage undecoded;
            undecoded.status = ImageLoadStatus::Undecodable;
            const bool limited = options.maxWidth || options.maxHeight || options.maxPixels;
            return reportLoadFailure(
                options.json, undecoded, options.inputPath, example,
                header.format == ImageFormat::Unrecognized || !limited
                    ? std::string()
                    : "Its header does not give a usable size, so the size limit could not be checked. Nothing was "
                      "decoded.");
        }

        // What `embed` and `extract` work on: 8-bit samples in one, three or four channels. It is judged on the pixels as
        // decoded: a grey-scale PNG with alpha is stored in two channels and decoded into four.
        bool pixelsSupported(const cv::Mat &image) {
            return image.depth() == CV_8U &&
                   (image.channels() == 1 || image.channels() == 3 || image.channels() == 4);
        }

        // The same question, asked of the header: 16-bit samples, or grey with alpha from a PAM file.
        // A size past the decoder's own limits is left to the decoder, which says so.
        bool headerShowsUnsupportedPixels(const ImageInspection &header) {
            const std::optional<ImageSize> size = header.source.size;
            return size && size->width <= (1u << 20) && size->height <= (1u << 20) &&
                   header.pixelCount() <= (1u << 30) &&
                   (header.decoded.bytesPerSample == 2 || header.decoded.channels == 2);
        }

        // Refuses any command whose outputs would land on a file it reads, on another of its outputs, on a file the
        // surrounding workflow depends on, or (for diagnostic output) on a picture.
        std::optional<std::string> findPathConflict(const CommandIR &command) {
            const CommonOptions &options = command.options;
            struct Target {
                const char *name;
                const std::string *path;
                bool diagnostic;
            };
            std::vector<Target> targets;
            if (commandAllowsOutput(command.kind)) {
                targets.push_back({"--out", &options.outputPath, false});
            }
            targets.push_back({"--debug-json", &options.debugJsonPath, true});
            targets.push_back({"--debug-svg", &options.debugSvgPath, true});

            for (std::size_t i = 0; i < targets.size(); ++i) {
                const Target &target = targets[i];
                const std::string &path = *target.path;
                if (path.empty()) {
                    continue;
                }
                const std::string prefix = std::string(target.name) + " " + path + " ";
                if (pathsReferToSameFile(path, options.inputPath)) {
                    return prefix + "is the input image. Choose a different path; the original is never overwritten.";
                }
                if (pathsReferToSameFile(path, options.keyFilePath)) {
                    return prefix + "is the key file. Choose a different path.";
                }
                for (std::size_t k = 0; k < i; ++k) {
                    if (pathsReferToSameFile(path, *targets[k].path)) {
                        return prefix + "is also the " + targets[k].name + " path. Choose a different path.";
                    }
                }
                for (const std::string &written : options.repeatedOutputs) {
                    if (pathsReferToSameFile(path, written)) {
                        return prefix + "was already written by this workflow step. Each pass of a loop needs its own "
                                        "output path.";
                    }
                }
                for (const std::string &used : options.protectedPaths) {
                    if (pathsReferToSameFile(path, used)) {
                        return prefix + "is a file this workflow already uses. Choose a different path.";
                    }
                }
                if (target.diagnostic && looksLikeImageFile(path)) {
                    return prefix + "is an image file. Diagnostic output never replaces an image.";
                }
            }
            return std::nullopt;
        }

        // A file that is already at a destination is replaced only with permission. Checked before any processing
        // starts, and enforced again at the moment each file is published.
        std::optional<std::string> findExistingOutput(const CommandIR &command, std::string &note) {
            const CommonOptions &options = command.options;
            struct Target {
                const char *name;
                const std::string *path;
            };
            std::vector<Target> targets;
            if (commandAllowsOutput(command.kind)) {
                targets.push_back({"--out", &options.outputPath});
            }
            targets.push_back({"--debug-json", &options.debugJsonPath});
            targets.push_back({"--debug-svg", &options.debugSvgPath});

            for (const Target &target : targets) {
                const std::string &path = *target.path;
                std::error_code ec;
                if (path.empty() || !fs::is_regular_file(resolveDestinationPath(path), ec)) {
                    continue; // new, or a device or pipe
                }
                const std::string what = std::string(target.name) + " " + path + " ";
                for (const std::string &written : options.earlierOutputs) {
                    if (!options.overwrite && pathsReferToSameFile(path, written)) {
                        note = "Add `overwrite: true` to the later step if it is meant to replace that file.";
                        return what + "was already written by an earlier step of this workflow.";
                    }
                }
                if (!options.overwrite && !options.overwriteExisting) {
                    note = options.inWorkflow
                        ? "Add `overwrite: true` to the step, run with --overwrite, or choose another path."
                        : "Add --overwrite to replace it, or choose another path.";
                    return what + "already exists.";
                }
            }
            return std::nullopt;
        }

        bool mayReplace(const CommonOptions &options) {
            return options.overwrite || options.overwriteExisting;
        }

        std::string fileExtension(const std::string &path) {
            return fs::path(path).extension().string();
        }

        cv::Mat ensureBGRA(const cv::Mat &image) {
            if (image.empty()) {
                throw std::runtime_error("image is empty");
            }

            if (image.type() == CV_8UC4) {
                return image;
            } else if (image.type() == CV_8UC3) {
                cv::Mat bgra;
                cv::cvtColor(image, bgra, cv::COLOR_BGR2BGRA);
                return bgra;
            } else if (image.type() == CV_8UC1) {
                cv::Mat bgra;
                cv::cvtColor(image, bgra, cv::COLOR_GRAY2BGRA);
                return bgra;
            } else {
                throw std::runtime_error("unsupported image format");
            }
        }

        cv::Mat ensureBGR(const cv::Mat &image) {
            if (image.empty()) {
                throw std::runtime_error("image is empty");
            }

            if (image.type() == CV_8UC3) {
                return image;
            } else if (image.type() == CV_8UC4) {
                cv::Mat bgr;
                cv::cvtColor(image, bgr, cv::COLOR_BGRA2BGR);
                return bgr;
            } else if (image.type() == CV_8UC1) {
                cv::Mat bgr;
                cv::cvtColor(image, bgr, cv::COLOR_GRAY2BGR);
                return bgr;
            } else {
                throw std::runtime_error("unsupported image format");
            }
        }

        constexpr const char *kTransparencyLostWarning =
            "The selected output format does not support transparency. The output image is opaque.";

        // The smallest alpha value in the picture: 255 when it is opaque, 0 when some pixel is fully transparent.
        int lowestAlpha(const cv::Mat &bgra) {
            int lowest = 255;
            for (int y = 0; y < bgra.rows && lowest > 0; ++y) {
                const cv::Vec4b *row = bgra.ptr<cv::Vec4b>(y);
                for (int x = 0; x < bgra.cols; ++x) {
                    lowest = std::min<int>(lowest, row[x][3]);
                }
            }
            return lowest;
        }

        // WebP output is lossless, but by default the encoder discards the colour under fully transparent pixels, which
        // carries part of the watermark. Only such a picture is encoded with that colour preserved, so other files stay
        // as they were.
        std::vector<int> encodingOptions(const std::string &extension, int leastAlpha) {
#if CV_VERSION_MAJOR >= 5
            std::string format = extension;
            for (char &c : format) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            if (leastAlpha == 0 && format.rfind(".webp", 0) == 0) {
                return {cv::IMWRITE_WEBP_LOSSLESS_MODE, cv::IMWRITE_WEBP_LOSSLESS_PRESERVE_COLOR};
            }
#else
            static_cast<void>(extension);
            static_cast<void>(leastAlpha);
#endif
            return {};
        }

        struct VerificationOutcome {
            bool passed = false;
            bool keptAlpha = false; // the encoded file has an alpha channel
            bool outOfMemory = false;
            std::string detail;
            double milliseconds = 0.0;
        };

        // Recovers the message from the encoded file itself, with the settings it was embedded with and nothing else.
        VerificationOutcome verifyEncodedFile(const std::string &path, const CommonOptions &options) {
            VerificationOutcome outcome;
            const auto start = std::chrono::steady_clock::now();
            const LoadedImage written = loadOrientedImage(path);
            if (written.status != ImageLoadStatus::Ok) {
                outcome.detail = "the encoded file could not be read back";
                outcome.outOfMemory = allocationFailed() || written.status == ImageLoadStatus::OutOfMemory;
            } else {
                outcome.keptAlpha = written.image.channels() == 4;
                roadscript::watermark::DecodeOptions decodeOptions;
                decodeOptions.protocol = options.protocol;
                decodeOptions.step = options.step;
                decodeOptions.key = options.key;
                decodeOptions.useKeyedSpatialShuffle = usesKeyedShuffle(options.layout);
                decodeOptions.enableStepSearch = false;
                const auto decoded =
                    roadscript::watermark::decodeFromBGR(ensureBGR(written.image), decodeOptions);
                outcome.passed = decoded.ok && decoded.message == options.message;
                if (!outcome.passed) {
                    outcome.outOfMemory = allocationFailed() || mentionsAllocationFailure(decoded.reason);
                    outcome.detail = decoded.ok
                        ? "the recovered message differs from the original"
                        : "recovery failed: " + (decoded.failureReason.empty() ? decoded.reason : decoded.failureReason);
                }
            }
            outcome.milliseconds = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            return outcome;
        }

        roadscript::watermark::BGRAView makeView(const cv::Mat &image) {
            return roadscript::watermark::BGRAView{
                image.ptr<std::uint8_t>(),
                image.cols,
                image.rows,
                static_cast<int>(image.step)
            };
        }

        roadscript::watermark::BGRAViewMut makeViewMut(cv::Mat &image) {
            return roadscript::watermark::BGRAViewMut{
                image.ptr<std::uint8_t>(),
                image.cols,
                image.rows,
                static_cast<int>(image.step)
            };
        }

        double millisecondsSince(std::chrono::steady_clock::time_point start) {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        std::string formatSeconds(double milliseconds) {
            char text[32];
            std::snprintf(text, sizeof text, "%.2f s", milliseconds / 1000.0);
            return text;
        }

        // Only what differs from the defaults; nothing when everything is default.
        std::string describeSettings(const CommonOptions &options, LayoutMode usualLayout) {
            std::string text;
            const auto add = [&text](const std::string &part) { text += (text.empty() ? "" : ", ") + part; };
            if (options.step != 30.0f) {
                char step[32];
                std::snprintf(step, sizeof step, "step %g", static_cast<double>(options.step));
                add(step);
            }
            if (options.layout != usualLayout) {
                add(layoutToString(options.layout) + " layout");
            }
            if (options.enableStepSearch) {
                add("step search");
            }
            return text;
        }

        constexpr const char *kIncompleteWarning =
            "The JPEG file is incomplete (it ends before its end-of-image marker), so part of the picture is missing.";

        // A recovery that ran to the end and found nothing. Anything else the Engine reports is shown as it is.
        bool foundNothing(const std::string &failureReason) {
            for (const char *known : {"no_header", "wrong_key_or_corrupted", "no_valid_decode", "invalid_header",
                                      "crc_mismatch", "payload_extract_failed", "unreasonable_length",
                                      "metadata_not_recovered"}) {
                if (failureReason == known) {
                    return true;
                }
            }
            return false;
        }

        std::string bytesText(unsigned long long count) {
            return formatCount(count) + (count == 1 ? " byte" : " bytes");
        }

        int reportTooLong(const CommonOptions &options, std::size_t messageBytes, int maximum, int width, int height) {
            // JSON keeps its wording as it was; on screen the dimensions are written as everywhere else.
            const std::string size = std::to_string(width) + (options.json ? " x " : " \u00d7 ") + std::to_string(height);
            if (maximum == 0) {
                return reportFailure(options.json, error_code::kCapacity,
                                     "this image is too small to hold a message (" + size + ").");
            }
            return reportFailure(options.json, error_code::kCapacity,
                                 "the message is too long for this image: " + std::to_string(messageBytes) +
                                     " bytes, and a " + size + " image holds at most " + std::to_string(maximum) + ".",
                                 "Shorten the message or use a larger image.");
        }

        // How the Engine says that a message is too long for Mosaic's cells on this image.
        bool isMosaicCapacityError(const std::string &error) {
            return error.find("fragment packet") != std::string::npos ||
                error.find("fragment payload too large") != std::string::npos;
        }

        constexpr const char *kMosaicTooLong =
            "the message is too long for a Mosaic watermark on this image.";
        constexpr const char *kMosaicTooLongNote =
            "Shorten the message, use a larger image, or use the default classic protocol.";

        resource::Operation decodeOperation(const CommonOptions &options) {
            if (roadscript::watermark::isMosaicProtocol(options.protocol)) {
                return resource::Operation::MosaicDecode;
            }
            return options.enableStepSearch ? resource::Operation::ClassicSearch : resource::Operation::ClassicDecode;
        }

        // Whether `info` may have to try the embedding in memory, which is as costly as embedding: Mosaic with a
        // message, for a picture `embed` would take. Whether the message could fit at all is for the plan to say.
        bool mayTryEmbedding(const CommonOptions &options, const ImageInspection &header, bool incomplete) {
            return options.hasMessage && !incomplete && header.orientedSize() &&
                   !headerShowsUnsupportedPixels(header) &&
                   roadscript::watermark::isMosaicProtocol(options.protocol);
        }

        int cmdInfo(CommandIR &command, std::string_view argv0) {
            CommonOptions &options = command.options;
            if (resolveCommandKeySource(command) != 0 || validateCommandRequirements(command, argv0) != 0) {
                return kExitUsage;
            }

            const std::string example = std::string(argv0) + " info --in photo.jpg";
            const ImageInspection header = inspectImage(options.inputPath);
            const bool incomplete = jpegIsIncomplete(options.inputPath);
            Stages stages(options);
            if (checkHeader(header, command, example) != 0 ||
                (options.hasMessage && checkMessageGuardrail(options.message, command) != 0)) {
                return kExitFailure;
            }
            // The Engine's plan says whether there is anything to try. What it allocates grows with the picture, so a
            // picture that could never be processed is refused before it. It is made once and used for the report too.
            std::optional<roadscript::watermark::MosaicInfoPlan> planned;
            bool trying = false;
            if (mayTryEmbedding(options, header, incomplete)) {
                if (const auto status = refuseImpossible(
                        command, header,
                        describeSituation(command, header, resource::Operation::Information, false))) {
                    return *status;
                }
                const ImageSize size = *header.orientedSize();
                planned = roadscript::watermark::planMosaicInfoExperimental(static_cast<int>(size.width),
                                                                            static_cast<int>(size.height));
                trying = planned->reason != "Mosaic is not included in this build" && planned->supported &&
                         static_cast<unsigned long long>(options.message.size()) <=
                             static_cast<unsigned long long>(planned->effectivePayloadBytes);
            }
            Admission admission;
            if (const auto status = admitInput(
                    command, header,
                    describeSituation(command, header,
                                      trying ? resource::Operation::MosaicEmbed : resource::Operation::Information,
                                      trying),
                    admission)) {
                return *status;
            }
            stages.reading(fileSizeOrZero(options.inputPath));
            const AdmittedImage admitted = loadAdmitted(command, header, admission);
            const LoadedImage &loaded = admitted.loaded;
            if (loaded.status != ImageLoadStatus::Ok) {
                return reportLoadFailure(options.json, loaded, options.inputPath, example);
            }
            if (admitted.refused) {
                return *admitted.refused;
            }
            const cv::Mat &image = loaded.image;
            if (checkImageGuardrails(image.cols, image.rows, command) != 0) {
                return kExitFailure;
            }
            stages.end();
            if (incomplete && !options.json) {
                printWarningLine(std::cerr, kIncompleteWarning);
            }
            if (header.source.damagedTransparency) {
                printWarningLine(std::cerr, std::string(kDamagedTransparency) + " `embed` would not keep it.");
            }
            const std::size_t messageBytes = options.message.size();

            // What every human-readable report starts with. An incomplete file, or one whose pixels `embed` does not
            // take, can be looked at, but nothing about its capacity is offered as usable: `embed` refuses it.
            const bool unsupported = !pixelsSupported(image);
            const bool embeddable = !incomplete && !unsupported;
            const auto printImageSection = [&]() {
                printTitle(std::cout, "Image Information");
                std::cout << "\n";
                printSectionHeader(std::cout, "IMAGE");
                printImageRows(std::cout, options.inputPath, image.cols, image.rows);
                if (incomplete) {
                    printKeyValue(std::cout, "Integrity", "incomplete (no end-of-image marker)");
                }
                std::cout << "\n";
                printSectionHeader(std::cout, "CAPACITY");
                printKeyValue(std::cout, "Protocol", formatProtocolLabel(options.protocol));
            };
            const auto printNotSuitable = [&]() {
                printKeyValue(std::cout, "Embedding", "not suitable");
                if (unsupported) {
                    printTextLine(std::cout, std::string("`embed` takes 8-bit grayscale, color or color with alpha, and "
                                                         "this picture has ") +
                                      (image.depth() != CV_8U ? "16-bit samples." : "two channels."));
                }
                printTextLine(std::cout, "`embed` refuses this file, so no usable capacity is reported.");
                if (options.hasMessage) {
                    printKeyValue(std::cout, "Message", bytesText(messageBytes) + " (UTF-8)");
                }
            };
            // In JSON the figures that follow from the dimensions are given all the same, marked as not usable.
            const auto jsonNotEmbeddable = [&](bool &first) {
                if (incomplete) {
                    jsonFieldBool(std::cout, first, "input_incomplete", true);
                }
                if (unsupported) {
                    jsonFieldBool(std::cout, first, "input_unsupported", true);
                }
                if (!embeddable) {
                    jsonFieldBool(std::cout, first, "embeddable", false);
                }
            };

            // For a picture `embed` refuses, the report on screen gives no figures, so none are worked out.
            if (!embeddable && !options.json) {
                printImageSection();
                if (!roadscript::watermark::isMosaicProtocol(options.protocol)) {
                    if (const std::string settings = describeSettings(options, LayoutMode::CenterRing);
                        !settings.empty()) {
                        printKeyValue(std::cout, "Settings", settings);
                    }
                }
                printNotSuitable();
                return 0;
            }

            if (roadscript::watermark::isMosaicProtocol(options.protocol)) {
                const bool samePicture = planned &&
                    header.orientedSize()->width == static_cast<std::uint32_t>(image.cols) &&
                    header.orientedSize()->height == static_cast<std::uint32_t>(image.rows);
                const auto plan = samePicture
                    ? *planned
                    : roadscript::watermark::planMosaicInfoExperimental(image.cols, image.rows);
                // A Classic-only Engine build answers every plan with this reason.
                const bool available = plan.reason != "Mosaic is not included in this build";
                // The plan's byte count is an upper bound: smaller images hold less, and the Engine does not say how
                // much. Whether a given message fits is answered by embedding it, in memory only.
                bool fits = embeddable && plan.supported &&
                    static_cast<unsigned long long>(messageBytes) <=
                        static_cast<unsigned long long>(plan.effectivePayloadBytes);
                if (options.hasMessage && available && fits) {
                    cv::Mat source = ensureBGRA(image);
                    stages.setImage(source.cols, source.rows);
                    stages.begin("Checking whether the message fits");
                    cv::Mat trial(source.rows, source.cols, source.type());
                    roadscript::watermark::EmbedOptions embedOptions;
                    embedOptions.protocol = options.protocol;
                    embedOptions.step = options.step;
                    embedOptions.key = options.key;
                    embedOptions.useKeyedSpatialShuffle = usesKeyedShuffle(options.layout);
                    const auto result = roadscript::watermark::embedBGRAWithResult(
                        makeView(source), makeViewMut(trial), options.message, embedOptions);
                    if (!result.ok) {
                        if (allocationFailed() || mentionsAllocationFailure(result.error)) {
                            return reportOutOfMemory(options.json, "Nothing was written.");
                        }
                        if (!isMosaicCapacityError(result.error)) {
                            return reportFailure(options.json, error_code::kProcessing, result.error);
                        }
                        fits = false;
                    }
                }

                if (options.json) {
                    bool first = true;
                    std::cout << "{\n";
                    jsonFieldString(std::cout, first, "status", "OK");
                    jsonFieldString(std::cout, first, "input", options.inputPath);
                    jsonFieldString(std::cout, first, "protocol", protocolToString(options.protocol));
                    jsonFieldInt(std::cout, first, "width", image.cols);
                    jsonFieldInt(std::cout, first, "height", image.rows);
                    jsonFieldDouble(std::cout, first, "step", options.step, 2);
                    jsonFieldString(std::cout, first, "layout", "mosaic-6x6-experimental");
                    jsonFieldString(std::cout, first, "key_mode", options.key.has_value() ? "provided" : "none");
                    jsonFieldBool(std::cout, first, "experimental", true);
                    jsonFieldBool(std::cout, first, "embed_implemented", available);
                    jsonFieldBool(std::cout, first, "decode_implemented", available);
                    jsonFieldBool(std::cout, first, "supported", plan.supported);
                    if (!plan.reason.empty()) {
                        jsonFieldString(std::cout, first, "reason", plan.reason);
                    }
                    jsonFieldInt(std::cout, first, "raw_usable_capacity_bits", plan.rawUsableCapacityBits);
                    jsonFieldInt(std::cout, first, "overhead_bits", plan.overheadBits);
                    jsonFieldInt(std::cout, first, "effective_payload_bits", plan.effectivePayloadBits);
                    jsonFieldInt(std::cout, first, "effective_payload_bytes", plan.effectivePayloadBytes);
                    jsonFieldBool(std::cout, first, "capacity_is_upper_bound", true);
                    jsonFieldInt(std::cout, first, "locator_cells", plan.locatorCellCount);
                    jsonFieldInt(std::cout, first, "timing_cells", plan.timingCellCount);
                    jsonFieldInt(std::cout, first, "metadata_cells", plan.metadataCellCount);
                    jsonFieldInt(std::cout, first, "metadata_copies", plan.metadataCopies);
                    jsonFieldInt(std::cout, first, "data_cells", plan.dataCellCount);
                    jsonFieldInt(std::cout, first, "fragment_count", plan.fragmentCount);
                    jsonFieldInt(std::cout, first, "source_fragment_count", plan.sourceFragmentCount);
                    jsonFieldInt(std::cout, first, "parity_count", plan.parityCount);
                    jsonFieldBool(std::cout, first, "local_search_planned_default", plan.localSearchPlannedDefault);
                    if (options.hasMessage) {
                        jsonFieldInt(std::cout, first, "message_bytes", static_cast<int>(messageBytes));
                        jsonFieldBool(std::cout, first, "fits", fits);
                    }
                    jsonNotEmbeddable(first);
                    std::cout << "\n}\n";
                    return 0;
                }

                printImageSection();
                printKeyValue(std::cout, "Embed and extract", available ? "available (experimental)" : "not in this build");
                printKeyValue(std::cout, "Supported", formatBoolYesNo(plan.supported));
                printKeyValue(std::cout, "Minimum dimension",
                              std::to_string(roadscript::watermark::MOSAIC_V2_MIN_SUPPORTED_DIMENSION) +
                                  " px on each side");
                if (!plan.reason.empty()) {
                    printKeyValue(std::cout, "Reason", plan.reason);
                }
                if (plan.supported) {
                    printKeyValue(std::cout, "Usable message",
                                  "up to " + bytesText(static_cast<unsigned long long>(plan.effectivePayloadBytes)) +
                                      "; smaller images hold less");
                }
                if (options.hasMessage) {
                    printKeyValue(std::cout, "Message", bytesText(messageBytes) + " (UTF-8)");
                    printKeyValue(std::cout, "Fits", formatBoolYesNo(fits));
                    if (available && plan.supported) {
                        printTextLine(std::cout, "Mosaic capacity is an upper bound; fit is checked by embedding in "
                                                 "memory. Nothing is written.");
                    }
                }
                return 0;
            }

            const ClassicCapacity capacity =
                classicCapacity(image.cols, image.rows, usesKeyedShuffle(options.layout));
            const std::size_t encodedBytes = messageBytes + static_cast<std::size_t>(capacity.overheadBytes);
            // The capacity figures follow from the dimensions alone; `fits` answers whether `embed` would take this file.
            const bool fits = embeddable && messageBytes <= static_cast<std::size_t>(capacity.maxMessageBytes);

            if (options.json) {
                bool first = true;
                std::cout << "{\n";
                jsonFieldString(std::cout, first, "status", "OK");
                jsonFieldString(std::cout, first, "input", options.inputPath);
                jsonFieldString(std::cout, first, "protocol", protocolToString(options.protocol));
                jsonFieldInt(std::cout, first, "width", image.cols);
                jsonFieldInt(std::cout, first, "height", image.rows);
                jsonFieldDouble(std::cout, first, "step", options.step, 2);
                jsonFieldString(std::cout, first, "layout", layoutToString(options.layout));
                jsonFieldString(std::cout, first, "key_mode", options.key.has_value() ? "provided" : "none");
                jsonFieldInt(std::cout, first, "capacity_bits", capacity.totalBits);
                jsonFieldInt(std::cout, first, "capacity_bytes", capacity.totalBytes);
                jsonFieldInt(std::cout, first, "overhead_bytes", capacity.overheadBytes);
                jsonFieldInt(std::cout, first, "max_message_bytes", capacity.maxMessageBytes);
                if (options.hasMessage) {
                    const double utilization = capacity.totalBits > 0
                        ? 800.0 * static_cast<double>(encodedBytes) / static_cast<double>(capacity.totalBits)
                        : 0.0;
                    jsonFieldInt(std::cout, first, "message_bytes", static_cast<int>(messageBytes));
                    jsonFieldInt(std::cout, first, "encoded_bytes", static_cast<int>(encodedBytes));
                    jsonFieldInt(std::cout, first, "required_bits", static_cast<int>(encodedBytes * 8));
                    jsonFieldDouble(std::cout, first, "utilization_percent", utilization, 2);
                    jsonFieldBool(std::cout, first, "fits", fits);
                }
                jsonNotEmbeddable(first);
                std::cout << "\n}\n";
                return 0;
            }

            printImageSection();
            if (const std::string settings = describeSettings(options, LayoutMode::CenterRing); !settings.empty()) {
                printKeyValue(std::cout, "Settings", settings);
            }
            printKeyValue(std::cout, "Usable message",
                          bytesText(static_cast<unsigned long long>(capacity.maxMessageBytes)));
            printKeyValue(std::cout, "Encoded capacity",
                          bytesText(static_cast<unsigned long long>(capacity.totalBytes)));
            printKeyValue(std::cout, "Protocol overhead",
                          bytesText(static_cast<unsigned long long>(capacity.overheadBytes)));
            if (options.hasMessage) {
                printKeyValue(std::cout, "Message", bytesText(messageBytes) + " (UTF-8)");
                // Over the protocol's own length limit a huge image still has room, so a percentage would mislead.
                const bool overProtocolLimit =
                    !fits && static_cast<long long>(encodedBytes) * 8 <= capacity.totalBits;
                if (!overProtocolLimit) {
                    printKeyValue(std::cout, "Capacity used",
                                  formatCapacityUsed(static_cast<long long>(encodedBytes) * 8, capacity.totalBits,
                                                     messageBytes == 0, fits));
                }
                printKeyValue(std::cout, "Fits", formatBoolYesNo(fits));
            }
            return 0;
        }

        int cmdEmbed(CommandIR &command, std::string_view argv0) {
            auto start = std::chrono::steady_clock::now();
            CommonOptions &options = command.options;
            if (resolveCommandKeySource(command) != 0 || validateCommandRequirements(command, argv0) != 0) {
                return kExitUsage;
            }

            // Every destination is checked before any work starts.
            if (const auto conflict = findPathConflict(command)) {
                return reportFailure(options.json, error_code::kPathConflict, *conflict);
            }
            const std::string destination = resolveDestinationPath(options.outputPath);
            if (const auto problem = destinationProblem(destination)) {
                return reportFailure(options.json, error_code::kOutputWrite,
                                     "cannot write " + options.outputPath + ": " + *problem);
            }
            if (!isSupportedOutputPath(options.outputPath)) {
                return reportFailure(options.json, error_code::kUnsupportedOutput,
                                     unsupportedOutputMessage(options.outputPath));
            }
            std::string existingNote;
            if (const auto existing = findExistingOutput(command, existingNote)) {
                return reportFailure(options.json, error_code::kOutputExists, *existing, existingNote);
            }
            const ImageInspection header = inspectImage(options.inputPath);
            if (jpegIsIncomplete(options.inputPath)) {
                return reportFailure(
                    options.json,
                    error_code::kIncompleteImage,
                    "the input image is incomplete: " + options.inputPath + " ends before its end-of-image marker, "
                    "so part of the picture is missing. Nothing was written.",
                    "Get a complete copy. If the whole picture does show elsewhere, save it again and retry."
                );
            }

            Stages stages(options);
            const std::string example =
                std::string(argv0) + " embed --in photo.jpg --out marked.png --message \"hello\"";
            const bool mosaic = roadscript::watermark::isMosaicProtocol(options.protocol);
            if (checkHeader(header, command, example) != 0) {
                return kExitFailure;
            }
            if (headerShowsUnsupportedPixels(header)) {
                // Refused without decoding, after the message limit the user set. How long a message the picture could
                // hold is not worked out: it could not be used.
                if (checkMessageGuardrail(options.message, command) != 0) {
                    return kExitFailure;
                }
                return reportFailure(options.json, error_code::kInvalidImage, kUnsupportedEmbedPixels);
            }
            if (checkMessageGuardrail(options.message, command) != 0) {
                return kExitFailure;
            }
            const resource::Situation situation = describeSituation(
                command, header,
                mosaic ? resource::Operation::MosaicEmbed : resource::Operation::ClassicEmbed, true);
            // Before anyone is asked about the size of the picture, a message that cannot fit it is said. A picture
            // that is refused without a question has nothing worked out for it.
            if (!mosaic && resource::decide(situation).verdict == resource::Verdict::NeedsConfirmation &&
                mayAskForConfirmation(options)) {
                const int width = static_cast<int>(situation.image->width);
                const int height = static_cast<int>(situation.image->height);
                const ClassicCapacity planned = classicCapacity(width, height, usesKeyedShuffle(options.layout));
                if (options.message.size() > static_cast<std::size_t>(planned.maxMessageBytes)) {
                    return reportTooLong(options, options.message.size(), planned.maxMessageBytes, width, height);
                }
            }
            // Likewise a picture too narrow for Mosaic: the Engine's own reason, not a question about its size.
            if (mosaic && situation.image &&
                std::min(situation.image->width, situation.image->height) <
                    static_cast<std::uint64_t>(roadscript::watermark::MOSAIC_V2_MIN_SUPPORTED_DIMENSION) &&
                resource::decide(situation).verdict == resource::Verdict::NeedsConfirmation) {
                const auto plan = roadscript::watermark::planMosaicInfoExperimental(
                    static_cast<int>(situation.image->width), static_cast<int>(situation.image->height));
                if (!plan.supported) {
                    return reportFailure(options.json, error_code::kProcessing, plan.reason);
                }
            }
            Admission admission;
            if (const auto status = admitInput(command, header, situation, admission)) {
                return *status;
            }

            stages.reading(fileSizeOrZero(options.inputPath));
            AdmittedImage admitted = loadAdmitted(command, header, admission);
            LoadedImage &loaded = admitted.loaded;
            if (loaded.status != ImageLoadStatus::Ok) {
                return reportLoadFailure(options.json, loaded, options.inputPath, example);
            }
            if (admitted.refused) {
                return *admitted.refused;
            }
            start += admission.waited; // time spent at a question is not processing time
            if (checkImageGuardrails(loaded.image.cols, loaded.image.rows, command) != 0) {
                return kExitFailure;
            }
            if (!pixelsSupported(loaded.image)) {
                return reportFailure(options.json, error_code::kInvalidImage, kUnsupportedEmbedPixels);
            }

            const ClassicCapacity capacity =
                classicCapacity(loaded.image.cols, loaded.image.rows, usesKeyedShuffle(options.layout));
            if (!mosaic && options.message.size() > static_cast<std::size_t>(capacity.maxMessageBytes)) {
                return reportTooLong(options, options.message.size(), capacity.maxMessageBytes,
                                     loaded.image.cols, loaded.image.rows);
            }

            if (header.source.damagedTransparency) {
                printWarningLine(std::cerr, std::string(kDamagedTransparency) + " The output does not keep it.");
            }
            cv::Mat inputBGRA = ensureBGRA(loaded.image);

            const int width = inputBGRA.cols;
            const int height = inputBGRA.rows;
            stages.setImage(width, height);
            const bool sourceHasAlpha = loaded.image.channels() == 4;
            // inputBGRA has the same color and alpha values, so the decoded picture is not needed again.
            loaded.image.release();

            cv::Mat outputBGRA(inputBGRA.rows, inputBGRA.cols, inputBGRA.type());
            stages.begin("Embedding watermark");
            const auto embedStart = std::chrono::steady_clock::now();
            roadscript::watermark::EmbedOptions embedOptions;
            embedOptions.protocol = options.protocol;
            embedOptions.step = options.step;
            embedOptions.key = options.key;
            embedOptions.preserveContrast = false;
            embedOptions.useKeyedSpatialShuffle = usesKeyedShuffle(options.layout);
            const auto embedResult = roadscript::watermark::embedBGRAWithResult(
                makeView(inputBGRA),
                makeViewMut(outputBGRA),
                options.message,
                embedOptions
            );
            const auto embedEnd = std::chrono::steady_clock::now();
            if (!embedResult.ok) {
                if (allocationFailed() || mentionsAllocationFailure(embedResult.error)) {
                    return reportOutOfMemory(options.json, "Nothing was written.");
                }
                if (mosaic && isMosaicCapacityError(embedResult.error)) {
                    return reportFailure(options.json, error_code::kCapacity, kMosaicTooLong, kMosaicTooLongNote);
                }
                return reportFailure(
                    options.json,
                    error_code::kProcessing,
                    embedResult.error.empty() ? "embedBGRA failed." : embedResult.error
                );
            }

            const double snr = signalToNoiseDb(inputBGRA, outputBGRA);
            const int leastAlpha = sourceHasAlpha ? lowestAlpha(inputBGRA) : 255;
            const bool sourceTransparent = leastAlpha < 255;
            // Nothing below reads the input pixels. Freeing them here keeps them out of the memory that
            // encoding and verification need. outputBGRA is freed as soon as it has been written out.
            inputBGRA.release();
            const double embedTimeMs =
                std::chrono::duration<double, std::milli>(embedEnd - embedStart).count();
            const std::string embedLayout =
                mosaic ? "mosaic-6x6-experimental" : layoutToString(options.layout);
            const int reportedCapacityBits = embedResult.capacityBits;
            const int reportedCapacityBytes = reportedCapacityBits / 8;
            const int reportedRequiredBits = embedResult.requiredBits;
            const double reportedUtilization = embedResult.utilizationPercent;
            const bool reportedFits = reportedRequiredBits <= reportedCapacityBits;

            // Encode into a temporary file next to the destination, recover the message from that file, and only then
            // move it into place. An existing destination is untouched unless all of this succeeds.
            const std::string extension = fileExtension(options.outputPath);
            const std::string saveFailure = "failed to save output image: " + options.outputPath;
            if (const auto status = stopUnderCriticalPressure(command)) {
                return *status;
            }
            stages.begin("Encoding output");
            // The Engine works in BGRA. A picture that had no alpha channel is written without one; a picture that had
            // one keeps it, opaque or not.
            cv::Mat marked = sourceHasAlpha ? outputBGRA : ensureBGR(outputBGRA);
            outputBGRA.release();
            std::vector<unsigned char> encoded;
            const EncodeResult encoding = encodeImage(extension, marked, encodingOptions(extension, leastAlpha), encoded);
            if (encoding == EncodeResult::OutOfMemory) {
                return reportOutOfMemory(options.json, "Nothing was written.");
            }
            if (encoding == EncodeResult::Failed) {
                return reportFailure(options.json, error_code::kEncodingFailed,
                                     saveFailure + " (the image could not be encoded as " + extension + ")");
            }

            AtomicFile output(destination, extension);
            std::string writeError;
            if (!output.write(encoded.data(), encoded.size(), writeError)) {
                return reportFailure(options.json, error_code::kOutputWrite, saveFailure + " (" + writeError + ")");
            }
            const std::uintmax_t outputBytes = encoded.size();
            std::vector<unsigned char>().swap(encoded);
            marked.release();

            if (const auto status = stopUnderCriticalPressure(command)) {
                return *status;
            }
            stages.begin("Verifying watermark");
            const VerificationOutcome verification = verifyEncodedFile(output.temporaryPath(), options);
            if (verification.outOfMemory) {
                return reportOutOfMemory(options.json, "The output could not be verified, so nothing was written.");
            }
            if (!verification.passed) {
                return reportFailure(
                    options.json,
                    error_code::kVerification,
                    "verification failed: the message could not be recovered from the encoded " + extension +
                        " output (" + verification.detail + "). No output was written.",
                    "Your settings were not changed. The default step (30) and lossless PNG output are the most reliable."
                );
            }
            stages.begin("Writing output");
            switch (output.publish(mayReplace(options), writeError)) {
                case PublishResult::Published:
                    break;
                case PublishResult::DestinationExists:
                    return reportFailure(options.json, error_code::kOutputExists,
                                         "--out " + options.outputPath + " was created while the image was being "
                                         "processed, so it was not replaced. Nothing was written.");
                case PublishResult::Failed:
                    return reportFailure(options.json, error_code::kOutputWrite,
                                         saveFailure + " (" + writeError + ")");
            }
            stages.end();
            const double totalTimeMs = millisecondsSince(start);
            // Judged from the file that was written, not from its name. Standard error keeps --json output unchanged.
            if (sourceTransparent && !verification.keptAlpha) {
                printWarningLine(std::cerr, kTransparencyLostWarning);
            }

            if (options.json) {
                bool first = true;
                std::cout << "{\n";
                jsonFieldString(std::cout, first, "status", "OK");
                jsonFieldString(std::cout, first, "input", options.inputPath);
                jsonFieldString(std::cout, first, "output", options.outputPath);
                jsonFieldString(std::cout, first, "protocol", embedResult.protocol);
                jsonFieldInt(std::cout, first, "width", width);
                jsonFieldInt(std::cout, first, "height", height);
                jsonFieldDouble(std::cout, first, "step", options.step, 2);
                jsonFieldString(std::cout, first, "layout", embedLayout);
                jsonFieldString(std::cout, first, "key_mode", options.key.has_value() ? "provided" : "none");
                jsonFieldInt(std::cout, first, "message_bytes", static_cast<int>(options.message.size()));
                jsonFieldInt(std::cout, first, "capacity_bits", reportedCapacityBits);
                jsonFieldInt(std::cout, first, "capacity_bytes", reportedCapacityBytes);
                if (!mosaic) {
                    jsonFieldInt(std::cout, first, "overhead_bytes", capacity.overheadBytes);
                    jsonFieldInt(std::cout, first, "max_message_bytes", capacity.maxMessageBytes);
                }
                jsonFieldInt(std::cout, first, "required_bits", reportedRequiredBits);
                jsonFieldDouble(std::cout, first, "utilization_percent", reportedUtilization, 2);
                jsonFieldBool(std::cout, first, "fits", reportedFits);
                emitMosaicEmbedJsonFields(std::cout, first, embedResult);
                jsonFieldDouble(std::cout, first, "snr", snr, 2);
                jsonFieldDouble(std::cout, first, "embed_time_ms", embedTimeMs, 2);
                jsonFieldBool(std::cout, first, "verified", true);
                jsonFieldDouble(std::cout, first, "verification_time_ms", verification.milliseconds, 2);
                jsonFieldDouble(std::cout, first, "total_time_ms", totalTimeMs, 2);
                std::cout << "\n}\n";
                return 0;
            }

            printTitle(std::cout, "Embedding Result");
            std::cout << "\n";
            printSectionHeader(std::cout, "SOURCE");
            printImageRows(std::cout, options.inputPath, width, height);
            std::cout << "\n";
            printSectionHeader(std::cout, "WATERMARK");
            printKeyValue(std::cout, "Protocol", formatProtocolLabel(options.protocol));
            if (const std::string settings = describeSettings(options, LayoutMode::CenterRing); !settings.empty()) {
                printKeyValue(std::cout, "Settings", settings);
            }
            printKeyValue(std::cout, "Key", options.key.has_value() ? "provided" : "none");
            printKeyValue(std::cout, "Message size",
                          bytesText(options.message.size()) + " (UTF-8" +
                              (mosaic ? std::string()
                                      : ", +" + std::to_string(capacity.overheadBytes) + "-byte overhead") +
                              ")");
            // Mosaic's usable capacity for one image is not known exactly, so neither figure is shown for it.
            if (!mosaic) {
                printKeyValue(std::cout, "Usable capacity",
                              bytesText(static_cast<unsigned long long>(capacity.maxMessageBytes)));
                printKeyValue(std::cout, "Capacity used",
                              formatCapacityUsed(reportedRequiredBits, reportedCapacityBits, options.message.empty(),
                                                 reportedFits));
            }
            printMosaicEmbedLines(std::cout, embedResult);
            std::cout << "\n";
            printSectionHeader(std::cout, "RESULT");
            printKeyValue(std::cout, "Output", displayPath(options.outputPath));
            printKeyValue(std::cout, "Output size", formatFileSize(outputBytes));
            char snrText[32];
            std::snprintf(snrText, sizeof snrText, "%.2f dB", snr);
            printKeyValue(std::cout, "SNR", snrText);
            printKeyValue(std::cout, "Processing time", formatSeconds(totalTimeMs));
            printKeyValue(std::cout, "Verification", "PASS");
            std::cout << "\nWatermark successfully embedded and verified.\n";

            return 0;
        }

        int runDecodeLike(const std::string &labelPrefix, CommandIR &command, std::string_view argv0) {
            auto start = std::chrono::steady_clock::now();
            const bool extracting = labelPrefix == "extract";
            CommonOptions &options = command.options;
            if (resolveCommandKeySource(command) != 0 || validateCommandRequirements(command, argv0) != 0) {
                return kExitUsage;
            }

            if (const auto conflict = findPathConflict(command)) {
                return reportFailure(options.json, error_code::kPathConflict, *conflict);
            }
            std::string existingNote;
            if (const auto existing = findExistingOutput(command, existingNote)) {
                return reportFailure(options.json, error_code::kOutputExists, *existing, existingNote);
            }

            // An incomplete file is still read: a message recovered from it has passed its checksum.
            const ImageInspection header = inspectImage(options.inputPath);
            const bool incomplete = jpegIsIncomplete(options.inputPath);
            Stages stages(options);
            const std::string example = std::string(argv0) + " " + labelPrefix + " --in marked.png";
            if (checkHeader(header, command, example) != 0) {
                return kExitFailure;
            }
            if (headerShowsUnsupportedPixels(header)) {
                return reportFailure(options.json, error_code::kInvalidImage, kUnsupportedPixels);
            }
            Admission admission;
            if (const auto status = admitInput(
                    command, header, describeSituation(command, header, decodeOperation(options), true), admission)) {
                return *status;
            }
            stages.reading(fileSizeOrZero(options.inputPath));
            const AdmittedImage admitted = loadAdmitted(command, header, admission);
            const LoadedImage &loaded = admitted.loaded;
            if (loaded.status != ImageLoadStatus::Ok) {
                return reportLoadFailure(options.json, loaded, options.inputPath, example);
            }
            if (admitted.refused) {
                return *admitted.refused;
            }
            start += admission.waited;
            const cv::Mat &inputImage = loaded.image;
            if (checkImageGuardrails(inputImage.cols, inputImage.rows, command) != 0) {
                return kExitFailure;
            }

            cv::Mat inputBGR;
            try {
                inputBGR = ensureBGR(inputImage);
            } catch (const std::runtime_error &e) {
                return reportFailure(options.json, error_code::kInvalidImage, e.what());
            }
            stages.setImage(inputBGR.cols, inputBGR.rows);
            stages.begin(extracting ? "Extracting watermark" : "Verifying watermark");

            const bool useKeyedShuffle = options.layout == LayoutMode::KeyedShuffle;
            const auto decodeStart = std::chrono::steady_clock::now();
            roadscript::watermark::DecodeOptions decodeOptions;
            decodeOptions.protocol = options.protocol;
            decodeOptions.step = options.step;
            decodeOptions.key = options.key;
            decodeOptions.useKeyedSpatialShuffle = useKeyedShuffle;
            decodeOptions.enableStepSearch = options.enableStepSearch;
            roadscript::watermark::DecodeResult decoded =
                roadscript::watermark::decodeFromBGR(inputBGR, decodeOptions);
            const auto decodeEnd = std::chrono::steady_clock::now();
            stages.end();
            const double decodeTimeMs =
                std::chrono::duration<double, std::milli>(decodeEnd - decodeStart).count();
            const std::string decodeLayout =
                roadscript::watermark::isMosaicProtocol(options.protocol)
                    ? decoded.layoutUsed
                    : layoutToString(options.layout);

            // A search cut short by lack of memory says nothing about whether the image carries a watermark.
            if (!decoded.ok && (allocationFailed() || mentionsAllocationFailure(decoded.reason))) {
                return reportOutOfMemory(
                    options.json,
                    "Recovery did not finish, so this does not show whether the image has a watermark."
                );
            }

            // The Engine reports these two for Mosaic only. A recovered Classic message has a known packet, the message plus a
            // fixed header and checksum, so they are given as `embed` gives them. After a failed recovery they stay 0.
            if (decoded.ok && !roadscript::watermark::isMosaicProtocol(options.protocol)) {
                decoded.effectivePayloadBits = static_cast<int>(decoded.message.size() * 8);
                decoded.overheadBits = roadscript::watermark::planClassicMessage(std::string(), false).requiredBytes * 8;
            }

            const auto writeDiagnostic = [&](const std::string &path, const std::string &payload,
                                             const char *label) -> bool {
                std::string error;
                bool existed = false;
                if (writeDebugArtifactFile(path, payload, label, error, mayReplace(options), existed)) {
                    return true;
                }
                reportFailure(options.json, existed ? error_code::kOutputExists : error_code::kOutputWrite, error);
                return false;
            };
            if (!options.debugJsonPath.empty() &&
                !writeDiagnostic(options.debugJsonPath,
                                 buildMosaicDebugJson(options, decoded, inputImage, decodeLayout), "debug JSON")) {
                return kExitFailure;
            }
            if (!options.debugSvgPath.empty() &&
                !writeDiagnostic(options.debugSvgPath,
                                 buildMosaicDebugSvg(options, decoded, inputImage, decodeLayout), "debug SVG")) {
                return kExitFailure;
            }
            const double totalTimeMs = millisecondsSince(start);

            if (options.json) {
                bool first = true;
                std::cout << "{\n";
                jsonFieldString(std::cout, first, "status", decoded.ok ? "PASS" : "FAIL");
                jsonFieldString(std::cout, first, "input", options.inputPath);
                jsonFieldString(std::cout, first, "protocol", decoded.protocol);
                jsonFieldInt(std::cout, first, "width", inputImage.cols);
                jsonFieldInt(std::cout, first, "height", inputImage.rows);
                jsonFieldDouble(std::cout, first, "step", options.step, 2);
                jsonFieldString(std::cout, first, "layout", decodeLayout);
                jsonFieldString(std::cout, first, "key_mode", options.key.has_value() ? "provided" : "none");
                jsonFieldBool(std::cout, first, "step_search", options.enableStepSearch);
                jsonFieldDouble(std::cout, first, "step_used", decoded.stepUsed, 2);
                jsonFieldBool(std::cout, first, "header_detected", decoded.headerDetected);
                jsonFieldBool(std::cout, first, "payload_parsed", decoded.payloadParsed);
                jsonFieldBool(std::cout, first, "crc_passed", decoded.crcPassed);
                jsonFieldString(std::cout, first, "failure_reason", decoded.failureReason);
                jsonFieldString(std::cout, first, "orientation_used", decoded.orientationUsed);
                jsonFieldString(std::cout, first, "layout_used", decoded.layoutUsed);
                jsonFieldInt(std::cout, first, "decode_attempts", decoded.decodeAttempts);
                emitMosaicDecodeJsonFields(std::cout, first, decoded);
                jsonFieldDouble(std::cout, first, extracting ? "extract_time_ms" : "verify_time_ms", decodeTimeMs, 2);
                jsonFieldDouble(std::cout, first, "total_time_ms", totalTimeMs, 2);
                if (incomplete) {
                    jsonFieldBool(std::cout, first, "input_incomplete", true);
                }

                if (decoded.ok) {
                    jsonFieldString(std::cout, first, "decoded_message", decoded.message);
                    // JSON strings are Unicode; bytes that are not valid UTF-8 are preserved here.
                    if (!isValidUtf8(decoded.message)) {
                        jsonFieldString(std::cout, first, "decoded_message_base64", base64Encode(decoded.message));
                    }
                } else {
                    jsonFieldString(std::cout, first, "error_code", error_code::kRecoveryFailed);
                    jsonFieldString(std::cout, first, "error", decoded.reason);
                }

                std::cout << "\n}\n";
                return decoded.ok ? 0 : kExitFailure;
            }

            if (incomplete) {
                printWarningLine(std::cerr, kIncompleteWarning);
            }
            printTitle(std::cout, extracting ? "Extraction Result" : "Verification Result");
            std::cout << "\n";
            printSectionHeader(std::cout, "SOURCE");
            printImageRows(std::cout, options.inputPath, inputImage.cols, inputImage.rows);
            std::cout << "\n";
            printSectionHeader(std::cout, "RESULT");
            printKeyValue(std::cout, "Protocol", formatProtocolLabel(options.protocol));
            if (const std::string settings = describeSettings(options, LayoutMode::Auto); !settings.empty()) {
                printKeyValue(std::cout, "Settings", settings);
            }
            printKeyValue(std::cout, "Key", options.key.has_value() ? "provided" : "none");
            if (decoded.ok && options.enableStepSearch && decoded.stepUsed != options.step) {
                printKeyValue(std::cout, "Step used", formatNumber(decoded.stepUsed));
            }
            if (decoded.ok && !decoded.orientationUsed.empty() && decoded.orientationUsed != "original") {
                printKeyValue(std::cout, "Orientation used", decoded.orientationUsed);
            }
            if (!options.debugJsonPath.empty()) {
                printKeyValue(std::cout, "Debug JSON", displayPath(options.debugJsonPath));
            }
            if (!options.debugSvgPath.empty()) {
                printKeyValue(std::cout, "Debug SVG", displayPath(options.debugSvgPath));
            }
            printKeyValue(std::cout, "Processing time", formatSeconds(totalTimeMs));
            if (decoded.ok) {
                printKeyValue(std::cout, "Message size", bytesText(decoded.message.size()));
            }
            if (extracting) {
                printKeyValue(std::cout, "Extraction", decoded.ok ? "succeeded" : "failed");
            } else {
                printKeyValue(std::cout, "Verification", formatPassFail(decoded.ok));
            }
            // The Mosaic counters describe a recovery; after a failed one they are only in --json and --debug-json.
            if (decoded.ok) {
                printMosaicDecodeLines(std::cout, decoded);
                // Verification answers whether a watermark is there; `extract` is the command that shows what it says.
                if (extracting) {
                    std::cout << "\n";
                    printSectionHeader(std::cout, "RECOVERED MESSAGE");
                    printMessageBlock(std::cout, decoded.message);
                } else {
                    std::cout << "\nA recoverable watermark is present.\n";
                }
                return 0;
            }

            const bool nothingFound = foundNothing(decoded.failureReason);
            std::cout << "\n" << (nothingFound ? "No recoverable watermark found." : "Recovery could not be performed.")
                      << "\n";
            if (!nothingFound) {
                printKeyValue(std::cout, "Detail", decoded.reason);
            } else if (!options.key.has_value()) {
                printNoteLine(std::cerr, "If the watermark was made with a key, supply it with --key-file, "
                                         "--key-env or --key.");
            } else {
                printNoteLine(std::cerr, "If the watermark was made with a key, check that this is the same one. "
                                         "The image may also have been altered, or carry no watermark.");
            }
            return kExitFailure;
        }
    } // namespace

    namespace {
        int dispatchCommand(CommandIR &command, std::string_view argv0) {
            switch (command.kind) {
            case CommandKind::Version:
                return runVersion(command.options.json);
            case CommandKind::Doctor:
                return runDoctor(command.options.json);
            case CommandKind::ConfigShow:
                return runConfigShow(command.options.json);
            case CommandKind::Info:
                return cmdInfo(command, argv0);
            case CommandKind::Embed:
                return cmdEmbed(command, argv0);
            case CommandKind::Extract:
                return runDecodeLike("extract", command, argv0);
            case CommandKind::Verify:
                return runDecodeLike("verify", command, argv0);
            }
            return 1;
        }
    } // namespace

    // Shared by direct commands and workflows, so failure handling and interrupt cleanup apply to both.
    int executeCommandIR(CommandIR &command, std::string_view argv0) {
        const bool jsonMode = command.options.json;
        resetAllocationFailure();
        const InterruptGuard interruptGuard(jsonMode, command.options.inWorkflow);
        try {
            return dispatchCommand(command, argv0);
        } catch (const std::exception &e) {
            return reportException(jsonMode, e);
        }
    }

    int runCli(int argc, char **argv) {
        // Help, usage lines and suggestions name the program `rse`, not the path it happened to be started from.
        const std::string argv0 = "rse";
        std::vector<char *> arguments = normalizeArguments(argc, argv);
        argv = arguments.data();
        if (const auto colorMode = prescanColorMode(argc, argv)) {
            setCliColorMode(*colorMode);
        } else {
            setCliColorMode(ColorMode::Auto);
        }

        installFailureHooks();
        const bool jsonMode = hasFlag(argc, argv, 1, "--json");

        try {
            if (argc >= 2 && argv[1] != nullptr && std::string_view(argv[1]) == "run") {
                ParseRunCommandResult parsedRun = parseRunCommandArgs(argc, argv, argv0);
                if (!parsedRun.parseSucceeded) {
                    return parsedRun.exitCode;
                }
                setCliColorMode(parsedRun.options.colorMode);
                return runDslWorkflow(parsedRun.options, argv0);
            }

            ParseCommandIRResult parsed = parseCommandLineToIR(argc, argv, argv0);
            if (!parsed.parseSucceeded) {
                return parsed.exitCode;
            }
            setCliColorMode(parsed.command.options.colorMode);
            return executeCommandIR(parsed.command, argv0);
        } catch (const std::exception &e) {
            // Last resort: reporting itself needs a little memory and may not be possible.
            try {
                return reportException(jsonMode, e);
            } catch (...) {
                std::fputs("Error: not enough memory to report the failure.\n", stderr);
                return 1;
            }
        }
    }
} // namespace roadscript::cli
