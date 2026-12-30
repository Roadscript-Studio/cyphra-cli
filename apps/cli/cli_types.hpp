#pragma once

#include "roadscript/watermark/api.hpp"

#include <optional>
#include <string>
#include <vector>

namespace roadscript::cli {
    enum class ColorMode {
        Auto,
        Always,
        Never,
    };

    enum class LayoutMode {
        CenterRing,
        KeyedShuffle,
        Auto,
    };

    struct CommonOptions {
        std::string inputPath;
        std::string outputPath;
        std::string debugJsonPath;
        std::string debugSvgPath;
        std::string message;
        std::optional<std::string> key;
        std::string keyFilePath;
        std::string keyEnvName;
        // Set when a key source was named, even with an empty value: that is an error, never "no key".
        bool keyFileGiven = false;
        bool keyEnvGiven = false;
        // Set by a workflow. Nothing may replace a protected path (an input, key file or the script) or a file this
        // same step already wrote; a file another step wrote needs `overwrite: true` on the step replacing it.
        std::vector<std::string> protectedPaths;
        std::vector<std::string> repeatedOutputs;
        std::vector<std::string> earlierOutputs;
        std::optional<long long> maxPixels;
        std::optional<long long> maxWidth;
        std::optional<long long> maxHeight;
        std::optional<long long> maxMessageBytes;
        float step = 30.0f;
        roadscript::watermark::Protocol protocol = roadscript::watermark::Protocol::Classic;
        LayoutMode layout = LayoutMode::CenterRing;
        ColorMode colorMode = ColorMode::Auto;
        bool enableStepSearch = false;
        bool hasMessage = false;
        bool json = false;
        bool overwrite = false;         // --overwrite, or `overwrite: true` on a workflow step
        bool overwriteExisting = false; // `run --overwrite`: files that existed before the workflow started
        bool inWorkflow = false;
        std::string progressLabel; // which workflow step this is, for progress lines
        bool allowLargeImage = false;   // may go past the preferred resolution and memory budget, this time
        bool noResourceNotices = false; // says nothing in passing about memory and time
        bool nonInteractive = false;    // never asks a question
    };
} // namespace roadscript::cli
