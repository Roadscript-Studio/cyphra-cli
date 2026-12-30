#include "cli_parse.hpp"

#include "cli_command_spec.hpp"
#include "cli_failure.hpp"
#include "cli_print.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace roadscript::cli {
    namespace {
        struct Flag {
            std::string_view name;
            bool takesValue;
            bool anyValue; // the value may itself look like a flag
        };

        constexpr std::array<Flag, 27> kFlags{{
            {"--in", true, false},
            {"--out", true, false},
            {"--message", true, true},
            {"--msg-block", true, true}, // earlier spelling of --message
            {"--key", true, true},
            {"--key-file", true, false},
            {"--key-env", true, false},
            {"--protocol", true, false},
            {"--layout", true, false},
            {"--step", true, false},
            {"--step-search", false, false},
            {"--debug-json", true, false},
            {"--debug-svg", true, false},
            {"--max-pixels", true, false},
            {"--max-width", true, false},
            {"--max-height", true, false},
            {"--max-message-bytes", true, false},
            {"--overwrite", false, false},
            {"--allow-large-image", false, false},
            {"--no-resource-notices", false, false},
            {"--non-interactive", false, false},
            {"--dry-run", false, false},
            {"--json", false, false},
            {"--color", true, false},
            {"--help", false, false},
            {"-h", false, false},
            {"-v", false, false},
        }};

        const Flag *findFlag(std::string_view name) {
            for (const Flag &flag : kFlags) {
                if (flag.name == name) {
                    return &flag;
                }
            }
            return nullptr;
        }

        std::string_view flagName(CommandField field) {
            switch (field) {
                case CommandField::In: return "--in";
                case CommandField::Out: return "--out";
                case CommandField::MsgBlock: return "--message";
                case CommandField::Key: return "--key";
                case CommandField::KeyFile: return "--key-file";
                case CommandField::KeyEnv: return "--key-env";
                case CommandField::Protocol: return "--protocol";
                case CommandField::Step: return "--step";
                case CommandField::Layout: return "--layout";
                case CommandField::StepSearch: return "--step-search";
                case CommandField::DebugJson: return "--debug-json";
                case CommandField::DebugSvg: return "--debug-svg";
                case CommandField::Json: return "--json";
                case CommandField::MaxPixels: return "--max-pixels";
                case CommandField::MaxWidth: return "--max-width";
                case CommandField::MaxHeight: return "--max-height";
                case CommandField::MaxMessageBytes: return "--max-message-bytes";
                case CommandField::Overwrite: return "--overwrite";
            }
            return "";
        }

        // Whether args[i] is a flag that uses args[i + 1] as its value.
        bool takesNext(const std::vector<std::string> &args, std::size_t i) {
            const Flag *flag = findFlag(args[i]);
            return flag != nullptr && flag->takesValue && i + 1 < args.size() &&
                   (flag->anyValue || findFlag(args[i + 1]) == nullptr);
        }

        bool containsFlag(const std::vector<std::string> &args, std::size_t start, std::string_view name) {
            for (std::size_t i = start; i < args.size(); ++i) {
                if (args[i] == name) {
                    return true;
                }
                if (takesNext(args, i)) {
                    ++i;
                }
            }
            return false;
        }

        bool wantsHelp(const std::vector<std::string> &args, std::size_t start) {
            return containsFlag(args, start, "--help") || containsFlag(args, start, "-h");
        }

        // Edits (insert, delete, replace, swap of neighbours) between two words.
        std::size_t editDistance(std::string_view a, std::string_view b) {
            std::vector<std::vector<std::size_t>> d(a.size() + 1, std::vector<std::size_t>(b.size() + 1, 0));
            for (std::size_t i = 0; i <= a.size(); ++i) d[i][0] = i;
            for (std::size_t j = 0; j <= b.size(); ++j) d[0][j] = j;
            for (std::size_t i = 1; i <= a.size(); ++i) {
                for (std::size_t j = 1; j <= b.size(); ++j) {
                    d[i][j] = std::min({d[i - 1][j] + 1, d[i][j - 1] + 1,
                                        d[i - 1][j - 1] + (a[i - 1] == b[j - 1] ? 0u : 1u)});
                    if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) {
                        d[i][j] = std::min(d[i][j], d[i - 2][j - 2] + 1);
                    }
                }
            }
            return d[a.size()][b.size()];
        }

        // The one candidate close enough to be a likely typo; nothing when none or several are.
        std::optional<std::string_view> closest(std::string_view word, const std::vector<std::string_view> &candidates) {
            if (word.size() > 40) {
                return std::nullopt;
            }
            const std::size_t dashes = word.size() - std::min(word.find_first_not_of('-'), word.size());
            const std::size_t allowed = word.size() - dashes >= 5 ? 2 : 1;
            std::size_t best = allowed + 1;
            std::optional<std::string_view> found;
            for (const std::string_view candidate : candidates) {
                const std::size_t distance = editDistance(word, candidate);
                if (distance < best) {
                    best = distance;
                    found = candidate;
                } else if (distance == best) {
                    found.reset();
                }
            }
            return best <= allowed ? found : std::nullopt;
        }

        int usageError(bool jsonMode, const std::string &message, const std::string &hint, const std::string &tryLine) {
            if (jsonMode) {
                printJsonError(std::cout, hint.empty() ? message : message + " " + hint,
                               error_code::kInvalidArguments);
            } else {
                printHumanError(std::cerr, message);
                if (!hint.empty()) {
                    printNoteLine(std::cerr, hint);
                }
                printTryLine(std::cerr, tryLine);
            }
            return kExitUsage;
        }

        std::optional<ColorMode> parseColorModeValue(const std::string &value) {
            if (value == "auto") {
                return ColorMode::Auto;
            }
            if (value == "always") {
                return ColorMode::Always;
            }
            if (value == "never") {
                return ColorMode::Never;
            }
            return std::nullopt;
        }

        std::optional<LayoutMode> parseLayout(const std::string &value) {
            if (value == "center-ring") {
                return LayoutMode::CenterRing;
            }
            if (value == "keyed-shuffle") {
                return LayoutMode::KeyedShuffle;
            }
            if (value == "auto") {
                return LayoutMode::Auto;
            }
            return std::nullopt;
        }

        // CLI surfaces architecture families with canonical names while
        // temporarily accepting legacy aliases for compatibility.
        std::optional<roadscript::watermark::Protocol> parseProtocol(const std::string &value) {
            if (value == "classic" || value == "v1") {
                return roadscript::watermark::Protocol::Classic;
            }
            if (value == "mosaic" || value == "mosaic-v2") {
                return roadscript::watermark::Protocol::Mosaic;
            }
            return std::nullopt;
        }

        bool parseFloat(const std::string &value, float &out) {
            char *end = nullptr;
            const float parsed = std::strtof(value.c_str(), &end);
            if (end == value.c_str() || (end != nullptr && *end != '\0')) {
                return false;
            }
            if (!std::isfinite(parsed)) {
                return false;
            }
            out = parsed;
            return true;
        }

        bool parsePositiveInteger(const std::string &value, long long &out) {
            char *end = nullptr;
            errno = 0;
            const long long parsed = std::strtoll(value.c_str(), &end, 10);
            if (end == value.c_str() || (end != nullptr && *end != '\0') || errno == ERANGE || parsed <= 0) {
                return false;
            }
            out = parsed;
            return true;
        }

        // ---- help ----------------------------------------------------------------------------------------------

        struct Help {
            std::ostream &out;
            std::string program;
            int width = 25; // fits "--max-message-bytes <n>"

            void heading(std::string_view title) const {
                out << "\n";
                printSectionHeader(out, title);
            }
            void row(std::string_view name, std::string_view text) const { printHelpRow(out, name, text, width); }
            void text(std::string_view line_) const { printTextLine(out, line_); }
            void note(std::string_view text_) const { printNoteLine(out, text_); }
            void line(std::string_view rest) const { printExampleLine(out, program + " " + std::string(rest)); }

            void start(std::string_view title, std::string_view usage,
                       std::initializer_list<std::string_view> description) const {
                printTitle(out, title);
                heading("USAGE");
                line(usage);
                heading("DESCRIPTION");
                for (const std::string_view sentence : description) {
                    text(sentence);
                }
            }
            void outputRows() const {
                row("--json", "Machine-readable output");
                row("--color <mode>", "auto, always, never");
            }
            void resourceRows() const {
                heading("RESOURCE OPTIONS");
                row("--allow-large-image", "Go past the preferred resolution and memory budget");
                row("--no-resource-notices", "Leave out notes about memory and time");
                row("--non-interactive", "Never ask a question");
            }
            void keyRows() const {
                heading("KEY OPTIONS");
                text("Optional. Use at most one.");
                row("--key-file <path>", "Read the key from a file (preferred)");
                row("--key-env <NAME>", "Read the key from an environment variable (preferred)");
                row("--key <text>", "Provide a key directly (not recommended)");
                note("A key typed with --key can be seen in the process list and may be saved in shell history.");
                text("A key file or variable avoids both, but neither hides the key from software that can read");
                text("your files or processes.");
            }
            void limitRows(bool message) const {
                heading("RESOURCE LIMITS");
                row("--max-pixels <n>", "Refuse images with more than n pixels");
                row("--max-width <n>", "Refuse images wider than n pixels");
                row("--max-height <n>", "Refuse images taller than n pixels");
                if (message) {
                    row("--max-message-bytes <n>", "Refuse messages longer than n bytes (UTF-8)");
                }
            }
        };

        void printRunUsage(std::ostream &out, std::string_view argv0) {
            const Help help{out, std::string(argv0)};
            help.start("Run Workflow", "run <script.rsx> [options]", {"Execute a workflow file."});
            help.heading("REQUIRED OPTIONS");
            help.row("<script.rsx>", "Workflow script to execute");
            help.heading("OPTIONS");
            help.row("--dry-run", "Show the planned steps without writing files");
            help.row("--overwrite", "Let steps replace files that already exist");
            help.row("--color <mode>", "auto, always, never");
            help.row("--allow-large-image", "Let steps go past the preferred resolution and memory budget");
            help.row("--no-resource-notices", "Leave out notes about memory and time");
            help.row("--non-interactive", "Accepted for scripts: a workflow never asks");
            help.heading("EXAMPLES");
            help.line("run examples/classic_roundtrip.rsx --dry-run");
            help.line("run examples/classic_roundtrip.rsx --overwrite");
            out << "\n";
            help.note("A step may also say `overwrite: true`. Inputs, key files and the script are never replaced.");
            help.note("Workflows have no JSON output and never ask: a step over a preference fails.");
            help.note("A dry run reads no pictures, so it does not say whether a step will fit this computer.");
        }

        void printConfigUsage(std::ostream &out, std::string_view argv0) {
            const Help help{out, std::string(argv0)};
            help.start("Manage Configuration", "config show [options]", {"Show configuration defaults."});
            help.heading("COMMANDS");
            help.row("config show", "Display the current defaults");
            help.heading("OPTIONS");
            help.outputRows();
            help.heading("EXAMPLES");
            help.line("config show");
            out << "\n";
            help.note("Persistent writable configuration commands may be added in a future release.");
        }

        void printSimpleUsage(std::ostream &out, std::string_view argv0, std::string_view title,
                              std::string_view command, std::string_view description) {
            const Help help{out, std::string(argv0)};
            help.start(title, std::string(command) + " [options]", {description});
            help.heading("OPTIONS");
            help.outputRows();
            help.heading("EXAMPLES");
            help.line(command);
        }
    } // namespace

    std::string protocolToString(roadscript::watermark::Protocol protocol) {
        return roadscript::watermark::protocolName(protocol);
    }

    std::string layoutToString(LayoutMode layout) {
        switch (layout) {
            case LayoutMode::CenterRing:
                return "center-ring";
            case LayoutMode::KeyedShuffle:
                return "keyed-shuffle";
            case LayoutMode::Auto:
                return "auto";
        }
        return "unknown";
    }

    bool usesKeyedShuffle(LayoutMode layout) {
        return layout == LayoutMode::KeyedShuffle;
    }

    bool hasFlag(int argc, char **argv, int startIndex, std::string_view flag) {
        const std::vector<std::string> args(argv, argv + argc);
        return containsFlag(args, static_cast<std::size_t>(startIndex), flag);
    }

    std::vector<char *> normalizeArguments(int argc, char **argv) {
        std::vector<char *> ordered(argv, argv + argc);
        int command = 1;
        while (command < argc) {
            const std::string_view arg = argv[command];
            if (arg == "--json") {
                command += 1;
            } else if (arg == "--color" && command + 1 < argc) {
                command += 2;
            } else {
                break;
            }
        }
        if (command > 1 && command < argc) {
            // the command first, then what preceded it, then the rest
            std::rotate(ordered.begin() + 1, ordered.begin() + command, ordered.begin() + command + 1);
        }
        return ordered;
    }

    void printCommandUsage(std::ostream &out, CommandKind kind, std::string_view argv0) {
        const Help help{out, std::string(argv0)};
        switch (kind) {
            case CommandKind::Info:
                help.start("Image Information", "info --in <image> [options]",
                           {"Show image information and watermark capacity."});
                help.heading("REQUIRED OPTIONS");
                help.row("--in <image>", "Image to inspect");
                help.heading("OPTIONS");
                help.row("--message <text>", "Check whether this message fits");
                help.outputRows();
                help.keyRows();
                help.heading("ADVANCED OPTIONS");
                help.row("--layout <name>", "center-ring (default), keyed-shuffle (for a keyed watermark)");
                help.limitRows(true);
                help.resourceRows();
                help.heading("EXPERIMENTAL");
                help.row("--protocol mosaic", "Report Mosaic support for large images");
                help.text("With --message, Mosaic tries the embedding in memory, which takes time and memory");
                help.text("on large images. Nothing is written.");
                help.heading("EXAMPLES");
                help.line("info --in photo.jpg");
                help.line("info --in photo.jpg --message \"hello\"");
                break;
            case CommandKind::Embed:
                help.start("Embed Watermark", "embed --in <image> --out <image> --message <text> [options]",
                           {"Embed an invisible watermark into a copy of an image. The source image is never changed.",
                            "The watermark is recovered from the encoded file before the file is saved."});
                help.heading("REQUIRED OPTIONS");
                help.row("--in <image>", "Source image");
                help.row("--out <image>", "Destination: .png (recommended), .bmp, .jpg, .webp");
                help.row("--message <text>", "Message to embed (UTF-8)");
                help.heading("OPTIONS");
                help.row("--overwrite", "Replace --out if it already exists");
                help.outputRows();
                help.keyRows();
                help.heading("ADVANCED OPTIONS");
                help.row("--layout <name>", "center-ring (default), keyed-shuffle (needs a key)");
                help.row("--step <number>", "Embedding strength (default 30)");
                help.limitRows(true);
                help.resourceRows();
                help.heading("EXPERIMENTAL");
                help.row("--protocol mosaic", "Needs an image at least 1136 px on each side");
                help.heading("EXAMPLES");
                help.line("embed --in photo.jpg --out marked.png --message \"hello\"");
                help.line("embed --in photo.jpg --out marked.png --message \"hello\" --key-file key.txt --overwrite");
                break;
            case CommandKind::Extract:
            case CommandKind::Verify: {
                const bool extract = kind == CommandKind::Extract;
                const std::string name = extract ? "extract" : "verify";
                if (extract) {
                    help.start("Extract Watermark", name + " --in <image> [options]",
                               {"Recover a watermarked message from an image."});
                } else {
                    help.start("Verify Watermark", name + " --in <image> [options]",
                               {"Check whether a watermark can be successfully recovered.",
                                "It does not establish who made the image or whether it was altered."});
                }
                help.heading("REQUIRED OPTIONS");
                help.row("--in <image>", "Watermarked image");
                help.heading("OPTIONS");
                help.outputRows();
                help.keyRows();
                help.heading("ADVANCED OPTIONS");
                help.row("--layout <name>", "auto (default), center-ring, keyed-shuffle (needs a key)");
                help.row("--step <number>", "Embedding strength used (default 30)");
                help.row("--step-search", "Also try neighbouring step values");
                help.limitRows(false);
                help.resourceRows();
                help.heading("EXPERIMENTAL");
                help.row("--protocol mosaic", "Read a Mosaic watermark");
                help.row("--debug-json <path>", "Write a Mosaic diagnostic file");
                help.row("--debug-svg <path>", "Write a Mosaic diagnostic picture");
                help.row("--overwrite", "Replace existing diagnostic files");
                help.heading("EXAMPLES");
                help.line(name + " --in marked.png");
                help.line(name + " --in marked.png --key-file key.txt");
                break;
            }
            case CommandKind::Version:
                printSimpleUsage(out, argv0, "Version", "version", "Show CLI and Engine versions.");
                return;
            case CommandKind::Doctor:
                printSimpleUsage(out, argv0, "Doctor", "doctor", "Check installation and runtime capabilities.");
                return;
            case CommandKind::ConfigShow:
                printSimpleUsage(out, argv0, "Show Configuration", "config show", "Show configuration defaults.");
                return;
        }
    }

    void printGeneralUsage(std::ostream &out, std::string_view argv0) {
        const Help help{out, std::string(argv0), 20};
        printTitle(out, "Cyphra CLI");
        out << "Invisible watermarking \xc2\xb7 Powered by Roadscript\n";
        help.heading("USAGE");
        help.line("<command> [options]");
        help.heading("COMMANDS");
        help.row("embed", "Embed an invisible watermark into an image");
        help.row("extract", "Recover a watermarked message from an image");
        help.row("verify", "Check whether a watermark can be successfully recovered");
        help.row("info", "Show image information and watermark capacity");
        help.row("run", "Execute a workflow file");
        help.row("version", "Show CLI and Engine versions");
        help.row("doctor", "Check installation and runtime capabilities");
        help.row("config show", "Show configuration defaults");
        help.row("help [command]", "Show command-specific help");
        help.heading("OPTIONS");
        help.row("--help", "Show help");
        help.row("--color <mode>", "auto, always, never");
        help.heading("EXAMPLES");
        help.line("embed --in photo.jpg --out marked.png --message \"hello\"");
        help.line("extract --in marked.png");
        help.line("info --in photo.jpg");
        help.heading("EXIT STATUS");
        help.row("0", "Success");
        help.row("1", "Operation failed");
        help.row("2", "Invalid command or arguments");
        out << "\n";
        help.note("Run `" + std::string(argv0) + " help <command>` for the options of one command.");
    }

    namespace {
        const std::vector<std::string_view> kCommandNames{
            "embed", "extract", "verify", "info", "run", "version", "doctor", "config", "help"};

        std::optional<CommandKind> commandKind(std::string_view name) {
            if (name == "info") return CommandKind::Info;
            if (name == "embed") return CommandKind::Embed;
            if (name == "extract") return CommandKind::Extract;
            if (name == "verify") return CommandKind::Verify;
            if (name == "version" || name == "--version" || name == "-v") return CommandKind::Version;
            if (name == "doctor" || name == "doc") return CommandKind::Doctor;
            return std::nullopt;
        }

        const std::array<std::string_view, 3> kResourceFlags{
            "--allow-large-image", "--no-resource-notices", "--non-interactive"};

        std::vector<std::string_view> supportedFlags(CommandKind kind) {
            std::vector<std::string_view> names{"--color"};
            if (kind == CommandKind::Version || kind == CommandKind::Doctor || kind == CommandKind::ConfigShow) {
                names.push_back("--json");
                return names;
            }
            for (const CommandField field : commandSpec(kind).allowedFields) {
                names.push_back(flagName(field));
                if (field == CommandField::MsgBlock) {
                    names.push_back("--msg-block");
                }
            }
            for (const std::string_view name : kResourceFlags) {
                names.push_back(name);
            }
            return names;
        }

        // Fills `options` from args[start..]. Returns 0, or the exit status after reporting what is wrong.
        int parseOptions(const std::vector<std::string> &args, std::size_t start, CommandKind kind,
                         CommonOptions &options, std::string_view argv0) {
            const std::string command(commandCanonicalName(kind));
            const std::vector<std::string_view> supported = supportedFlags(kind);
            const std::string tryHelp = std::string(argv0) + " help " + command;
            options.json = containsFlag(args, start, "--json");
            const auto fail = [&](const std::string &message, const std::string &hint = {}) {
                return usageError(options.json, message, hint, tryHelp);
            };
            // Nothing that might be part of a key is ever repeated back.
            const bool keyGiven = std::any_of(args.begin(), args.end(), [](const std::string &a) {
                return a == "--key" || a.rfind("--key=", 0) == 0;
            });
            std::vector<std::string_view> seen;

            for (std::size_t i = start; i < args.size(); ++i) {
                const std::string &arg = args[i];
                const Flag *flag = findFlag(arg);
                const bool usable =
                    flag != nullptr && std::find(supported.begin(), supported.end(), flag->name) != supported.end();

                if (flag == nullptr) {
                    const bool isFlag = arg.size() > 1 && arg.front() == '-';
                    if (keyGiven && arg.rfind("--", 0) != 0) {
                        return fail("unexpected argument after the key.", "Quote values that contain spaces.");
                    }
                    if (!isFlag) {
                        const bool wantsImage =
                            std::find(supported.begin(), supported.end(), "--in") != supported.end() &&
                            std::find(seen.begin(), seen.end(), "--in") == seen.end();
                        return fail("unexpected argument: " + arg,
                                    wantsImage ? "Name the image with --in: --in <image>."
                                               : "Quote values that contain spaces.");
                    }
                    // "--key=secret" must not put the value on the terminal or into a log.
                    const std::size_t equals = arg.find('=');
                    if (equals != std::string::npos) {
                        const std::string name = arg.substr(0, equals);
                        return fail("unknown flag: " + name + "=...",
                                    findFlag(name) != nullptr
                                        ? "Write the value as a separate argument: " + name + " <value>."
                                        : std::string());
                    }
                    std::optional<std::string_view> suggestion = closest(arg, supported);
                    if ((arg == "--force" || arg == "-f") &&
                        std::find(supported.begin(), supported.end(), "--overwrite") != supported.end()) {
                        suggestion = "--overwrite";
                    }
                    if (suggestion == "--msg-block") {
                        suggestion = "--message";
                    }
                    return fail("unknown flag: " + arg,
                                suggestion ? "Did you mean " + std::string(*suggestion) + "?" : std::string());
                }
                if (!usable) {
                    return fail(std::string(flag->name) + " is not supported for this command.");
                }

                std::string value;
                if (flag->takesValue) {
                    if (!takesNext(args, i)) {
                        return fail(std::string(flag->name) + " requires a value.");
                    }
                    value = args[++i];
                    const std::string_view same = flag->name == "--msg-block" ? "--message" : flag->name;
                    if (same != "--color" && std::find(seen.begin(), seen.end(), same) != seen.end()) {
                        return fail(std::string(same) + " was given more than once.",
                                    same == "--message" ? "--msg-block is the same option." : "");
                    }
                    seen.push_back(same);
                }

                const std::string_view name = flag->name;
                if (flag->takesValue && value.empty()) {
                    // Given but empty is not the same as left out. Empty keys and key sources are refused with the key.
                    if (name == "--in" || name == "--out") {
                        return fail(std::string(name) + " requires a non-empty image path.");
                    }
                    if (name == "--debug-json" || name == "--debug-svg") {
                        return fail(std::string(name) + " requires a non-empty file path.");
                    }
                }
                if (name == "--json") {
                    options.json = true;
                } else if (name == "--overwrite") {
                    options.overwrite = true;
                } else if (name == "--allow-large-image") {
                    options.allowLargeImage = true;
                } else if (name == "--no-resource-notices") {
                    options.noResourceNotices = true;
                } else if (name == "--non-interactive") {
                    options.nonInteractive = true;
                } else if (name == "--step-search") {
                    options.enableStepSearch = true;
                } else if (name == "--in") {
                    options.inputPath = value;
                } else if (name == "--out") {
                    options.outputPath = value;
                } else if (name == "--debug-json") {
                    options.debugJsonPath = value;
                } else if (name == "--debug-svg") {
                    options.debugSvgPath = value;
                } else if (name == "--message" || name == "--msg-block") {
                    options.message = value;
                    options.hasMessage = true;
                } else if (name == "--key") {
                    options.key = value;
                } else if (name == "--key-file") {
                    options.keyFilePath = value;
                    options.keyFileGiven = true;
                } else if (name == "--key-env") {
                    options.keyEnvName = value;
                    options.keyEnvGiven = true;
                } else if (name == "--color") {
                    const auto colorMode = parseColorModeValue(value);
                    if (!colorMode) {
                        return fail("invalid --color value: " + value, "Supported color modes: auto, always, never.");
                    }
                    options.colorMode = *colorMode;
                } else if (name == "--protocol") {
                    const auto protocol = parseProtocol(value);
                    if (!protocol) {
                        return fail("invalid --protocol value: " + value, "Supported protocols: classic, mosaic.");
                    }
                    options.protocol = *protocol;
                } else if (name == "--step") {
                    if (!parseFloat(value, options.step) || !(options.step > 0.0f)) {
                        return fail("invalid --step value: " + value, "--step must be a positive number.");
                    }
                } else if (name == "--layout") {
                    const bool allowAuto = commandAllowsAutoLayout(kind);
                    const auto layout = parseLayout(value);
                    const std::string choices = allowAuto ? "Supported layouts: center-ring, keyed-shuffle, auto."
                                                          : "Supported layouts: center-ring, keyed-shuffle.";
                    if (!layout) {
                        return fail("invalid --layout value: " + value, choices);
                    }
                    if (!allowAuto && *layout == LayoutMode::Auto) {
                        return fail("layout auto is not supported for this command.", choices);
                    }
                    options.layout = *layout;
                } else { // the --max-* limits
                    long long parsed = 0;
                    if (!parsePositiveInteger(value, parsed)) {
                        return fail("invalid " + std::string(name) + " value: " + value,
                                    std::string(name) + " must be a positive integer.");
                    }
                    (name == "--max-pixels"  ? options.maxPixels
                     : name == "--max-width" ? options.maxWidth
                     : name == "--max-height" ? options.maxHeight
                                              : options.maxMessageBytes) = parsed;
                }
            }
            return 0;
        }

        // The first argument from `start` that is neither a flag nor a flag's value.
        std::optional<std::size_t> firstWord(const std::vector<std::string> &args, std::size_t start) {
            for (std::size_t i = start; i < args.size(); ++i) {
                if (takesNext(args, i)) {
                    ++i;
                } else if (args[i].empty() || args[i].front() != '-') {
                    return i;
                }
            }
            return std::nullopt;
        }

        int unknownCommand(bool jsonMode, const std::string &command, std::string_view argv0) {
            const auto suggestion = closest(command, kCommandNames);
            return usageError(jsonMode, "unknown command: " + command,
                              suggestion ? "Did you mean " + std::string(*suggestion) + "?" : std::string(),
                              std::string(argv0) + " help");
        }

        // `rse help [command]`
        int showHelp(const std::vector<std::string> &args, std::string_view argv0) {
            const auto word = firstWord(args, 2);
            if (!word || args[*word] == "help") {
                printGeneralUsage(std::cout, argv0);
                return 0;
            }
            const std::string &topic = args[*word];
            if (topic == "run") {
                printRunUsage(std::cout, argv0);
            } else if (topic == "config") {
                const auto next = firstWord(args, *word + 1);
                if (next && args[*next] == "show") {
                    printCommandUsage(std::cout, CommandKind::ConfigShow, argv0);
                } else {
                    printConfigUsage(std::cout, argv0);
                }
            } else if (const auto kind = commandKind(topic)) {
                printCommandUsage(std::cout, *kind, argv0);
            } else {
                return unknownCommand(containsFlag(args, 2, "--json"), topic, argv0);
            }
            return 0;
        }
    } // namespace

    ParseCommandIRResult parseCommandLineToIR(int argc, char **argv, std::string_view argv0) {
        ParseCommandIRResult result;
        const std::vector<std::string> args(argv, argv + argc);
        if (args.size() < 2) {
            printGeneralUsage(std::cout, argv0);
            return result;
        }

        const std::string &command = args[1];
        if (command == "--help" || command == "-h" || command == "help") {
            result.exitCode = showHelp(args, argv0);
            return result;
        }

        std::size_t optionsStart = 2;
        std::optional<CommandKind> kind = commandKind(command);
        if (command == "config") {
            const auto word = firstWord(args, 2);
            if (word && args[*word] == "show") {
                kind = CommandKind::ConfigShow;
            }
            if (wantsHelp(args, 2)) {
                if (kind) {
                    printCommandUsage(std::cout, *kind, argv0);
                } else {
                    printConfigUsage(std::cout, argv0);
                }
                return result;
            }
            if (!kind) {
                result.exitCode = usageError(
                    containsFlag(args, 2, "--json"),
                    word ? "unknown config subcommand: " + args[*word] : "missing config subcommand.",
                    "", std::string(argv0) + " config show");
                return result;
            }
        }
        if (!kind) {
            if (command == "--color" || command == "--json") {
                if (command == "--color" && args.size() < 3) {
                    result.exitCode = usageError(false, "--color requires a value.",
                                                 "Supported color modes: auto, always, never.",
                                                 std::string(argv0) + " help");
                } else {
                    result.exitCode = usageError(containsFlag(args, 1, "--json"), "no command was given.", "",
                                                 std::string(argv0) + " help");
                }
                return result;
            }
            result.exitCode = unknownCommand(containsFlag(args, 2, "--json"), command, argv0);
            return result;
        }

        std::vector<std::string> options(args);
        if (*kind == CommandKind::ConfigShow) {
            options.erase(options.begin() + static_cast<std::ptrdiff_t>(*firstWord(args, 2)));
        }
        if (wantsHelp(options, optionsStart)) {
            printCommandUsage(std::cout, *kind, argv0);
            return result;
        }

        result.command.kind = *kind;
        result.command.options.layout = commandSpec(*kind).defaultLayout;
        result.exitCode = parseOptions(options, optionsStart, *kind, result.command.options, argv0);
        result.parseSucceeded = result.exitCode == 0;
        return result;
    }

    ParseRunCommandResult parseRunCommandArgs(int argc, char **argv, std::string_view argv0) {
        ParseRunCommandResult result;
        const std::vector<std::string> args(argv, argv + argc);
        if (wantsHelp(args, 2)) {
            printRunUsage(std::cout, argv0);
            return result;
        }

        const bool jsonMode = containsFlag(args, 2, "--json");
        const auto fail = [&](const std::string &message, const std::string &hint = {}) {
            result.exitCode = usageError(jsonMode, message, hint, std::string(argv0) + " help run");
            return result;
        };
        for (std::size_t i = 2; i < args.size(); ++i) {
            const std::string &arg = args[i];
            if (arg == "--dry-run") {
                result.options.dryRun = true;
            } else if (arg == "--overwrite") {
                result.options.overwrite = true;
            } else if (arg == "--allow-large-image") {
                result.options.allowLargeImage = true;
            } else if (arg == "--no-resource-notices") {
                result.options.noResourceNotices = true;
            } else if (arg == "--non-interactive") {
                result.options.nonInteractive = true;
            } else if (arg == "--color") {
                if (!takesNext(args, i)) {
                    return fail("--color requires a value.", "Supported color modes: auto, always, never.");
                }
                const auto colorMode = parseColorModeValue(args[++i]);
                if (!colorMode) {
                    return fail("invalid --color value: " + args[i], "Supported color modes: auto, always, never.");
                }
                result.options.colorMode = *colorMode;
            } else if (arg == "--json") {
                return fail("workflow JSON mode is not supported yet.", "Use direct commands with --json.");
            } else if (arg.size() > 1 && arg.front() == '-') {
                const auto suggestion = closest(arg, {"--dry-run", "--overwrite", "--color", "--allow-large-image",
                                                      "--no-resource-notices", "--non-interactive"});
                return fail("unknown run option: " + arg,
                            suggestion ? "Did you mean " + std::string(*suggestion) + "?"
                                       : "Supported run options: --dry-run, --overwrite, --color, "
                                         "--allow-large-image, --no-resource-notices, --non-interactive.");
            } else if (result.options.scriptPath.empty() && !arg.empty()) {
                result.options.scriptPath = arg;
            } else {
                return fail("unexpected extra argument: " + arg);
            }
        }

        if (result.options.scriptPath.empty()) {
            return fail("missing required workflow script path.");
        }

        result.parseSucceeded = true;
        return result;
    }
} // namespace roadscript::cli
