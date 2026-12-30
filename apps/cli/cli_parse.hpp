#pragma once

#include "cli_ir.hpp"
#include "cli_types.hpp"

#include <opencv2/core.hpp>

#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace roadscript::cli {
    struct ParseCommandIRResult {
        CommandIR command;
        bool parseSucceeded = false;
        int exitCode = 0;
    };

    struct RunCommandOptions {
        std::string scriptPath;
        bool dryRun = false;
        bool overwrite = false;
        bool allowLargeImage = false;
        bool noResourceNotices = false;
        bool nonInteractive = false;
        ColorMode colorMode = ColorMode::Auto;
    };

    struct ParseRunCommandResult {
        RunCommandOptions options;
        bool parseSucceeded = false;
        int exitCode = 0;
    };

    // Parsing stays in the CLI so the engine remains focused on watermark
    // logic rather than command-line concerns.
    std::string protocolToString(roadscript::watermark::Protocol protocol);
    std::string layoutToString(LayoutMode layout);
    bool usesKeyedShuffle(LayoutMode layout);
    // True when `flag` appears as a flag from `startIndex` on, not as the value of another flag.
    bool hasFlag(int argc, char **argv, int startIndex, std::string_view flag);
    // `--color` and `--json` may be written before the command; this returns the arguments with them after it.
    std::vector<char *> normalizeArguments(int argc, char **argv);
    void printCommandUsage(std::ostream &out, CommandKind kind, std::string_view argv0);
    void printGeneralUsage(std::ostream &out, std::string_view argv0);

    ParseCommandIRResult parseCommandLineToIR(int argc, char **argv, std::string_view argv0);
    ParseRunCommandResult parseRunCommandArgs(int argc, char **argv, std::string_view argv0);
} // namespace roadscript::cli
