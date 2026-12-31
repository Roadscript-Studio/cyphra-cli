#pragma once

#include "cli_ir.hpp"

#include <opencv2/core.hpp>

#include <optional>
#include <string>
#include <string_view>

namespace roadscript::cli {
    int resolveCommandKeySource(CommandIR &command);
    int validateCommandRequirements(const CommandIR &command, std::string_view argv0);
    // Why the step's layout cannot be used without a key, if it cannot. Nothing is read to answer this.
    std::optional<std::string> layoutWithoutKey(const CommandIR &command);
    int checkImageGuardrails(long long width, long long height, const CommandIR &command);
    int checkMessageGuardrail(std::string_view message, const CommandIR &command);
} // namespace roadscript::cli
