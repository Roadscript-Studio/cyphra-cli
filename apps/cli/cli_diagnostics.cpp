#include "cli_diagnostics.hpp"

#include "cli_failure.hpp"
#include "cli_print.hpp"
#include "cli_resource_policy.hpp"

#include "roadscript/watermark/api.hpp"
#include "roadscript/watermark/core.hpp"
#include "roadscript/watermark/extract.hpp"

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <array>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

namespace roadscript::cli {
    namespace {
        // Supplied by the build (-DRSE_ENGINE_REVISION=...); the Engine does not report its own revision.
#if defined(RSE_ENGINE_REVISION)
        constexpr const char *kEngineRevision = RSE_ENGINE_REVISION;
#else
        constexpr const char *kEngineRevision = "not recorded";
#endif

        std::string engineVersion() {
            const std::string full = roadscript::watermark::version();
            const std::size_t at = full.rfind(" v");
            return at == std::string::npos ? full : full.substr(at + 2);
        }

        bool codecWorks(const char *extension) {
            const cv::Mat sample(16, 16, CV_8UC3, cv::Scalar(40, 120, 200));
            try {
                std::vector<unsigned char> encoded;
                return cv::imencode(extension, sample, encoded) &&
                       !cv::imdecode(encoded, cv::IMREAD_UNCHANGED).empty();
            } catch (const cv::Exception &) {
                return false;
            }
        }

        bool roundTripWorks() {
            cv::Mat source(256, 256, CV_8UC4);
            for (int y = 0; y < source.rows; ++y) {
                for (int x = 0; x < source.cols; ++x) {
                    source.at<cv::Vec4b>(y, x) = cv::Vec4b(static_cast<uchar>(60 + x / 2), static_cast<uchar>(60 + y / 2),
                                                           static_cast<uchar>(90 + (x * 7 + y * 13) % 64), 255);
                }
            }
            const std::string message = "self-test";
            cv::Mat marked(source.rows, source.cols, source.type());
            const auto embedded = roadscript::watermark::embedBGRAWithResult(
                {source.ptr<std::uint8_t>(), source.cols, source.rows, static_cast<int>(source.step)},
                {marked.ptr<std::uint8_t>(), marked.cols, marked.rows, static_cast<int>(marked.step)},
                message, roadscript::watermark::EmbedOptions{});
            if (!embedded.ok) {
                return false;
            }
            std::vector<unsigned char> encoded;
            if (!cv::imencode(".png", marked, encoded)) {
                return false;
            }
            const auto decoded = roadscript::watermark::decodeFromBGR(
                cv::imdecode(encoded, cv::IMREAD_COLOR), roadscript::watermark::DecodeOptions{});
            return decoded.ok && decoded.message == message;
        }
    } // namespace

    int runVersion(bool jsonMode) {
        if (jsonMode) {
            bool first = true;
            std::cout << "{\n";
            jsonFieldString(std::cout, first, "status", "OK");
            jsonFieldString(std::cout, first, "version", RS_CLI_VERSION);
            jsonFieldString(std::cout, first, "engine_version", engineVersion());
            jsonFieldString(std::cout, first, "engine_revision", kEngineRevision);
            jsonFieldString(std::cout, first, "opencv_version", CV_VERSION);
            std::cout << "\n}\n";
            return 0;
        }
        printTitle(std::cout, "Cyphra CLI");
        printKeyValue(std::cout, "Version", RS_CLI_VERSION);
        printKeyValue(std::cout, "Engine", "Roadscript Engine " + engineVersion());
        printKeyValue(std::cout, "Engine revision", kEngineRevision);
        printKeyValue(std::cout, "OpenCV", CV_VERSION);
        return 0;
    }

    int runDoctor(bool jsonMode) {
        struct Check {
            const char *label;
            const char *jsonName;
            bool passed;
        };
        const std::array<Check, 5> checks{{
            {"PNG", "png", codecWorks(".png")},
            {"JPEG", "jpeg", codecWorks(".jpg")},
            {"WebP", "webp", codecWorks(".webp")},
            {"BMP", "bmp", codecWorks(".bmp")},
            {"Embed and recover", "embed_and_recover", roundTripWorks()},
        }};
        bool healthy = true;
        for (const Check &check : checks) {
            healthy = healthy && check.passed;
        }

        if (jsonMode) {
            bool first = true;
            std::cout << "{\n";
            jsonFieldString(std::cout, first, "status", healthy ? "OK" : "FAIL");
            jsonFieldString(std::cout, first, "version", RS_CLI_VERSION);
            jsonFieldString(std::cout, first, "engine_version", engineVersion());
            jsonFieldString(std::cout, first, "engine_revision", kEngineRevision);
            jsonFieldString(std::cout, first, "opencv_version", CV_VERSION);
            for (const Check &check : checks) {
                jsonFieldBool(std::cout, first, check.jsonName, check.passed);
            }
            std::cout << "\n}\n";
            return healthy ? 0 : kExitFailure;
        }
        printTitle(std::cout, "Cyphra Doctor");
        std::cout << "\n";
        printSectionHeader(std::cout, "ENVIRONMENT");
        printKeyValue(std::cout, "Version", RS_CLI_VERSION);
        printKeyValue(std::cout, "Engine", "Roadscript Engine " + engineVersion());
        printKeyValue(std::cout, "OpenCV", CV_VERSION);
        std::cout << "\n";
        printSectionHeader(std::cout, "IMAGE FORMATS");
        std::size_t passed = 0;
        for (std::size_t i = 0; i < checks.size(); ++i) {
            if (i + 1 == checks.size()) { // the last check embeds and recovers; the others read and write a format
                std::cout << "\n";
                printSectionHeader(std::cout, "PROCESSING");
            }
            printKeyValue(std::cout, checks[i].label, checks[i].passed ? "PASS" : "FAIL");
            passed += checks[i].passed ? 1 : 0;
        }
        std::cout << "\n";
        printKeyValue(std::cout, "Status", healthy ? "OK" : "FAIL");
        const std::string total = std::to_string(checks.size());
        printTextLine(std::cout, healthy ? "All " + total + " checks passed."
                                         : std::to_string(checks.size() - passed) + " of " + total + " checks failed.");
        return healthy ? 0 : kExitFailure;
    }

    int runConfigShow(bool jsonMode) {
        if (jsonMode) {
            bool first = true;
            std::cout << "{\n";
            jsonFieldString(std::cout, first, "status", "OK");
            jsonFieldString(std::cout, first, "protocol", "classic");
            jsonFieldDouble(std::cout, first, "step", 30.0, 2);
            jsonFieldString(std::cout, first, "layout", "center-ring");
            jsonFieldString(std::cout, first, "color", "auto");
            jsonFieldString(std::cout, first, "source", "built-in defaults");
            jsonFieldInt(std::cout, first, "classic_preferred_pixels",
                         static_cast<int>(resource::kClassicPreferredPixels));
            jsonFieldInt(std::cout, first, "mosaic_preferred_pixels",
                         static_cast<int>(resource::kMosaicPreferredPixels));
            jsonFieldInt(std::cout, first, "preferred_memory_percent",
                         static_cast<int>(resource::kPreferredMemoryPercent));
            std::cout << "\n}\n";
            return 0;
        }
        printConfig(std::cout);
        return 0;
    }
} // namespace roadscript::cli
