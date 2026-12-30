#include "cli_print.hpp"

#include "cli_report.hpp"
#include "cli_resource_policy.hpp"
#include "cli_system_memory.hpp"
#include "cli_text_safety.hpp"

#include <cstdlib>
#include <cstdio>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>
#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

#include <opencv2/core/version.hpp>

#ifndef RS_CLI_VERSION
#define RS_CLI_VERSION "0.1.0"
#endif

namespace roadscript::cli {
    namespace {
        constexpr int kKeyWidth = 20;

        enum class StyleRole {
            Title,
            Section,
            Label,
            Value,
            Success,
            Failure,
            Warning,
            ProtocolClassic,
            ProtocolMosaic,
            Path,
            Command,
            Note,
            Error
        };

        ColorMode gCliColorMode = ColorMode::Auto;

        // Error messages are written in lower case (JSON carries them unchanged); on screen they start a sentence.
        // Only an ordinary word is capitalised, never a flag, a field name or an identifier.
        std::string sentenceCase(std::string text) {
            std::size_t end = 0;
            while (end < text.size() && text[end] >= 'a' && text[end] <= 'z') {
                ++end;
            }
            if (end > 0 && (end == text.size() || std::string_view(" :,.").find(text[end]) != std::string_view::npos)) {
                text[0] = static_cast<char>(text[0] - 'a' + 'A');
            }
            return text;
        }

        std::string_view trimmedLineEnds(std::string_view text) {
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
                text.remove_suffix(1);
            }
            return text;
        }

        int streamFileDescriptor(std::ostream &out) {
            if (&out == &std::cout) {
                return
#if defined(_WIN32)
                    _fileno(stdout);
#else
                    fileno(stdout);
#endif
            }
            if (&out == &std::cerr) {
                return
#if defined(_WIN32)
                    _fileno(stderr);
#else
                    fileno(stderr);
#endif
            }
            return -1;
        }

        bool streamSupportsColor(std::ostream &out) {
            switch (gCliColorMode) {
                case ColorMode::Always:
                    return true;
                case ColorMode::Never:
                    return false;
                case ColorMode::Auto: {
                    const char *noColor = std::getenv("NO_COLOR");
                    const char *terminal = std::getenv("TERM");
                    if ((noColor != nullptr && *noColor != '\0') ||
                        (terminal != nullptr && std::string_view(terminal) == "dumb")) {
                        return false;
                    }
                    const int fd = streamFileDescriptor(out);
                    if (fd < 0) {
                        return false;
                    }
#if defined(_WIN32)
                    return _isatty(fd) != 0;
#else
                    return isatty(fd) != 0;
#endif
                }
            }
            return false;
        }

        std::string styleText(std::ostream &out, std::string_view text, std::string_view ansiCode) {
            if (!streamSupportsColor(out)) {
                return std::string(text);
            }
            return "\x1b[" + std::string(ansiCode) + "m" + std::string(text) + "\x1b[0m";
        }

        std::string styleByRole(std::ostream &out, std::string_view text, StyleRole role) {
            switch (role) {
                case StyleRole::Title:
                    return styleText(out, text, "1;38;5;81");
                case StyleRole::Section:
                    return styleText(out, text, "1;38;5;110");
                case StyleRole::Label:
                    return styleText(out, text, "38;5;246");
                case StyleRole::Value:
                    return std::string(text);
                case StyleRole::Success:
                    return styleText(out, text, "38;5;78");
                case StyleRole::Failure:
                    return styleText(out, text, "38;5;203");
                case StyleRole::Warning:
                    return styleText(out, text, "38;5;221");
                case StyleRole::ProtocolClassic:
                    return styleText(out, text, "38;5;117");
                case StyleRole::ProtocolMosaic:
                    return styleText(out, text, "38;5;221");
                case StyleRole::Path:
                    return styleText(out, text, "38;5;116");
                case StyleRole::Command:
                    return styleText(out, text, "38;5;81");
                case StyleRole::Note:
                    return styleText(out, text, "38;5;244");
                case StyleRole::Error:
                    return styleText(out, text, "1;38;5;203");
            }
            return std::string(text);
        }

        bool isStatusKey(std::string_view key) {
            return key == "Verification" || key == "Extraction" || key == "Embedding" || key == "Integrity" ||
                key == "Supported" || key == "Fits" || key == "Status" || key == "CLI" ||
                key == "Output exists" || key == "PNG" || key == "JPEG" || key == "WebP" || key == "BMP" ||
                key == "Embed and recover" ||
                key == "Debug JSON exists" || key == "Debug SVG exists";
        }

        bool isProtocolKey(std::string_view key) {
            return key == "Protocol" || key == "Protocol default";
        }

        bool isPathKey(std::string_view key) {
            return key == "Input" || key == "Output" || key == "Script" || key == "Source" ||
                key == "Debug JSON" || key == "Debug SVG" || key == "Failed source" ||
                key.starts_with("Artifact ");
        }

        bool isCommandKey(std::string_view key) {
            return key == "Command";
        }

        std::string styleStatusValue(std::ostream &out, std::string_view value) {
            if (value == "PASS" || value == "succeeded" || value == "yes" || value == "OK" ||
                value == "available" || value == "ready" || value == "linked") {
                return styleByRole(out, value, StyleRole::Success);
            }
            if (value == "FAIL" || value == "FAILED" || value == "failed" || value == "runtime_failure" ||
                value == "recovery_failure") {
                return styleByRole(out, value, StyleRole::Failure);
            }
            if (value == "expected_rejection" || value == "warning" || value.starts_with("not suitable") ||
                value.starts_with("incomplete")) {
                return styleByRole(out, value, StyleRole::Warning);
            }
            if (value.starts_with("available (")) {
                return styleByRole(out, value, StyleRole::Success);
            }
            if (value.find("experimental") != std::string_view::npos) {
                return styleByRole(out, value, StyleRole::Warning);
            }
            return std::string(value);
        }

        std::string paddedKey(std::string_view key) {
            std::ostringstream out;
            out << std::left << std::setw(kKeyWidth) << key;
            return out.str();
        }

        std::string styleLabel(std::ostream &out, std::string_view label) {
            return styleByRole(out, paddedKey(label), StyleRole::Label);
        }

        std::string styleKeyValue(std::ostream &out, std::string_view key, std::string_view value) {
            if (isStatusKey(key)) {
                return styleStatusValue(out, value);
            }
            if (isProtocolKey(key)) {
                if (value.find("Mosaic") != std::string_view::npos) {
                    return styleByRole(out, value, StyleRole::ProtocolMosaic);
                }
                return styleByRole(out, value, StyleRole::ProtocolClassic);
            }
            if (isPathKey(key)) {
                return styleByRole(out, value, StyleRole::Path);
            }
            if (isCommandKey(key)) {
                return styleByRole(out, value, StyleRole::Command);
            }
            return styleByRole(out, value, StyleRole::Value);
        }
    } // namespace

    void setCliColorMode(ColorMode mode) {
        gCliColorMode = mode;
    }

    ColorMode cliColorMode() {
        return gCliColorMode;
    }

    void printTitle(std::ostream &out, std::string_view title) {
        out << styleByRole(out, title, StyleRole::Title) << "\n";
    }

    void printSectionHeader(std::ostream &out, std::string_view title) {
        out << styleByRole(out, title, StyleRole::Section) << "\n";
    }

    void printExampleLine(std::ostream &out, std::string_view commandLine) {
        out << "  " << styleByRole(out, displayText(commandLine), StyleRole::Command) << "\n";
    }

    void printKeyValue(std::ostream &out, std::string_view key, std::string_view value) {
        out << styleLabel(out, key) << ": " << styleKeyValue(out, key, displayText(value)) << "\n";
    }

    void printKeyValue(std::ostream &out, std::string_view key, int value) {
        out << styleLabel(out, key) << ": " << value << "\n";
    }

    void printKeyValue(std::ostream &out, std::string_view key, std::size_t value) {
        out << styleLabel(out, key) << ": " << value << "\n";
    }

    void printKeyValue(std::ostream &out, std::string_view key, long long value) {
        out << styleLabel(out, key) << ": " << value << "\n";
    }

    void printKeyValue(std::ostream &out, std::string_view key, double value, int precision) {
        std::ostringstream formatted;
        formatted << std::fixed << std::setprecision(precision) << value;
        printKeyValue(out, key, formatted.str());
    }

    void printMessageBlock(std::ostream &out, std::string_view message) {
        for (const std::string &line : displayLines(message)) {
            out << "  | " << line << "\n";
        }
    }

    void printHelpRow(std::ostream &out, std::string_view name, std::string_view text, int width) {
        std::ostringstream padded;
        padded << std::left << std::setw(width) << name;
        out << styleByRole(out, padded.str(), StyleRole::Label) << ": " << displayText(text) << "\n";
    }

    void printTextLine(std::ostream &out, std::string_view text) {
        out << "  " << displayText(text) << "\n";
    }

    void printWarningLine(std::ostream &out, std::string_view warning) {
        out << styleByRole(out, "Warning:", StyleRole::Warning) << " " << displayText(warning) << "\n";
    }

    void printStatusLine(std::ostream &out, std::string_view label, bool succeeded) {
        printKeyValue(out, label, succeeded ? "PASS" : "FAIL");
    }

    void printHumanError(std::ostream &out, std::string_view reason) {
        out << styleByRole(out, "Error:", StyleRole::Error) << " "
            << sentenceCase(displayText(trimmedLineEnds(reason))) << "\n";
    }

    void printTryLine(std::ostream &out, std::string_view commandLine) {
        out << styleByRole(out, "Try:", StyleRole::Warning) << "\n";
        printExampleLine(out, commandLine);
    }

    void printNoteLine(std::ostream &out, std::string_view note) {
        out << styleByRole(out, "Note:", StyleRole::Note) << " "
            << styleByRole(out, displayText(note), StyleRole::Note) << "\n";
    }

    void printDiagnostic(std::ostream &out, const roadscript::cli::dsl::Diagnostic &diagnostic) {
        out << displayText(diagnostic.span.file)
            << ":" << diagnostic.span.begin.line
            << ":" << diagnostic.span.begin.column
            << ": " << displayText(diagnostic.message) << "\n";
    }

    // For people. JSON keeps the Engine's lower-case names.
    std::string formatProtocolLabel(roadscript::watermark::Protocol protocol) {
        return roadscript::watermark::isMosaicProtocol(protocol) ? "Mosaic (experimental)" : "Classic";
    }

    std::string formatBoolYesNo(bool value) {
        return value ? "yes" : "no";
    }

    std::string formatBoolOnOff(bool value) {
        return value ? "on" : "off";
    }

    std::string formatPassFail(bool value) {
        return value ? "PASS" : "FAIL";
    }

    std::string jsonEscape(std::string_view input) {
        return jsonEscapeText(input);
    }

    std::string xmlEscape(std::string_view input) {
        std::string out;
        out.reserve(input.size() + 8);
        for (const unsigned char c : input) {
            switch (c) {
                case '&': out += "&amp;"; break;
                case '<': out += "&lt;"; break;
                case '>': out += "&gt;"; break;
                case '"': out += "&quot;"; break;
                case '\'': out += "&apos;"; break;
                default: out += static_cast<char>(c); break;
            }
        }
        return out;
    }

    std::string jsonString(std::string_view input) {
        return "\"" + jsonEscape(input) + "\"";
    }

    std::string jsonNumber(double value, int precision) {
        if (!std::isfinite(value)) {
            return "null";
        }

        std::ostringstream out;
        out << std::fixed << std::setprecision(precision) << value;
        return out.str();
    }

    void jsonFieldString(std::ostream &out, bool &first, std::string_view key, std::string_view value) {
        if (!first) out << ",\n";
        first = false;
        out << "  " << jsonString(key) << ": " << jsonString(value);
    }

    void jsonFieldInt(std::ostream &out, bool &first, std::string_view key, int value) {
        if (!first) out << ",\n";
        first = false;
        out << "  " << jsonString(key) << ": " << value;
    }

    void jsonFieldBool(std::ostream &out, bool &first, std::string_view key, bool value) {
        if (!first) out << ",\n";
        first = false;
        out << "  " << jsonString(key) << ": " << (value ? "true" : "false");
    }

    void jsonFieldNull(std::ostream &out, bool &first, std::string_view key) {
        if (!first) out << ",\n";
        first = false;
        out << "  " << jsonString(key) << ": null";
    }

    void jsonFieldDouble(
        std::ostream &out,
        bool &first,
        std::string_view key,
        double value,
        int precision
    ) {
        if (!first) out << ",\n";
        first = false;
        out << "  " << jsonString(key) << ": " << jsonNumber(value, precision);
    }

    void emitMosaicEmbedJsonFields(
        std::ostream &out,
        bool &first,
        const roadscript::watermark::EmbedBGRAResult &result
    ) {
        jsonFieldInt(out, first, "overhead_bits", result.overheadBits);
        jsonFieldInt(out, first, "effective_payload_bits", result.effectivePayloadBits);
        jsonFieldBool(out, first, "metadata_recovered", result.metadataRecovered);
        jsonFieldInt(out, first, "valid_fragments", result.validFragments);
        jsonFieldInt(out, first, "unique_fragments", result.uniqueFragments);
        jsonFieldInt(out, first, "valid_parity_fragments", result.validParityFragments);
        jsonFieldInt(out, first, "recovered_via_parity", result.recoveredSourceFragmentsViaParity);
        jsonFieldBool(out, first, "local_search", result.localSearchEnabled);
    }

    void emitMosaicDecodeJsonFields(
        std::ostream &out,
        bool &first,
        const roadscript::watermark::DecodeResult &result
    ) {
        jsonFieldInt(out, first, "overhead_bits", result.overheadBits);
        jsonFieldInt(out, first, "effective_payload_bits", result.effectivePayloadBits);
        jsonFieldBool(out, first, "metadata_recovered", result.metadataRecovered);
        jsonFieldInt(out, first, "valid_fragments", result.validFragments);
        jsonFieldInt(out, first, "unique_fragments", result.uniqueFragments);
        jsonFieldInt(out, first, "valid_parity_fragments", result.validParityFragments);
        jsonFieldInt(out, first, "recovered_via_parity", result.recoveredSourceFragmentsViaParity);
        jsonFieldBool(out, first, "local_search", result.localSearchEnabled);
    }

    void printMosaicEmbedLines(std::ostream &out, const roadscript::watermark::EmbedBGRAResult &result) {
        if (result.protocol != "mosaic") {
            return;
        }
        printKeyValue(out, "Overhead bits", result.overheadBits);
        printKeyValue(out, "Effective payload", result.effectivePayloadBits);
        printKeyValue(out, "Metadata recovered", formatBoolYesNo(result.metadataRecovered));
        printKeyValue(out, "Valid fragments", result.validFragments);
        printKeyValue(out, "Unique fragments", result.uniqueFragments);
        printKeyValue(out, "Valid parity", result.validParityFragments);
        printKeyValue(out, "Recovered parity", result.recoveredSourceFragmentsViaParity);
        printKeyValue(out, "Local search", formatBoolOnOff(result.localSearchEnabled));
    }

    void printMosaicDecodeLines(std::ostream &out, const roadscript::watermark::DecodeResult &result) {
        if (result.protocol != "mosaic") {
            return;
        }
        printKeyValue(out, "Overhead bits", result.overheadBits);
        printKeyValue(out, "Effective payload", result.effectivePayloadBits);
        printKeyValue(out, "Metadata recovered", formatBoolYesNo(result.metadataRecovered));
        printKeyValue(out, "Valid fragments", result.validFragments);
        printKeyValue(out, "Unique fragments", result.uniqueFragments);
        printKeyValue(out, "Valid parity", result.validParityFragments);
        printKeyValue(out, "Recovered parity", result.recoveredSourceFragmentsViaParity);
        printKeyValue(out, "Local search", formatBoolOnOff(result.localSearchEnabled));
    }

    void printProtocolBannerIfNeeded(std::ostream &out, roadscript::watermark::Protocol protocol) {
        if (roadscript::watermark::isMosaicProtocol(protocol)) {
            printKeyValue(out, "Protocol", formatProtocolLabel(protocol));
        }
    }

    void printJsonError(std::ostream &out, std::string_view reason, std::string_view code) {
        out << "{\n"
            << "  \"status\": \"FAIL\",\n";
        if (!code.empty()) {
            out << "  \"error_code\": " << jsonString(code) << ",\n";
        }
        out << "  \"error\": " << jsonString(reason) << "\n"
            << "}\n";
    }

    void printConfig(std::ostream &out) {
        printTitle(out, "Cyphra Configuration");
        out << "\n";
        printSectionHeader(out, "DEFAULTS");
        printKeyValue(out, "Protocol", "Classic");
        printKeyValue(out, "Step", 30);
        printKeyValue(out, "Layout", "center-ring");
        printKeyValue(out, "Color", "auto");
        out << "\n";

        printSectionHeader(out, "RESOURCE PREFERENCES");
        printKeyValue(out, "Classic resolution",
                      formatMegapixels(static_cast<long long>(resource::kClassicPreferredPixels)));
        printKeyValue(out, "Mosaic resolution",
                      formatMegapixels(static_cast<long long>(resource::kMosaicPreferredPixels)));
        const SystemMemory memory = querySystemMemory();
        std::string budget = std::to_string(resource::kPreferredMemoryPercent) + "% of installed memory";
        if (memory.installedBytes) {
            budget += " (" + formatMemorySize(resource::preferredBudgetBytes(*memory.installedBytes)) + ")";
        }
        printKeyValue(out, "Memory budget", budget);
        printKeyValue(out, "Beyond these", "--allow-large-image, for one command");
        out << "\n";

        printSectionHeader(out, "CONFIGURATION SOURCE");
        printKeyValue(out, "Source", "built-in defaults");
        printKeyValue(out, "Config file", "none");
    }
} // namespace roadscript::cli
