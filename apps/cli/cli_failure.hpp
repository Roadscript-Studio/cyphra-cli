#pragma once

#include <exception>
#include <string>
#include <string_view>

// Failures that are not "no watermark found": resource exhaustion, unreadable input, output problems.
namespace roadscript::cli {
    namespace error_code {
        inline constexpr std::string_view kOutOfMemory = "out_of_memory";
        inline constexpr std::string_view kImageTooLarge = "image_too_large";
        inline constexpr std::string_view kInputNotFound = "input_not_found";
        inline constexpr std::string_view kInvalidImage = "invalid_image";
        inline constexpr std::string_view kUnsupportedOutput = "unsupported_output_format";
        inline constexpr std::string_view kEncodingFailed = "output_encoding_failed";
        inline constexpr std::string_view kOutputWrite = "output_write_failed";
        inline constexpr std::string_view kVerification = "verification_failed";
        inline constexpr std::string_view kPathConflict = "path_conflict";
        inline constexpr std::string_view kProcessing = "processing_error";
        inline constexpr std::string_view kInvalidArguments = "invalid_arguments";
        inline constexpr std::string_view kInvalidKey = "invalid_key";
        inline constexpr std::string_view kCapacity = "insufficient_capacity";
        inline constexpr std::string_view kRecoveryFailed = "recovery_failed";
        inline constexpr std::string_view kOutputExists = "output_exists";
        inline constexpr std::string_view kLimitExceeded = "limit_exceeded";
        inline constexpr std::string_view kIncompleteImage = "incomplete_image";
        // Over a preferred limit: `--allow-large-image` permits it.
        inline constexpr std::string_view kConfirmationRequired = "confirmation_required";
        // Refused to protect the computer: nothing has run out, and no flag changes it.
        inline constexpr std::string_view kResourceRefused = "resource_refused";
    } // namespace error_code

    // Exit statuses. 0 is success.
    inline constexpr int kExitFailure = 1; // the command was understood but did not succeed
    inline constexpr int kExitUsage = 2;   // the command line (or key configuration) is wrong; nothing was processed

    // Installs the process-wide hooks that notice failed allocations (OpenCV's and C++'s) even when a library catches
    // the resulting exception itself, and stops OpenCV writing its own messages to the terminal. Call once.
    void installFailureHooks();

    // Set when an allocation has failed since the last reset.
    void resetAllocationFailure();
    bool allocationFailed();

    bool mentionsAllocationFailure(std::string_view libraryMessage);

    // One clear message for any failure. JSON mode writes {status: FAIL, error_code, error} to standard output;
    // otherwise "Error: ..." and an optional "Note: ..." go to standard error. Returns the exit status, 1.
    int reportFailure(bool jsonMode, std::string_view code, const std::string &message, const std::string &note = {});

    int reportOutOfMemory(bool jsonMode, const std::string &consequence);

    // Classifies an exception that reached a command boundary.
    int reportException(bool jsonMode, const std::exception &e);
} // namespace roadscript::cli
