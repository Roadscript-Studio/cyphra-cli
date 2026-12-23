#include "cli_failure.hpp"

#include "cli_print.hpp"

#include <opencv2/core.hpp>
#include <opencv2/core/utils/logger.hpp>

#include <atomic>
#include <iostream>
#include <new>

namespace roadscript::cli {
    namespace {
        std::atomic<bool> gAllocationFailed{false};

        // Replaces OpenCV's default printing; cv::error still throws after calling it.
        int onOpenCvError(int status, const char *, const char *, const char *, int, void *) {
            if (status == cv::Error::StsNoMem) {
                gAllocationFailed = true;
            }
            return 0;
        }

        void onNewFailure() {
            gAllocationFailed = true;
            throw std::bad_alloc();
        }
    } // namespace

    void installFailureHooks() {
        cv::redirectError(onOpenCvError);
        std::set_new_handler(onNewFailure);
        cv::utils::logging::setLogLevel(cv::utils::logging::LOG_LEVEL_SILENT);
    }

    void resetAllocationFailure() {
        gAllocationFailed = false;
    }

    bool allocationFailed() {
        return gAllocationFailed;
    }

    bool mentionsAllocationFailure(std::string_view message) {
        return message.find("Insufficient memory") != std::string_view::npos ||
            message.find("Failed to allocate") != std::string_view::npos ||
            message.find("bad_alloc") != std::string_view::npos ||
            message.find("bad allocation") != std::string_view::npos;
    }

    int reportFailure(bool jsonMode, std::string_view code, const std::string &message, const std::string &note) {
        if (jsonMode) {
            printJsonError(std::cout, message, code);
        } else {
            printHumanError(std::cerr, message);
            if (!note.empty()) {
                printNoteLine(std::cerr, note);
            }
        }
        return 1;
    }

    int reportOutOfMemory(bool jsonMode, const std::string &consequence) {
        return reportFailure(
            jsonMode,
            error_code::kOutOfMemory,
            "not enough memory to process this image. " + consequence,
            "Close other applications or use a smaller image."
        );
    }

    int reportException(bool jsonMode, const std::exception &e) {
        const std::string message = e.what();
        const auto *cvError = dynamic_cast<const cv::Exception *>(&e);
        if (allocationFailed() || dynamic_cast<const std::bad_alloc *>(&e) != nullptr ||
            (cvError != nullptr && cvError->code == cv::Error::StsNoMem) || mentionsAllocationFailure(message)) {
            return reportOutOfMemory(jsonMode, "Nothing was written.");
        }
        if (message.find("CV_IO_MAX_IMAGE") != std::string::npos) {
            return reportFailure(jsonMode, error_code::kImageTooLarge, "the image is too large to decode.");
        }
        return reportFailure(jsonMode, error_code::kProcessing, message);
    }
} // namespace roadscript::cli
