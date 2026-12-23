#pragma once

#include <string>
#include <string_view>
#include <vector>

// Untrusted text (recovered messages, file names, arguments) must not be able to drive the terminal or imitate the
// CLI's own output. These functions change only what is DISPLAYED; the underlying strings are never modified.
//
// The policy follows the Website workbench. Shown as \u{XXXX}: C0 controls, DEL, C1 controls, bidirectional embeddings,
// overrides and isolates, zero-width space, word joiner and invisible operators, BOM, line and paragraph separators,
// interlinear and object marks, and stray tag characters. Shown as written: ordinary Unicode, combining marks, emoji
// (including joiners, variation selectors and tag sequences) and the implicit direction marks used in real text.
namespace roadscript::cli {
    // One line of output. Line breaks are shown as \u{000A}; a tab is shown as \u{0009} unless `keepTabs`.
    // Bytes that are not UTF-8 are shown as \x{NN}. A run of 16 or more blank characters is summarised as
    // "[N blanks]", so that padding cannot wrap forged text onto its own line.
    std::string displayText(std::string_view text, bool keepTabs = false);

    // The lines of a multi-line message (split at LF or CRLF), each made safe as above with tabs kept.
    std::vector<std::string> displayLines(std::string_view text);

    // A JSON string body: valid JSON that parses back to exactly the given UTF-8 text, with every character from the
    // list above written as an escape. Bytes that are not UTF-8 become U+FFFD.
    std::string jsonEscapeText(std::string_view text);

    bool isValidUtf8(std::string_view text);
    std::string base64Encode(std::string_view bytes);
} // namespace roadscript::cli
