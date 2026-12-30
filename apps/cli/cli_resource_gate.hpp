#pragma once

#include "cli_image_inspect.hpp"
#include "cli_image_io.hpp"
#include "cli_ir.hpp"
#include "cli_resource_policy.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

// Applies the resource policy to one command: gathers the facts, says what there is to say, and asks when a person is
// there to answer. Workflows, JSON output and anything that is not a terminal are never asked.
namespace roadscript::cli {
    // What was settled before the picture was decoded.
    struct Admission {
        resource::Situation situation; // as judged before decoding
        bool granted = false;          // past a preference, by --allow-large-image or by answering the question
        std::uint64_t approvedBytes = 0;
        std::uint64_t approvedPixels = 0;
        std::vector<resource::Finding> said; // notices already printed
        std::chrono::steady_clock::duration waited{}; // at the question, which is not processing time
    };

    // True when a question may be put to someone: a terminal on both standard input and standard error, in the
    // foreground, not in CI, and neither --json, --non-interactive nor a workflow.
    bool mayAskForConfirmation(const CommonOptions &options);

    // The facts about this command and this picture, from its header.
    resource::Situation describeSituation(const CommandIR &command, const ImageInspection &header,
                                          resource::Operation operation, bool watermarking);

    // Decides, reports and, when allowed to, asks. Returns the exit status when the command must not go on.
    std::optional<int> settleAdmission(const CommandIR &command, const resource::Situation &situation,
                                       Admission &admission);

    // The same for a command and its input. A file that cannot be opened has nothing to judge: the loader reports it.
    std::optional<int> admitInput(const CommandIR &command, const ImageInspection &header,
                                  const resource::Situation &situation, Admission &admission);

    // Only what no permission changes, for work that grows with the picture and has to be done before it is known which
    // operation will run. Never asks. Returns the exit status, having said why, for a picture that cannot be processed.
    std::optional<int> refuseImpossible(const CommandIR &command, const ImageInspection &header,
                                        resource::Situation situation);

    // For the boundaries after admission, before anything is published: stops when the system has come to report
    // critical memory pressure. Returns the exit status, having said why. No permission changes this.
    std::optional<int> stopUnderCriticalPressure(const CommandIR &command);

    struct AdmittedImage {
        LoadedImage loaded;
        std::optional<int> refused; // the exit status, when the decoded picture was not admitted
    };

    // Decodes the picture that was admitted, and judges what was actually decoded again.
    AdmittedImage loadAdmitted(const CommandIR &command, const ImageInspection &header, Admission &admission);
} // namespace roadscript::cli
