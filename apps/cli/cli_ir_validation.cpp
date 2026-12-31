#include "cli_ir_validation.hpp"

#include "cli_failure.hpp"
#include "cli_parse.hpp"
#include "cli_print.hpp"
#include "cli_report.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string>

namespace roadscript::cli {
    namespace {
        void trimTrailingNewlines(std::string &value) {
            while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) {
                value.pop_back();
            }
        }

        // Returns 1: these functions report success or failure; the caller chooses the exit status.
        int printCommandError(const CommandIR &command, std::string_view code, const std::string &reason,
                              const std::string &note = {}, std::string_view tryCommand = {}) {
            if (command.options.json) {
                printJsonError(std::cout, reason, code);
            } else {
                printHumanError(std::cerr, reason);
                if (!note.empty()) {
                    printNoteLine(std::cerr, note);
                }
                if (!tryCommand.empty()) {
                    printTryLine(std::cerr, tryCommand);
                }
            }
            return 1;
        }

        int missingOption(const CommandIR &command, std::string_view argv0, const std::string &option,
                          const std::string &example) {
            return printCommandError(command, error_code::kInvalidArguments, "missing required option " + option + ".",
                                     {}, std::string(argv0) + " " + example);
        }

        // A limit the user set, in words and exact figures. JSON keeps its one-line form.
        int limitExceeded(const CommandIR &command, const std::string &jsonReason, const std::string &headline,
                          const std::string &actualLabel, const std::string &actual, const std::string &limit,
                          const std::string &flag) {
            if (command.options.json) {
                printJsonError(std::cout, jsonReason, error_code::kLimitExceeded);
            } else {
                printHumanError(std::cerr, headline);
                printKeyValue(std::cerr, actualLabel, actual);
                printKeyValue(std::cerr, "Configured limit", limit);
                printKeyValue(std::cerr, "Set by", flag);
            }
            return 1;
        }

        std::string pixelText(long long pixels) {
            return formatMegapixels(pixels) + " (" + formatCount(static_cast<unsigned long long>(pixels)) + " pixels)";
        }

        std::string countText(unsigned long long count, const std::string &unit) {
            return formatCount(count) + " " + unit;
        }

        // An environment variable's name is shown only when it looks like one: a secret typed in its place is not.
        std::string variableLabel(const std::string &name) {
            const bool looksLikeName = !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
                return std::isupper(c) || std::isdigit(c) || c == '_';
            });
            return looksLikeName ? "environment variable " + name : "the environment variable named by --key-env";
        }
    } // namespace

    int resolveCommandKeySource(CommandIR &command) {
        CommonOptions &options = command.options;
        int sourceCount = 0;
        if (options.key.has_value()) {
            sourceCount++;
        }
        const bool fileNamed = options.keyFileGiven || !options.keyFilePath.empty();
        const bool variableNamed = options.keyEnvGiven || !options.keyEnvName.empty();
        if (fileNamed) {
            sourceCount++;
        }
        if (variableNamed) {
            sourceCount++;
        }

        if (sourceCount > 1) {
            return printCommandError(command, error_code::kInvalidArguments,
                                     "key source conflict: choose only one of --key, --key-file, or --key-env.");
        }

        // An empty key is never a way to say "no key": it usually means a variable that was not set.
        if (options.key.has_value() && options.key->empty()) {
            return printCommandError(command, error_code::kInvalidKey, "the key is empty.",
                                     "If it comes from a variable, check that the variable is set. "
                                     "For a watermark without a key, leave the key out.");
        }

        if (fileNamed && options.keyFilePath.empty()) {
            return printCommandError(command, error_code::kInvalidKey,
                                     std::string(options.inWorkflow ? "key_file" : "--key-file") +
                                         " requires a non-empty path.",
                                     "For a watermark without a key, leave it out.");
        }
        if (variableNamed && options.keyEnvName.empty()) {
            return printCommandError(command, error_code::kInvalidKey,
                                     std::string(options.inWorkflow ? "key_env" : "--key-env") +
                                         " requires a non-empty variable name.",
                                     "For a watermark without a key, leave it out.");
        }

        if (!options.keyFilePath.empty()) {
            std::ifstream input(options.keyFilePath, std::ios::binary);
            if (!input) {
                return printCommandError(command, error_code::kInvalidKey,
                                         "failed to read key file: " + options.keyFilePath);
            }

            std::string keyValue(
                (std::istreambuf_iterator<char>(input)),
                std::istreambuf_iterator<char>()
            );
            trimTrailingNewlines(keyValue);

            if (keyValue.empty()) {
                return printCommandError(command, error_code::kInvalidKey, "key file is empty: " + options.keyFilePath);
            }

            options.key = std::move(keyValue);
        }

        if (!options.keyEnvName.empty()) {
            const char *envValue = std::getenv(options.keyEnvName.c_str());
            if (envValue == nullptr) {
                return printCommandError(command, error_code::kInvalidKey,
                                         variableLabel(options.keyEnvName) + " is not set.");
            }

            std::string keyValue(envValue);
            if (keyValue.empty()) {
                return printCommandError(command, error_code::kInvalidKey,
                                         variableLabel(options.keyEnvName) + " is empty.");
            }

            options.key = std::move(keyValue);
        }

        return 0;
    }

    static int requireOptions(const CommandIR &command, std::string_view argv0) {
        const CommonOptions &options = command.options;
        switch (command.kind) {
            case CommandKind::Version:
            case CommandKind::Doctor:
            case CommandKind::ConfigShow:
                return 0;
            case CommandKind::Info:
                return options.inputPath.empty()
                    ? missingOption(command, argv0, "--in <image>", "info --in photo.jpg")
                    : 0;
            case CommandKind::Embed: {
                const std::string example = "embed --in photo.jpg --out marked.png --message \"hello\"";
                if (options.inputPath.empty()) {
                    return missingOption(command, argv0, "--in <image>", example);
                }
                if (options.outputPath.empty()) {
                    return missingOption(command, argv0, "--out <image>", example);
                }
                if (!options.hasMessage) {
                    return missingOption(command, argv0, "--message <text>", example);
                }
                return 0;
            }
            case CommandKind::Extract:
                return options.inputPath.empty()
                    ? missingOption(command, argv0, "--in <image>", "extract --in marked.png")
                    : 0;
            case CommandKind::Verify:
                return options.inputPath.empty()
                    ? missingOption(command, argv0, "--in <image>", "verify --in marked.png")
                    : 0;
        }
        return 0;
    }

    std::optional<std::string> layoutWithoutKey(const CommandIR &command) {
        const CommonOptions &options = command.options;
        // `info` only counts what the layout would hold, and Mosaic takes no key at all.
        const bool usesLayout = command.kind == CommandKind::Embed || command.kind == CommandKind::Extract ||
                                command.kind == CommandKind::Verify;
        const bool keyNamed = options.key.has_value() || options.keyFileGiven || !options.keyFilePath.empty() ||
                              options.keyEnvGiven || !options.keyEnvName.empty();
        if (!usesLayout || keyNamed || !usesKeyedShuffle(options.layout) ||
            roadscript::watermark::isMosaicProtocol(options.protocol)) {
            return std::nullopt;
        }
        return std::string(options.inWorkflow ? "layout keyed_shuffle" : "--layout keyed-shuffle") + " needs a key.";
    }

    int validateCommandRequirements(const CommandIR &command, std::string_view argv0) {
        if (const int status = requireOptions(command, argv0); status != 0) {
            return status;
        }
        if (const std::optional<std::string> reason = layoutWithoutKey(command)) {
            return printCommandError(command, error_code::kInvalidArguments, *reason,
                                     command.options.inWorkflow
                                         ? "Add key_file or key_env, or leave layout out."
                                         : "Supply one with --key-file, --key-env or --key, or leave --layout out.");
        }
        return 0;
    }

    int checkImageGuardrails(long long width, long long height, const CommandIR &command) {
        const CommonOptions &options = command.options;
        const auto reason = [](const std::string &what, const std::string &flag, long long actual, long long limit) {
            return what + " exceeds " + flag + " (" + std::to_string(actual) + ", limit " + std::to_string(limit) +
                   ").";
        };
        const auto side = [&](const std::string &name, const std::string &flag, long long actual, long long limit) {
            return limitExceeded(command, reason("image " + name, flag, actual, limit),
                                 "image exceeds the configured " + name + " limit.",
                                 name == "width" ? "Image width" : "Image height",
                                 countText(static_cast<unsigned long long>(actual), "pixels"),
                                 countText(static_cast<unsigned long long>(limit), "pixels"), flag);
        };

        if (options.maxWidth.has_value() && width > *options.maxWidth) {
            return side("width", "--max-width", width, *options.maxWidth);
        }

        if (options.maxHeight.has_value() && height > *options.maxHeight) {
            return side("height", "--max-height", height, *options.maxHeight);
        }

        if (options.maxPixels.has_value()) {
            if (width > std::numeric_limits<long long>::max() / height) {
                return printCommandError(command, error_code::kLimitExceeded,
                                         "image pixel count overflows guardrail calculation.");
            }
            if (width * height > *options.maxPixels) {
                return limitExceeded(command,
                                     reason("image pixel count", "--max-pixels", width * height, *options.maxPixels),
                                     "image exceeds the configured pixel limit.", "Image resolution",
                                     pixelText(width * height), pixelText(*options.maxPixels), "--max-pixels");
            }
        }

        return 0;
    }

    int checkMessageGuardrail(std::string_view message, const CommandIR &command) {
        const CommonOptions &options = command.options;
        if (options.maxMessageBytes.has_value() &&
            static_cast<unsigned long long>(message.size()) >
                static_cast<unsigned long long>(*options.maxMessageBytes)) {
            return limitExceeded(command,
                                 "message size exceeds --max-message-bytes (" + std::to_string(message.size()) +
                                     " bytes, limit " + std::to_string(*options.maxMessageBytes) + ").",
                                 "message exceeds the configured size limit.", "Message size",
                                 countText(message.size(), "bytes"),
                                 countText(static_cast<unsigned long long>(*options.maxMessageBytes), "bytes"),
                                 "--max-message-bytes");
        }
        return 0;
    }
} // namespace roadscript::cli
