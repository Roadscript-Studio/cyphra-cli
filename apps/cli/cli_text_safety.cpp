#include "cli_text_safety.hpp"

#include <cstdio>

namespace roadscript::cli {
    namespace {
        constexpr char32_t kInvalid = 0xFFFFFFFF;
        constexpr std::size_t kLongBlankRun = 16;

        struct CodePoint {
            char32_t value = 0;     // kInvalid for a byte that is not part of valid UTF-8
            std::size_t offset = 0;
            std::size_t length = 1;
        };

        std::vector<CodePoint> decodeUtf8(std::string_view text) {
            std::vector<CodePoint> out;
            out.reserve(text.size());
            std::size_t i = 0;
            while (i < text.size()) {
                const auto lead = static_cast<unsigned char>(text[i]);
                std::size_t length = 0;
                char32_t value = 0;
                char32_t minimum = 0;
                if (lead < 0x80) {
                    length = 1;
                    value = lead;
                } else if (lead >= 0xC2 && lead <= 0xDF) {
                    length = 2;
                    value = lead & 0x1F;
                    minimum = 0x80;
                } else if (lead >= 0xE0 && lead <= 0xEF) {
                    length = 3;
                    value = lead & 0x0F;
                    minimum = 0x800;
                } else if (lead >= 0xF0 && lead <= 0xF4) {
                    length = 4;
                    value = lead & 0x07;
                    minimum = 0x10000;
                }
                bool valid = length != 0 && i + length <= text.size();
                for (std::size_t k = 1; valid && k < length; ++k) {
                    const auto next = static_cast<unsigned char>(text[i + k]);
                    valid = (next & 0xC0) == 0x80;
                    value = (value << 6) | (next & 0x3F);
                }
                valid = valid && value >= minimum && value <= 0x10FFFF && !(value >= 0xD800 && value <= 0xDFFF);
                if (!valid) {
                    out.push_back({kInvalid, i, 1});
                    ++i;
                    continue;
                }
                out.push_back({value, i, length});
                i += length;
            }
            return out;
        }

        bool isTagCharacter(char32_t c) {
            return c >= 0xE0020 && c <= 0xE007E;
        }

        // Characters that are never written to the terminal as they are (tab and line feed are handled by the callers).
        bool isExplicit(char32_t c) {
            return c <= 0x1F || (c >= 0x7F && c <= 0x9F) || (c >= 0x202A && c <= 0x202E) ||
                (c >= 0x2060 && c <= 0x206F) || c == 0x200B || c == 0x2028 || c == 0x2029 || c == 0xFEFF ||
                (c >= 0xFFF9 && c <= 0xFFFC) || (c >= 0xE0000 && c <= 0xE007F);
        }

        // Characters that take up space but show nothing, usable to push following text onto a new screen line.
        bool isBlank(char32_t c) {
            return c == 0x20 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x202F ||
                c == 0x205F || c == 0x3000 || c == 0x115F || c == 0x1160 || c == 0x2800 || c == 0x3164 || c == 0xFFA0;
        }

        std::string marker(char32_t c) {
            char buffer[24];
            std::snprintf(buffer, sizeof(buffer), "\\u{%04X}", static_cast<unsigned>(c));
            return buffer;
        }

        std::string jsonUnit(unsigned value) {
            char buffer[8];
            std::snprintf(buffer, sizeof(buffer), "\\u%04x", value);
            return buffer;
        }
    } // namespace

    std::string displayText(std::string_view text, bool keepTabs) {
        const std::vector<CodePoint> points = decodeUtf8(text);
        std::string out;
        out.reserve(text.size());
        const auto copy = [&](const CodePoint &p) { out.append(text.substr(p.offset, p.length)); };

        for (std::size_t i = 0; i < points.size(); ++i) {
            const char32_t c = points[i].value;
            if (c == kInvalid) {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\x{%02X}",
                              static_cast<unsigned>(static_cast<unsigned char>(text[points[i].offset])));
                out += buffer;
                continue;
            }
            if (isBlank(c)) {
                std::size_t end = i;
                while (end < points.size() && (isBlank(points[end].value) || (keepTabs && points[end].value == '\t'))) {
                    ++end;
                }
                if (end - i >= kLongBlankRun) {
                    out += "[" + std::to_string(end - i) + " blanks]";
                    i = end - 1;
                    continue;
                }
                copy(points[i]);
                continue;
            }
            if (c == 0x1F3F4) {   // a possible emoji tag sequence: flag, optional selector, tag letters, cancel tag
                std::size_t j = i + 1;
                if (j < points.size() && points[j].value == 0xFE0F) {
                    ++j;
                }
                const std::size_t first = j;
                while (j < points.size() && isTagCharacter(points[j].value)) {
                    ++j;
                }
                if (j > first && j < points.size() && points[j].value == 0xE007F) {
                    for (std::size_t k = i; k <= j; ++k) {
                        copy(points[k]);
                    }
                    i = j;
                    continue;
                }
            }
            if (c == '\t' && keepTabs) {
                copy(points[i]);
                continue;
            }
            if (isExplicit(c)) {
                out += marker(c);
                continue;
            }
            copy(points[i]);
        }
        return out;
    }

    std::vector<std::string> displayLines(std::string_view text) {
        std::vector<std::string> lines;
        std::size_t start = 0;
        while (true) {
            const std::size_t newline = text.find('\n', start);
            std::string_view line = text.substr(start, newline == std::string_view::npos ? newline : newline - start);
            if (newline != std::string_view::npos && !line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            lines.push_back(displayText(line, true));
            if (newline == std::string_view::npos) {
                break;
            }
            start = newline + 1;
        }
        return lines;
    }

    std::string jsonEscapeText(std::string_view text) {
        std::string out;
        out.reserve(text.size() + 8);
        for (const CodePoint &point : decodeUtf8(text)) {
            const char32_t c = point.value;
            if (c == kInvalid) {
                out += "\\ufffd";
                continue;
            }
            switch (c) {
                case '"': out += "\\\""; continue;
                case '\\': out += "\\\\"; continue;
                case '\b': out += "\\b"; continue;
                case '\f': out += "\\f"; continue;
                case '\n': out += "\\n"; continue;
                case '\r': out += "\\r"; continue;
                case '\t': out += "\\t"; continue;
                default: break;
            }
            const bool direction = c == 0x200E || c == 0x200F || c == 0x061C;
            if (!isExplicit(c) && !direction) {
                out.append(text.substr(point.offset, point.length));
                continue;
            }
            if (c <= 0xFFFF) {
                out += jsonUnit(static_cast<unsigned>(c));
            } else {
                const unsigned v = static_cast<unsigned>(c) - 0x10000;
                out += jsonUnit(0xD800 + (v >> 10));
                out += jsonUnit(0xDC00 + (v & 0x3FF));
            }
        }
        return out;
    }

    bool isValidUtf8(std::string_view text) {
        for (const CodePoint &point : decodeUtf8(text)) {
            if (point.value == kInvalid) {
                return false;
            }
        }
        return true;
    }

    std::string base64Encode(std::string_view bytes) {
        static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        for (std::size_t i = 0; i < bytes.size(); i += 3) {
            const std::size_t left = bytes.size() - i;
            unsigned value = static_cast<unsigned char>(bytes[i]) << 16;
            if (left > 1) value |= static_cast<unsigned char>(bytes[i + 1]) << 8;
            if (left > 2) value |= static_cast<unsigned char>(bytes[i + 2]);
            out += kAlphabet[(value >> 18) & 0x3F];
            out += kAlphabet[(value >> 12) & 0x3F];
            out += left > 1 ? kAlphabet[(value >> 6) & 0x3F] : '=';
            out += left > 2 ? kAlphabet[value & 0x3F] : '=';
        }
        return out;
    }
} // namespace roadscript::cli
