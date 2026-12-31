// Processing integrity and file safety: verified embedding, EXIF orientation, terminal safety, transactional output
// and path collisions. Runs the `rse` binary next to this test (or the path in RSE_BIN) on synthetic images.

#include "apps/cli/cli_file_safety.hpp"
#include "apps/cli/cli_image_encode.hpp"
#include "apps/cli/cli_image_inspect.hpp"
#include "apps/cli/cli_image_io.hpp"
#include "apps/cli/cli_report.hpp"
#include "apps/cli/cli_snr.hpp"
#include "apps/cli/cli_text_safety.hpp"

#include "roadscript/watermark/core.hpp"

#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
namespace cli = roadscript::cli;

namespace {
    int gFailures = 0;
    int gChecks = 0;

    void check(bool condition, const std::string &what, const std::string &context = {}) {
        ++gChecks;
        if (condition) {
            return;
        }
        ++gFailures;
        std::cerr << "[FAIL] " << what << "\n";
        if (!context.empty()) {
            std::cerr << context << "\n";
        }
    }

    std::string readBytes(const fs::path &path) {
        std::ifstream in(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }

    void writeBytes(const fs::path &path, const std::string &bytes) {
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    std::string quote(const std::string &value) {
        std::string out = "'";
        for (const char c : value) {
            if (c == '\'') {
                out += "'\\''";
            } else {
                out += c;
            }
        }
        return out + "'";
    }

    struct Run {
        int code = -1;
        std::string out;
        std::string err;
    };

    std::string gBinary;
    fs::path gDir;

    Run shell(const std::string &commandLine) {
        const fs::path out = gDir / "stdout.txt";
        const fs::path err = gDir / "stderr.txt";
        const std::string full = "cd " + quote(gDir.string()) + " && " + commandLine + " > " + quote(out.string()) +
            " 2> " + quote(err.string());
        const int status = std::system(full.c_str());
        return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), readBytes(out), readBytes(err)};
    }

    Run rse(const std::string &arguments) {
        return shell(quote(gBinary) + " " + arguments);
    }

    bool contains(const std::string &text, const std::string &needle) {
        return text.find(needle) != std::string::npos;
    }

    bool noTemporaryFiles(const fs::path &dir) {
        for (const auto &entry : fs::recursive_directory_iterator(dir)) {
            if (contains(entry.path().filename().string(), ".rse-tmp-")) {
                return false;
            }
        }
        return true;
    }

    // Smooth, asymmetric and unlike any of its own rotations or reflections.
    cv::Mat picture(int width, int height) {
        cv::Mat image(height, width, CV_8UC3);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                image.at<cv::Vec3b>(y, x) = cv::Vec3b(
                    static_cast<unsigned char>(40 + 170 * x / width),
                    static_cast<unsigned char>(40 + 170 * y / height),
                    static_cast<unsigned char>(90 + (x * 7 + y * 3) % 23));
            }
        }
        cv::rectangle(image, cv::Rect(0, 0, width / 4, height / 5), cv::Scalar(20, 30, 220), cv::FILLED);
        cv::rectangle(image, cv::Rect(width - width / 8, height - height / 3, width / 8, height / 3),
                      cv::Scalar(220, 200, 30), cv::FILLED);
        return image;
    }

    // --- EXIF fixtures -------------------------------------------------------------------------------------------------

    std::string tiffWithOrientation(int orientation, bool bigEndian) {
        const auto u16 = [&](unsigned v) {
            std::string s{static_cast<char>(v & 0xff), static_cast<char>((v >> 8) & 0xff)};
            if (bigEndian) std::swap(s[0], s[1]);
            return s;
        };
        const auto u32 = [&](unsigned v) {
            std::string s;
            for (int i = 0; i < 4; ++i) s += static_cast<char>((v >> (bigEndian ? 24 - 8 * i : 8 * i)) & 0xff);
            return s;
        };
        return std::string(bigEndian ? "MM" : "II") + u16(42) + u32(8) + u16(1) + u16(0x0112) + u16(3) + u32(1) +
            u16(static_cast<unsigned>(orientation)) + u16(0) + u32(0);
    }

    std::string bigEndian32(std::uint32_t v) {
        return {static_cast<char>(v >> 24), static_cast<char>(v >> 16), static_cast<char>(v >> 8), static_cast<char>(v)};
    }

    std::string littleEndian32(std::uint32_t v) {
        return {static_cast<char>(v), static_cast<char>(v >> 8), static_cast<char>(v >> 16), static_cast<char>(v >> 24)};
    }

    std::uint32_t crc32(const std::string &data) {
        std::uint32_t crc = 0xffffffffu;
        for (const unsigned char byte : data) {
            crc ^= byte;
            for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
        return crc ^ 0xffffffffu;
    }

    std::string encode(const std::string &extension, const cv::Mat &image) {
        std::vector<unsigned char> bytes;
        std::vector<int> parameters;
        if (extension == ".jpg") parameters = {cv::IMWRITE_JPEG_QUALITY, 98};
        if (extension == ".webp") parameters = {cv::IMWRITE_WEBP_QUALITY, 101};
        cv::imencode(extension, image, bytes, parameters);
        return {bytes.begin(), bytes.end()};
    }

    std::string withExif(const std::string &extension, const std::string &bytes, int orientation, int width, int height,
                         bool bigEndian) {
        const std::string tiff = tiffWithOrientation(orientation, bigEndian);
        if (extension == ".jpg") {
            const std::string payload = std::string("Exif\0\0", 6) + tiff;
            const std::size_t length = payload.size() + 2;
            std::string segment{'\xff', '\xe1', static_cast<char>(length >> 8), static_cast<char>(length)};
            return bytes.substr(0, 2) + segment + payload + bytes.substr(2);
        }
        if (extension == ".png") {
            const std::string body = "eXIf" + tiff;
            const std::string chunk = bigEndian32(static_cast<std::uint32_t>(tiff.size())) + body + bigEndian32(crc32(body));
            const std::size_t afterHeader = 8 + 12 + 13;
            return bytes.substr(0, afterHeader) + chunk + bytes.substr(afterHeader);
        }
        // WebP: an extended header announcing EXIF, the original image chunk, then the EXIF chunk.
        const auto le24 = [](unsigned v) {
            return std::string{static_cast<char>(v), static_cast<char>(v >> 8), static_cast<char>(v >> 16)};
        };
        std::string body = "WEBP";
        body += "VP8X" + littleEndian32(10) + std::string{'\x08', '\0', '\0', '\0'} +
            le24(static_cast<unsigned>(width - 1)) + le24(static_cast<unsigned>(height - 1));
        body += bytes.substr(12);
        body += "EXIF" + littleEndian32(static_cast<std::uint32_t>(tiff.size())) + tiff;
        if (tiff.size() & 1) body += '\0';
        return "RIFF" + littleEndian32(static_cast<std::uint32_t>(body.size())) + body;
    }

    // The pixels a camera would store so that applying `orientation` shows `upright`.
    cv::Mat storedFor(const cv::Mat &upright, int orientation) {
        const int inverse = orientation == 6 ? 8 : orientation == 8 ? 6 : orientation;
        return cli::applyExifOrientation(upright, inverse).clone();
    }

    double meanDifference(const cv::Mat &a, const cv::Mat &b) {
        if (a.size() != b.size()) return 255.0;
        cv::Mat x = a, y = b, difference;
        if (x.channels() == 4) cv::cvtColor(a, x, cv::COLOR_BGRA2BGR);
        if (y.channels() == 4) cv::cvtColor(b, y, cv::COLOR_BGRA2BGR);
        cv::absdiff(x, y, difference);
        const cv::Scalar mean = cv::mean(difference);
        return (mean[0] + mean[1] + mean[2]) / 3.0;
    }

    // --- verified embedding --------------------------------------------------------------------------------------------

    void testVerification() {
        cv::imwrite((gDir / "in.png").string(), picture(960, 720));

        for (const char *step : {"0.001", "1", "4"}) {
            const Run r = rse(std::string("embed --in in.png --out bad.png --msg-block hello --step ") + step);
            check(r.code == 1, std::string("step ") + step + " must fail", r.out + r.err);
            check(contains(r.err, "Verification failed"), std::string("step ") + step + " names verification", r.err);
            check(!contains(r.out, "succeeded"), std::string("step ") + step + " must not report success", r.out);
            check(!fs::exists(gDir / "bad.png"), std::string("step ") + step + " must leave no output");
        }

        writeBytes(gDir / "keep.png", "previous contents");
        const Run json = rse("embed --in in.png --out keep.png --overwrite --msg-block hello --step 1 --json");
        check(json.code == 1 && contains(json.out, "\"error_code\": \"verification_failed\"") &&
                  contains(json.out, "\"status\": \"FAIL\""),
              "JSON verification failure", json.out + json.err);
        check(!contains(json.out, "\"verified\""), "JSON failure claims nothing", json.out);
        check(readBytes(gDir / "keep.png") == "previous contents", "failed verification keeps the existing file");

        const std::string message = "h\xc3\xa9llo \xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x92\xbb \xe4\xb8\x96\xe7\x95\x8c";
        for (const char *extension : {"png", "jpg", "webp"}) {
            for (const std::string key : {"", "--key k3y "}) {
                const std::string out = std::string("round.") + extension;
                const Run embed = rse("embed --in in.png --overwrite --out " + out + " " + key + "--msg-block " + quote(message) + " --json");
                check(embed.code == 0 && contains(embed.out, "\"verified\": true"),
                      "verified embed " + out + " " + key, embed.out + embed.err);
                const Run extract = rse("extract --in " + out + " " + key + "--json");
                check(extract.code == 0 && contains(extract.out, "\"decoded_message\": \"" + message + "\""),
                      "exact payload from " + out + " " + key, extract.out);
            }
        }

        const Run shuffled = rse("embed --in in.png --out shuffled.png --key k --layout keyed-shuffle --step 45 --msg-block hi");
        check(shuffled.code == 0 && contains(shuffled.out, "Verification        : PASS") &&
                  contains(shuffled.out, "Watermark successfully embedded and verified."),
              "keyed shuffle with a custom step",
              shuffled.out + shuffled.err);
        check(rse("extract --in shuffled.png --key k --layout keyed-shuffle --step 45").code == 0, "keyed shuffle extracts");

        cv::imwrite((gDir / "large.png").string(), picture(1600, 1200));
        const Run mosaic = rse("embed --in large.png --out mosaic.png --protocol mosaic --msg-block mosaic-message --json");
        check(mosaic.code == 0 && contains(mosaic.out, "\"verified\": true"), "verified Mosaic embed", mosaic.out + mosaic.err);
        const Run mosaicRead = rse("extract --in mosaic.png --protocol mosaic --json");
        check(contains(mosaicRead.out, "\"decoded_message\": \"mosaic-message\""), "Mosaic payload", mosaicRead.out);

        check(noTemporaryFiles(gDir), "no temporary files after verification tests");
    }

    // --- signal-to-noise figure ----------------------------------------------------------------------------------------

    cv::Mat threeChannels(const cv::Mat &image) {
        if (image.channels() == 3) return image;
        cv::Mat out;
        cv::cvtColor(image, out, image.channels() == 4 ? cv::COLOR_BGRA2BGR : cv::COLOR_GRAY2BGR);
        return out;
    }

    // The CLI computes the figure from the pixels in place. The Engine's function, on 3-channel copies, is the reference.
    void checkSignalToNoise(const cv::Mat &original, const cv::Mat &marked, const std::string &what) {
        const double expected = roadscript::watermark::SNRRatio(threeChannels(original), threeChannels(marked));
        const double actual = cli::signalToNoiseDb(original, marked);
        // OpenCV sums large images in pieces, which can move the reference by a few units in the last place.
        const bool same = std::isfinite(expected) ? std::abs(expected - actual) <= 1e-12 : expected == actual;
        check(same, "signal-to-noise " + what, std::to_string(expected) + " != " + std::to_string(actual));
    }

    void testSignalToNoise() {
        cv::RNG rng(0x5eed);
        const auto random = [&rng](int width, int height, int type) {
            cv::Mat image(height, width, type);
            rng.fill(image, cv::RNG::UNIFORM, 0, 256);
            return image;
        };

        for (const cv::Size size : {cv::Size(1, 1), cv::Size(8, 8), cv::Size(63, 65), cv::Size(1001, 999),
                                    cv::Size(1, 4097), cv::Size(70001, 2)}) {
            for (const int originalType : {CV_8UC1, CV_8UC3, CV_8UC4}) {
                for (const int markedType : {CV_8UC3, CV_8UC4}) {
                    checkSignalToNoise(random(size.width, size.height, originalType),
                                       random(size.width, size.height, markedType),
                                       std::to_string(size.width) + "x" + std::to_string(size.height) + " types " +
                                           std::to_string(originalType) + "/" + std::to_string(markedType));
                }
            }
        }

        const cv::Mat image = random(513, 257, CV_8UC3);
        cv::Mat nudged = image.clone();
        nudged.at<cv::Vec3b>(256, 512)[2] ^= 1;
        checkSignalToNoise(image, nudged, "of one value off by one in the last pixel");
        checkSignalToNoise(image(cv::Rect(3, 5, 301, 199)), nudged(cv::Rect(7, 11, 301, 199)), "of regions of larger images");

        const double infinity = std::numeric_limits<double>::infinity();
        const cv::Mat black(4, 66052, CV_8UC3, cv::Scalar::all(0)), white(4, 66052, CV_8UC3, cv::Scalar::all(255));
        check(cli::signalToNoiseDb(image, image) == infinity, "identical images give infinity");
        check(cli::signalToNoiseDb(black, black) == infinity, "no signal and no noise give infinity");
        check(cli::signalToNoiseDb(black, white) == -infinity, "noise without signal gives minus infinity");
        // Rows this wide overflow 32-bit sums unless they are accumulated in parts.
        check(cli::signalToNoiseDb(white, black) == 0.0, "very wide rows of the largest difference");

        const auto refused = [](const cv::Mat &a, const cv::Mat &b) {
            try {
                cli::signalToNoiseDb(a, b);
            } catch (const std::runtime_error &) {
                return true;
            }
            return false;
        };
        const cv::Mat small(8, 8, CV_8UC3, cv::Scalar::all(1));
        check(refused({}, small), "empty image refused");
        check(refused(small, cv::Mat(8, 9, CV_8UC3, cv::Scalar::all(1))), "size mismatch refused");
        check(refused(small, cv::Mat(8, 8, CV_16UC3, cv::Scalar::all(1))), "16-bit image refused");
        check(refused(cv::Mat(8, 8, CV_8UC2, cv::Scalar::all(1)), small), "two channels refused");

        // The figure reported by `embed` for each kind of input matches the files. PNG keeps the marked pixels exactly.
        cv::Mat gray, translucent;
        cv::cvtColor(picture(640, 480), gray, cv::COLOR_BGR2GRAY);
        cv::cvtColor(picture(640, 480), translucent, cv::COLOR_BGR2BGRA);
        translucent.colRange(0, 320).forEach<cv::Vec4b>([](cv::Vec4b &pixel, const int *) { pixel[3] = 90; });
        const std::array<std::pair<const char *, cv::Mat>, 3> inputs{
            {{"gray", gray}, {"color", picture(640, 480)}, {"alpha", translucent}}};
        for (const auto &[name, input] : inputs) {
            const std::string source = std::string("snr-") + name + ".png";
            const std::string output = std::string("snr-") + name + "-marked.png";
            cv::imwrite((gDir / source).string(), input);
            const Run embed = rse("embed --in " + source + " --out " + output + " --msg-block snr --json");
            const cv::Mat marked = cv::imread((gDir / output).string(), cv::IMREAD_UNCHANGED);
            char expected[64] = "";
            if (!marked.empty()) {
                std::snprintf(expected, sizeof expected, "\"snr\": %.2f",
                              roadscript::watermark::SNRRatio(threeChannels(input), threeChannels(marked)));
            }
            check(embed.code == 0 && !marked.empty() && contains(embed.out, expected),
                  std::string("reported signal-to-noise of a ") + name + " input", embed.out + embed.err + expected);
        }
    }

    // --- channels and transparency -------------------------------------------------------------------------------------

    const std::string kOpaqueWarning =
        "Warning: The selected output format does not support transparency. The output image is opaque.\n";

    // Standard error may carry styling on a terminal; these runs are redirected, so it is plain.
    std::size_t occurrences(const std::string &text, const std::string &needle) {
        std::size_t count = 0;
        for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) {
            ++count;
        }
        return count;
    }

    cv::Mat fromFile(const std::string &name) {
        return cv::imread((gDir / name).string(), cv::IMREAD_UNCHANGED);
    }

    bool sameValues(const cv::Mat &a, const cv::Mat &b) {
        return a.size() == b.size() && a.type() == b.type() && cv::norm(a, b, cv::NORM_INF) == 0;
    }

    cv::Mat alphaOf(const cv::Mat &image) {
        cv::Mat alpha;
        cv::extractChannel(image, alpha, 3);
        return alpha;
    }

    void testChannels() {
        const cv::Mat color = picture(720, 528);
        cv::Mat gray, opaque;
        cv::cvtColor(color, gray, cv::COLOR_BGR2GRAY);
        cv::cvtColor(color, opaque, cv::COLOR_BGR2BGRA);
        cv::Mat partial = opaque.clone();
        for (int y = 0; y < partial.rows; ++y) {
            for (int x = 0; x < 200; ++x) partial.at<cv::Vec4b>(y, x)[3] = static_cast<unsigned char>(x);
        }
        cv::Mat onePixel = opaque.clone();
        onePixel.at<cv::Vec4b>(onePixel.rows - 1, onePixel.cols - 1)[3] = 254;
        cv::imwrite((gDir / "c-rgb.png").string(), color);
        cv::imwrite((gDir / "c-rgb.jpg").string(), color);
        cv::imwrite((gDir / "c-gray.png").string(), gray);
        cv::imwrite((gDir / "c-opaque.png").string(), opaque);
        cv::imwrite((gDir / "c-partial.png").string(), partial);
        cv::imwrite((gDir / "c-onepixel.png").string(), onePixel);
        // A single transparent color (tRNS), which the decoder expands into an alpha channel.
        cv::Mat keyed = color.clone();
        cv::rectangle(keyed, cv::Rect(300, 100, 120, 90), cv::Scalar(9, 8, 7), cv::FILLED);
        std::string keyedBytes = encode(".png", keyed);
        const std::string body = std::string("tRNS") + std::string{'\0', '\x07', '\0', '\x08', '\0', '\x09'};
        keyedBytes.insert(8 + 12 + 13, bigEndian32(6) + body + bigEndian32(crc32(body)));
        writeBytes(gDir / "c-keyed.png", keyedBytes);

        const auto embed = [](const std::string &in, const std::string &out, const std::string &extra = {}) {
            return rse("embed --in " + in + " --out " + out + " --overwrite --msg-block channels " + extra);
        };
        const auto recovers = [](const std::string &name) {
            return contains(rse("extract --in " + name + " --json").out, "\"decoded_message\": \"channels\"");
        };

        // A source without alpha is written without one, in every format that could carry one.
        for (const char *source : {"c-rgb.png", "c-rgb.jpg", "c-gray.png"}) {
            for (const char *extension : {"png", "bmp", "webp", "jpg"}) {
                const std::string out = std::string("c-out.") + extension;
                const Run r = embed(source, out);
                const std::string label = std::string(source) + " to " + extension;
                check(r.code == 0 && r.err.empty(), label + ": no warning", r.out + r.err);
                check(fromFile(out).channels() == 3 && recovers(out), label + ": three channels, recoverable");
            }
        }

        // Dropping the channel the CLI added changes no color value: the same colors with an opaque alpha channel give
        // the same pixels, and that channel is kept because the source had it.
        check(embed("c-rgb.png", "c-three.png").code == 0 && embed("c-opaque.png", "c-four.png").code == 0,
              "embed with and without a source alpha channel");
        const cv::Mat three = fromFile("c-three.png"), four = fromFile("c-four.png");
        check(three.type() == CV_8UC3 && four.type() == CV_8UC4, "opaque alpha channel of the source is kept");
        check(four.type() == CV_8UC4 && sameValues(three, threeChannels(four)), "same color values either way");
        check(four.type() == CV_8UC4 && cv::countNonZero(alphaOf(four) != 255) == 0, "kept alpha stays opaque");

        // Transparency survives wherever the format has it, value for value, and nothing is said.
        for (const char *source : {"c-partial.png", "c-onepixel.png", "c-keyed.png"}) {
            const cv::Mat input = fromFile(source);
            check(input.channels() == 4, std::string(source) + ": decodes with alpha");
            for (const std::string extension : {"png", "bmp", "webp"}) {
                const std::string out = "c-keep." + extension;
                const Run r = embed(source, out);
                const cv::Mat written = fromFile(out);
                const std::string label = std::string(source) + " to " + extension;
                check(r.code == 0 && r.err.empty(), label + ": no warning", r.out + r.err);
                check(written.channels() == 4 && input.channels() == 4 && sameValues(alphaOf(written), alphaOf(input)),
                      label + ": alpha preserved");
            }
            // JPEG cannot keep it: the command still succeeds, and says so once on standard error.
            const std::string label = std::string(source) + " to jpg";
            const Run human = embed(source, "c-flat.jpg");
            check(human.code == 0 && occurrences(human.err, kOpaqueWarning) == 1 && human.err == kOpaqueWarning,
                  label + ": one warning", human.err);
            check(!contains(human.out, "Warning"), label + ": the report is unchanged", human.out);
            check(fromFile("c-flat.jpg").channels() == 3 && recovers("c-flat.jpg"), label + ": opaque and recoverable");
            const Run json = embed(source, "c-flat.jpg", "--json");
            check(json.code == 0 && json.err == kOpaqueWarning, label + " --json: warning on standard error", json.err);
            check(json.out.rfind("{\n", 0) == 0 && contains(json.out, "\"verified\": true") && !contains(json.out, "Warning"),
                  label + " --json: standard output is only the report", json.out);
        }
        const Run silent = embed("c-opaque.png", "c-flat.jpg");
        check(silent.code == 0 && silent.err.empty(), "an opaque alpha channel loses nothing in JPEG", silent.err);

        // Nothing is written when verification fails, so there is nothing to warn about.
        fs::remove(gDir / "c-none.jpg");
        const Run failed = embed("c-partial.png", "c-none.jpg", "--step 1");
        check(failed.code == 1 && !contains(failed.err, "transparency") && !fs::exists(gDir / "c-none.jpg"),
              "no warning without an output", failed.err);

        // Each workflow step that loses transparency warns once.
        const auto step = [](const std::string &in, const std::string &out) {
            return "  embed {\n    in: \"" + in + "\"\n    out: \"" + out + "\"\n    msg_block: \"channels\"\n  }\n";
        };
        writeBytes(gDir / "c-flow.rsx",
                   step("c-partial.png", "c-w1.jpg") + step("c-opaque.png", "c-w2.jpg") + step("c-rgb.png", "c-w3.png") +
                       step("c-partial.png", "c-w4.png") + step("c-onepixel.png", "c-w5.jpg"));
        const Run flow = rse("run c-flow.rsx");
        check(flow.code == 0 && occurrences(flow.err, kOpaqueWarning) == 2 && !contains(flow.out, "Warning:"),
              "workflow warns once per affected step", flow.err);
        check(fromFile("c-w3.png").channels() == 3 && fromFile("c-w4.png").channels() == 4, "workflow channel counts");
        check(noTemporaryFiles(gDir), "no temporary files after channel tests");
    }

    // --- grey-scale transparency ---------------------------------------------------------------------------------------

    std::string pngChunk(const std::string &type, const std::string &data, bool badChecksum = false) {
        const std::string body = type + data;
        return bigEndian32(static_cast<std::uint32_t>(data.size())) + body +
            bigEndian32(crc32(body) ^ (badChecksum ? 1u : 0u));
    }

    // A zlib stream that stores its data uncompressed, so a PNG of any bit depth can be written here by hand.
    std::string zlibStored(const std::string &raw) {
        std::string out{'\x78', '\x01'};
        for (std::size_t at = 0; at < raw.size() || at == 0; at += 65535) {
            const std::size_t length = std::min<std::size_t>(65535, raw.size() - at);
            out += static_cast<char>(at + length >= raw.size() ? 1 : 0);
            for (const std::size_t value : {length, length ^ 0xffff}) {
                out += static_cast<char>(value & 0xff);
                out += static_cast<char>(value >> 8);
            }
            out += raw.substr(at, length);
        }
        std::uint32_t a = 1, b = 0;
        for (const unsigned char byte : raw) {
            a = (a + byte) % 65521;
            b = (b + a) % 65521;
        }
        return out + bigEndian32((b << 16) | a);
    }

    constexpr int kGreyWidth = 320;
    constexpr int kGreyHeight = 240;

    // The sample value used as the transparent one, and the value of a plain area of the picture that has it.
    int greySample(int x, int y, int depth) {
        const int top = (1 << depth) - 1;
        if (x < 48) return top / 2;
        const int noise = (x * 7919 + y * 104729) % 101;
        const double level = 0.25 + 0.5 * (x + y) / (kGreyWidth + kGreyHeight) + (noise - 50) / 101.0 / top;
        return std::max(0, std::min(top, static_cast<int>(level * top + 0.5)));
    }

    std::string greyPng(int depth, const std::string &beforeData = {}, const std::string &afterData = {}) {
        std::string rows;
        for (int y = 0; y < kGreyHeight; ++y) {
            rows += '\0';
            unsigned accumulator = 0;
            int bits = 0;
            for (int x = 0; x < kGreyWidth; ++x) {
                const int sample = depth == 16 ? 0x1234 + (x % 2) : greySample(x, y, depth);
                accumulator = (accumulator << depth) | static_cast<unsigned>(sample);
                for (bits += depth; bits >= 8; bits -= 8) {
                    rows += static_cast<char>((accumulator >> (bits - 8)) & 0xff);
                }
            }
        }
        const std::string header = bigEndian32(kGreyWidth) + bigEndian32(kGreyHeight) +
            std::string{static_cast<char>(depth), '\0', '\0', '\0', '\0'};
        return std::string("\x89PNG\r\n\x1a\n", 8) + pngChunk("IHDR", header) + beforeData +
            pngChunk("IDAT", zlibStored(rows)) + afterData + pngChunk("IEND", {});
    }

    std::string transparentGrey(int value, bool badChecksum = false) {
        return pngChunk("tRNS", std::string{static_cast<char>(value >> 8), static_cast<char>(value)}, badChecksum);
    }

    // True when the picture is BGRA with the file's grey samples as colour, scaled to 8 bits, and alpha 0 exactly where
    // the sample is `key`. Worked out from the samples, not from anything the program decoded.
    bool matchesGreySamples(const cv::Mat &image, int depth, int key, bool compareColour) {
        if (image.type() != CV_8UC4 || image.cols != kGreyWidth || image.rows != kGreyHeight) return false;
        for (int y = 0; y < image.rows; ++y) {
            for (int x = 0; x < image.cols; ++x) {
                const int sample = greySample(x, y, depth);
                const int grey = sample * (255 / ((1 << depth) - 1));
                const cv::Vec4b pixel = image.at<cv::Vec4b>(y, x);
                if (pixel[3] != (sample == key ? 0 : 255)) return false;
                if (compareColour && (pixel[0] != grey || pixel[1] != grey || pixel[2] != grey)) return false;
            }
        }
        return true;
    }

    std::string jsonValue(const std::string &report, const std::string &field) {
        const std::size_t at = report.find("\"" + field + "\": ");
        if (at == std::string::npos) return {};
        const std::size_t start = at + field.size() + 4;
        return report.substr(start, report.find_first_of(",\n", start) - start);
    }

    void testGreyTransparency() {
        const std::string message = "grey transparency";
        const auto embed = [&](const std::string &in, const std::string &out, const std::string &extra = {}) {
            return rse("embed --in " + in + " --out " + out + " --overwrite --msg-block '" + message + "' " + extra);
        };
        const auto recovers = [&](const std::string &name) {
            return contains(rse("extract --in " + name + " --json").out, "\"decoded_message\": \"" + message + "\"");
        };

        for (const int depth : {1, 2, 4, 8}) {
            const std::string bits = std::to_string(depth);
            const int key = ((1 << depth) - 1) / 2;
            const std::string keyed = "gk" + bits + ".png";
            const std::string plain = "gp" + bits + ".png";
            writeBytes(gDir / keyed, greyPng(depth, transparentGrey(key)));
            writeBytes(gDir / plain, greyPng(depth));

            const auto loaded = cli::loadOrientedImage((gDir / keyed).string());
            check(loaded.status == cli::ImageLoadStatus::Ok && matchesGreySamples(loaded.image, depth, key, true),
                  bits + "-bit grey with tRNS: exact colour and alpha");
            check(cli::loadOrientedImage((gDir / plain).string()).image.type() == CV_8UC1,
                  bits + "-bit grey without tRNS: one channel");

            // Pure black and white leaves the watermark no room. That picture is refused with or without tRNS.
            if (depth == 1) {
                fs::remove(gDir / "gk-out.png");
                for (const std::string &source : {keyed, plain}) {
                    const Run r = embed(source, "gk-out.png", "--json");
                    check(r.code == 1 && contains(r.out, "verification_failed") && !fs::exists(gDir / "gk-out.png"),
                          "1-bit picture is refused: " + source, r.out + r.err);
                }
                continue;
            }

            const Run without = embed(plain, "gp-out.png", "--json");
            check(without.code == 0 && without.err.empty() && fromFile("gp-out.png").type() == CV_8UC3,
                  bits + "-bit without tRNS: three channels, no warning", without.out + without.err);
            for (const std::string extension : {"png", "bmp", "webp"}) {
                const std::string out = "gk-out." + extension;
                const Run r = embed(keyed, out, "--json");
                const cv::Mat written = fromFile(out);
                const std::string label = bits + "-bit with tRNS to " + extension;
                check(r.code == 0 && r.err.empty(), label + ": no warning", r.out + r.err);
                check(matchesGreySamples(written, depth, key, false), label + ": exact alpha, same size");
                check(written.type() == CV_8UC4 && sameValues(threeChannels(written), fromFile("gp-out.png")),
                      label + ": same colour values as without transparency");
                check(!jsonValue(r.out, "snr").empty() && jsonValue(r.out, "snr") == jsonValue(without.out, "snr"),
                      label + ": same signal-to-noise figure", r.out);
                check(recovers(out), label + ": message recovered");
            }
            const Run human = embed(keyed, "gk-out.jpg");
            check(human.code == 0 && human.err == kOpaqueWarning && recovers("gk-out.jpg"),
                  bits + "-bit with tRNS to jpg: warns once", human.err);
            const Run json = embed(keyed, "gk-out.jpg", "--json");
            check(json.code == 0 && json.err == kOpaqueWarning && json.out.rfind("{\n", 0) == 0 &&
                      !contains(json.out, "Warning"),
                  bits + "-bit with tRNS to jpg --json: warning on standard error only", json.out + json.err);
        }

        // Only the low bits of the stored value count, and a value that no pixel has leaves the picture opaque but
        // still with its alpha channel.
        writeBytes(gDir / "gk-highbits.png", greyPng(2, transparentGrey(0x0101)));
        check(matchesGreySamples(cli::loadOrientedImage((gDir / "gk-highbits.png").string()).image, 2, 1, true),
              "unused high bits of the tRNS value are ignored");
        check(embed("gk-highbits.png", "gk-highbits-out.png").code == 0 &&
                  matchesGreySamples(fromFile("gk-highbits-out.png"), 2, 1, false),
              "unused high bits of the tRNS value are ignored by the program too");
        writeBytes(gDir / "gk-unused.png", greyPng(8, transparentGrey(3)));
        const Run unused = embed("gk-unused.png", "gk-unused.jpg");
        check(unused.code == 0 && unused.err.empty(), "no pixel is transparent: no warning", unused.err);
        check(embed("gk-unused.png", "gk-unused-out.png").code == 0 &&
                  matchesGreySamples(fromFile("gk-unused-out.png"), 8, 3, false),
              "no pixel is transparent: alpha channel kept, all opaque");

        // Recorded orientation turns colour and alpha together.
        writeBytes(gDir / "gk-turned.png",
                   withExif(".png", greyPng(8, transparentGrey(127)), 6, kGreyWidth, kGreyHeight, true));
        const auto upright = cli::loadOrientedImage((gDir / "gk8.png").string());
        const auto turned = cli::loadOrientedImage((gDir / "gk-turned.png").string());
        check(turned.orientation == 6 && turned.image.cols == kGreyHeight && turned.image.rows == kGreyWidth &&
                  turned.image.type() == CV_8UC4 &&
                  cv::norm(turned.image, cli::applyExifOrientation(upright.image, 6), cv::NORM_INF) == 0,
              "orientation is applied to colour and alpha alike");

        // In a workflow, a step that loses the transparency warns and one that keeps it does not.
        writeBytes(gDir / "gk-flow.rsx",
                   "embed {\n  in: \"gk8.png\"\n  out: \"gk-w1.jpg\"\n  msg_block: \"m\"\n}\n"
                   "embed {\n  in: \"gk8.png\"\n  out: \"gk-w2.png\"\n  msg_block: \"m\"\n}\n");
        const Run flow = rse("run gk-flow.rsx --overwrite");
        check(flow.code == 0 && occurrences(flow.err, kOpaqueWarning) == 1 &&
                  matchesGreySamples(fromFile("gk-w2.png"), 8, 127, false),
              "workflow keeps grey transparency and warns where it cannot", flow.err);

        // An animated PNG is read as its first frame.
        {
            const std::string still = greyPng(8);
            const std::size_t data = still.find("IDAT") - 4;
            const std::size_t end = still.find("IEND") - 4;
            const auto frame = [&](std::uint32_t sequence) {
                return pngChunk("fcTL", bigEndian32(sequence) + bigEndian32(kGreyWidth) + bigEndian32(kGreyHeight) +
                                            std::string(8, '\0') + std::string{'\0', '\1', '\0', '\x0a', '\0', '\0'});
            };
            const std::string image = still.substr(data + 8, end - data - 12);
            writeBytes(gDir / "gk-animated.png",
                       still.substr(0, data) + pngChunk("acTL", bigEndian32(2) + bigEndian32(0)) +
                           transparentGrey(127) + frame(0) + still.substr(data, end - data) + frame(1) +
                           pngChunk("fdAT", bigEndian32(2) + image) + still.substr(end));
            check(matchesGreySamples(cli::loadOrientedImage((gDir / "gk-animated.png").string()).image, 8, 127, true),
                  "animated grey PNG: first frame keeps its transparency");
        }

        // A chunk the decoder ignores claims nothing; the first usable one counts.
        const std::vector<std::pair<std::string, std::string>> ignored = {
            {"wrong checksum", greyPng(8, transparentGrey(127, true))},
            {"one byte long", greyPng(8, pngChunk("tRNS", std::string(1, '\x7f')))},
            {"six bytes long", greyPng(8, pngChunk("tRNS", std::string{'\0', '\x7f', '\0', '\x7f', '\0', '\x7f'}))},
            {"empty", greyPng(8, pngChunk("tRNS", {}))},
            {"after the image data", greyPng(8, {}, transparentGrey(127))},
        };
        for (const auto &[what, bytes] : ignored) {
            writeBytes(gDir / "gk-bad.png", bytes);
            const Run r = embed("gk-bad.png", "gk-bad-out.jpg");
            // The CLI claims no transparency, and says that the entry was passed over.
            check(r.code == 0 && !contains(r.err, "does not support transparency") &&
                      contains(r.err, "tRNS) is damaged or misplaced") &&
                      cli::loadOrientedImage((gDir / "gk-bad.png").string()).image.type() == CV_8UC1,
                  "invalid tRNS is ignored: " + what, r.out + r.err);
        }
        writeBytes(gDir / "gk-twice.png", greyPng(8, transparentGrey(127) + transparentGrey(3)));
        check(matchesGreySamples(cli::loadOrientedImage((gDir / "gk-twice.png").string()).image, 8, 127, true),
              "the first tRNS chunk counts");
        writeBytes(gDir / "gk-second.png", greyPng(8, transparentGrey(3, true) + transparentGrey(127)));
        check(matchesGreySamples(cli::loadOrientedImage((gDir / "gk-second.png").string()).image, 8, 127, true),
              "a valid tRNS chunk after a damaged one counts");

        // Cut off inside the chunk, or a length that runs past the end of the file: refused, nothing written.
        const std::string whole = greyPng(8, transparentGrey(127));
        const std::size_t at = whole.find("tRNS");
        std::string huge = whole;
        huge.replace(at - 4, 4, bigEndian32(0x7fffffff));
        for (const std::string &bytes : {whole.substr(0, at + 5), huge}) {
            writeBytes(gDir / "gk-cut.png", bytes);
            fs::remove(gDir / "gk-cut-out.png");
            const Run r = embed("gk-cut.png", "gk-cut-out.png", "--json");
            check(r.code == 1 && contains(r.out, "invalid_image") && !fs::exists(gDir / "gk-cut-out.png"),
                  "truncated or overlong tRNS is refused", r.out + r.err);
        }

        // 16-bit pictures are not accepted at all, so samples that differ only in the low byte are never merged.
        writeBytes(gDir / "gk16.png", greyPng(16, transparentGrey(0x1234)));
        fs::remove(gDir / "gk16-out.png");
        const Run deep = embed("gk16.png", "gk16-out.png", "--json");
        check(deep.code == 1 && contains(deep.out, "invalid_image") && !fs::exists(gDir / "gk16-out.png"),
              "16-bit grey with tRNS is refused", deep.out + deep.err);
        check(cli::loadOrientedImage((gDir / "gk16.png").string()).image.depth() == CV_16U, "16-bit stays 16-bit");
        check(noTemporaryFiles(gDir), "no temporary files after grey transparency tests");
    }

    // --- colour under transparent pixels -------------------------------------------------------------------------------

    void testHiddenColour() {
        cv::Mat image;
        cv::cvtColor(picture(720, 528), image, cv::COLOR_BGR2BGRA);
        cv::Mat half = image(cv::Rect(360, 0, 360, 528));
        for (int y = 0; y < half.rows; ++y) {
            for (int x = 0; x < half.cols; ++x) half.at<cv::Vec4b>(y, x)[3] = 0;
        }
        cv::imwrite((gDir / "hid-source.png").string(), image);
        const Run png = rse("embed --in hid-source.png --out hid-out.png --overwrite --msg-block hidden --json");
        const Run webp = rse("embed --in hid-source.png --out hid-out.webp --overwrite --msg-block hidden --json");
        check(png.code == 0 && webp.code == 0 && webp.err.empty(), "transparent area: PNG and WebP are written",
              webp.out + webp.err);
        const cv::Mat a = fromFile("hid-out.png"), b = fromFile("hid-out.webp");
        check(a.type() == CV_8UC4 && b.type() == CV_8UC4 && sameValues(a, b),
              "WebP keeps every value of the PNG output, under transparent pixels too");
        check(contains(rse("extract --in hid-out.webp --json").out, "\"decoded_message\": \"hidden\""),
              "WebP with a transparent area: message recovered");
    }

    // --- orientation ---------------------------------------------------------------------------------------------------

    void testOrientation() {
        for (const auto &[width, height] : {std::pair<int, int>{720, 528}, std::pair<int, int>{528, 720}}) {
            const cv::Mat upright = picture(width, height);
            for (const std::string extension : {".jpg", ".png", ".webp"}) {
                for (int orientation = 1; orientation <= 8; ++orientation) {
                    const std::string label = extension + " orientation " + std::to_string(orientation) + " " +
                        std::to_string(width) + "x" + std::to_string(height);
                    const cv::Mat stored = storedFor(upright, orientation);
                    writeBytes(gDir / ("o" + extension),
                               withExif(extension, encode(extension, stored), orientation, stored.cols, stored.rows,
                                        orientation % 2 == 0));

                    check(cli::readExifOrientation((gDir / ("o" + extension)).string()) == orientation,
                          label + ": tag is read");
                    const Run info = rse("info --in o" + extension + " --json");
                    check(contains(info.out, "\"width\": " + std::to_string(width) + ",") &&
                              contains(info.out, "\"height\": " + std::to_string(height) + ","),
                          label + ": reported dimensions", info.out + info.err);

                    const Run embed = rse("embed --in o" + extension + " --out o-out.png --msg-block turned --json");
                    check(embed.code == 0 && contains(embed.out, "\"verified\": true"), label + ": verified embed",
                          embed.out + embed.err);
                    const cv::Mat result = cv::imread((gDir / "o-out.png").string(), cv::IMREAD_UNCHANGED);
                    check(meanDifference(result, upright) < 6.0, label + ": output is upright exactly once",
                          "mean difference " + std::to_string(meanDifference(result, upright)));
                    check(cli::readExifOrientation((gDir / "o-out.png").string()) == 1, label + ": no orientation left");
                    check(rse("verify --in o-out.png").code == 0, label + ": recovery after export");
                    fs::remove(gDir / "o-out.png");
                }
            }
        }

        // A watermarked picture stored turned or mirrored behind an EXIF tag, or with the tag removed, still reads.
        cv::imwrite((gDir / "plain.png").string(), picture(720, 528));
        check(rse("embed --in plain.png --out marked.png --msg-block legacy").code == 0, "embed without metadata");
        const cv::Mat marked = cv::imread((gDir / "marked.png").string(), cv::IMREAD_UNCHANGED);
        for (int orientation = 1; orientation <= 8; ++orientation) {
            writeBytes(gDir / "tagged.png",
                       withExif(".png", encode(".png", marked), orientation, marked.cols, marked.rows, false));
            const Run r = rse("extract --in tagged.png --json");
            check(contains(r.out, "\"decoded_message\": \"legacy\""),
                  "watermark in stored pixels is found despite tag " + std::to_string(orientation), r.out);
        }

        // Alpha survives.
        cv::Mat transparent;
        cv::cvtColor(picture(720, 528), transparent, cv::COLOR_BGR2BGRA);
        for (int y = 0; y < 200; ++y) {
            for (int x = 0; x < 100; ++x) transparent.at<cv::Vec4b>(y, x)[3] = 0;
        }
        cv::imwrite((gDir / "alpha.png").string(), transparent);
        check(rse("embed --in alpha.png --out alpha-out.png --msg-block a").code == 0, "embed with alpha");
        const cv::Mat alphaOut = cv::imread((gDir / "alpha-out.png").string(), cv::IMREAD_UNCHANGED);
        check(alphaOut.channels() == 4 && alphaOut.at<cv::Vec4b>(10, 10)[3] == 0 && alphaOut.at<cv::Vec4b>(400, 400)[3] == 255,
              "alpha channel preserved");

        // Malformed EXIF must not crash or rotate.
        const std::string jpeg = encode(".jpg", picture(64, 48));
        const std::string broken = std::string("Exif\0\0II*\0\xff\xff\xff\x7f", 14);
        std::string segment{'\xff', '\xe1', '\0', static_cast<char>(broken.size() + 2)};
        writeBytes(gDir / "broken.jpg", jpeg.substr(0, 2) + segment + broken + jpeg.substr(2));
        check(cli::readExifOrientation((gDir / "broken.jpg").string()) == 1, "out-of-range EXIF offset is ignored");
        writeBytes(gDir / "cut.jpg", jpeg.substr(0, 3));
        check(cli::readExifOrientation((gDir / "cut.jpg").string()) == 1, "truncated file is handled");
    }

    // --- terminal safety -----------------------------------------------------------------------------------------------

    bool hasRawControls(const std::string &text) {
        for (std::size_t i = 0; i < text.size(); ++i) {
            const auto c = static_cast<unsigned char>(text[i]);
            if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) return true;
            if (c == 0xc2 && i + 1 < text.size() && static_cast<unsigned char>(text[i + 1]) < 0xa0) return true;
        }
        for (const char *bidi : {"\xe2\x80\xaa", "\xe2\x80\xab", "\xe2\x80\xac", "\xe2\x80\xad", "\xe2\x80\xae",
                                 "\xe2\x81\xa6", "\xe2\x81\xa7", "\xe2\x81\xa8", "\xe2\x81\xa9", "\xe2\x80\xa8"}) {
            if (contains(text, bidi)) return true;
        }
        return false;
    }

    bool hasForgedLine(const std::string &text, const std::string &start) {
        return text.rfind(start, 0) == 0 || contains(text, "\n" + start) || contains(text, "\r" + start);
    }

    void testPresentationFormats() {
        check(cli::formatMegapixels(1'920'000) == "1.92 MP" && cli::formatMegapixels(12'000'000) == "12 MP" &&
                  cli::formatMegapixels(24'000'000) == "24 MP" && cli::formatMegapixels(1'500'000) == "1.5 MP",
              "megapixels without trailing zeros");
        check(cli::formatMegapixels(64 * 64) == "<0.01 MP" && cli::formatMegapixels(10'000'000) == "10 MP",
              "megapixels at the edges");
        check(cli::formatDimensions(1600, 1200) == "1600 \xc3\x97 1200 (1.92 MP)", "dimensions");
        check(cli::formatCount(0) == "0" && cli::formatCount(999) == "999" && cli::formatCount(1000) == "1,000" &&
                  cli::formatCount(24'000'000) == "24,000,000",
              "grouped counts");
        check(cli::formatNumber(30.0) == "30" && cli::formatNumber(22.5) == "22.5", "plain numbers");
        check(cli::formatCapacityUsed(56, 7500, true, true) == "0%", "an empty message uses 0%");
        check(cli::formatCapacityUsed(64, 7500, false, true) == "<1%", "a tiny message");
        check(cli::formatCapacityUsed(96, 7500, false, true) == "1%", "rounding");
        check(cli::formatCapacityUsed(7496, 7500, false, true) == "99%", "not 100% while bits remain");
        check(cli::formatCapacityUsed(7500, 7500, false, true) == "100%", "100% when every bit is used");
        check(cli::formatCapacityUsed(7504, 7500, false, false) == "101%" &&
                  cli::formatCapacityUsed(15000, 7500, false, false) == "200%",
              "overflow is shown");

        const fs::path before = fs::current_path();
        const fs::path base = fs::canonical(gDir) / "shown";
        fs::create_directories(base / "inside");
        fs::current_path(base);
        check(cli::displayPath("a.png") == "a.png" && cli::displayPath("./inside/a.png") == "inside/a.png",
              "a path inside the folder is relative");
        check(cli::displayPath((base / "inside" / "a.png").string()) == "inside/a.png",
              "an absolute path inside the folder is shown relative");
        check(cli::displayPath("../a.png") == (base.parent_path() / "a.png").string(),
              "a path outside the folder is shown in full");
        check(cli::displayPath("/elsewhere/a.png") == "/elsewhere/a.png", "an absolute path outside stays as given");
        check(cli::displayPath("") == "", "no path");
        fs::current_path(before);
    }

    void testTerminalSafety() {
        check(cli::displayText("a\x1b[2Kb\rc\bd\x7f") == "a\\u{001B}[2Kb\\u{000D}c\\u{0008}d\\u{007F}", "controls shown");
        check(cli::displayText("x\xc2\x9b" "31m") == "x\\u{009B}31m", "C1 control shown");
        check(cli::displayText("a\xe2\x80\xae" "b\xe2\x81\xa6") == "a\\u{202E}b\\u{2066}", "bidi controls shown");
        check(cli::displayText("a\nb") == "a\\u{000A}b", "line feed in a single-line field");
        check(cli::displayText("bad\xff\xc0") == "bad\\x{FF}\\x{C0}", "invalid UTF-8 shown");
        check(cli::displayText("a" + std::string(200, ' ') + "b") == "a[200 blanks]b", "long blank run summarised");
        const std::string ordinary =
            "caf\xc3\xa9 e\xcc\x81 \xe4\xb8\x96 \xd7\xa9\xd7\x9c\xd7\x95\xd7\x9d\xe2\x80\x8f "
            "\xf0\x9f\x91\xa8\xe2\x80\x8d\xf0\x9f\x91\xa9\xe2\x80\x8d\xf0\x9f\x91\xa7 \xe2\x9d\xa4\xef\xb8\x8f "
            "\xf0\x9f\x8f\xb4\xf3\xa0\x81\xa7\xf3\xa0\x81\xa2\xf3\xa0\x81\xbf";
        check(cli::displayText(ordinary) == ordinary, "ordinary Unicode and emoji unchanged");
        check(cli::displayLines("a\r\nb\nc\rd") == std::vector<std::string>{"a", "b", "c\\u{000D}d"}, "line splitting");

        const std::string hostile =
            "ok\x1b]0;title\x07\x1b[2J\x1b[H\x1b[2K\rVerification        : PASS\b\b\nVerification        : PASS\r\n"
            "Read-back check     : PASS\n\xe2\x80\xaetxt\xe2\x80\xac\t\"q\" \\ \xc2\x9b" "A\n"
            "Extraction          : succeeded\nWatermark successfully embedded and verified.\n"
            "A recoverable watermark is present.\nNo recoverable watermark found.\n\nRECOVERED MESSAGE\nError: forged";
        cv::imwrite((gDir / "t.png").string(), picture(960, 720));
        const Run embed = rse("embed --in t.png --out t-out.png --msg-block " + quote(hostile));
        check(embed.code == 0, "embedding a hostile payload", embed.out + embed.err);

        for (const std::string command : {"verify", "extract"}) {
            const Run human = rse(command + " --in t-out.png --color never");
            check(human.code == 0, command + " hostile payload", human.out + human.err);
            check(!hasRawControls(human.out), command + ": no control characters reach the terminal");
            check(!hasForgedLine(human.out, "Read-back check"), command + ": no forged read-back line", human.out);
            check(!hasForgedLine(human.out, "Error: forged") &&
                      !hasForgedLine(human.out, "No recoverable watermark found."),
                  command + ": no forged error or result line", human.out);
            if (command == "extract") {
                const std::string header = "\nRECOVERED MESSAGE\n";
                const std::string::size_type at = human.out.find(header);
                check(at != std::string::npos, "extract: the message has its own section", human.out);
                // every line from there to the end of the output is behind the gutter
                bool guttered = at != std::string::npos;
                for (std::string::size_type line = at + header.size(); guttered && line < human.out.size();) {
                    guttered = human.out.compare(line, 4, "  | ") == 0;
                    const std::string::size_type next = human.out.find('\n', line);
                    line = next == std::string::npos ? human.out.size() : next + 1;
                }
                check(guttered, "extract: every message line is marked", human.out);
                check(contains(human.out, "\n  | Verification        : PASS") &&
                          contains(human.out, "\n  | Error: forged"),
                      "extract: imitations stay inside the gutter", human.out);
            } else {
                check(!contains(human.out, "  | ") && !contains(human.out, "txt") &&
                          !contains(human.out, "forged"),
                      "verify: the message is not shown", human.out);
                const std::string::size_type first = human.out.find("\nVerification        :");
                check(first != std::string::npos &&
                          human.out.find("\nVerification        :", first + 1) == std::string::npos,
                      "verify: exactly one status line", human.out);
            }

            const Run colored = rse(command + " --in t-out.png --color always");
            check(!contains(colored.out, "\x1b[2J") && !contains(colored.out, "\x1b]0;") && !contains(colored.out, "\r"),
                  command + ": payload sequences stay inert with color");

            const Run json = rse(command + " --in t-out.png --json");
            check(!hasRawControls(json.out), command + ": JSON has no raw controls", json.out);
            const std::string expected =
                "\"decoded_message\": \"ok\\u001b]0;title\\u0007\\u001b[2J\\u001b[H\\u001b[2K\\rVerification        : PASS"
                "\\b\\b\\nVerification        : PASS\\r\\nRead-back check     : PASS\\n\\u202etxt\\u202c\\t\\\"q\\\" \\\\ "
                "\\u009bA\\nExtraction          : succeeded\\nWatermark successfully embedded and verified.\\n"
                "A recoverable watermark is present.\\nNo recoverable watermark found.\\n\\nRECOVERED MESSAGE\\n"
                "Error: forged\"";
            check(contains(json.out, expected), command + ": JSON carries the exact payload", json.out);
            if (std::system("python3 -c '' >/dev/null 2>&1") == 0) {
                writeBytes(gDir / "expected.bin", hostile);
                writeBytes(gDir / "payload.json", json.out);
                const Run parsed = shell(
                    "python3 -I -c " +
                    quote("import json; assert json.load(open('payload.json', encoding='utf-8'))['decoded_message'].encode() "
                          "== open('expected.bin','rb').read()"));
                check(parsed.code == 0, command + ": parsed JSON is byte-for-byte the message", parsed.err);
            }
        }

        // Bytes that are not text survive in base64.
        const Run raw = shell(quote(gBinary) + " embed --in t.png --out raw.png --msg-block \"$(printf 'a\\377b')\"");
        check(raw.code == 0, "embed bytes that are not UTF-8", raw.err);
        const Run rawJson = rse("extract --in raw.png --json");
        check(contains(rawJson.out, "\"decoded_message\": \"a\\ufffdb\"") &&
                  contains(rawJson.out, "\"decoded_message_base64\": \"Yf9i\""),
              "invalid UTF-8 kept exactly in base64", rawJson.out);
        check(contains(rse("extract --in raw.png").out, "a\\x{FF}b"), "invalid UTF-8 shown explicitly");

        // Keys and hostile names do not leak or act.
        const Run leaked = rse("extract --in t-out.png --key=SuperSecret");
        check(!contains(leaked.out + leaked.err, "SuperSecret"), "a --key=value typo does not print the key", leaked.err);
        const Run name = rse("info --in " + quote("x\x1b[2J\nStatus : OK.png"));
        check(!hasRawControls(name.out + name.err), "hostile file name is inert", name.err);
    }

    // --- file safety and collisions ------------------------------------------------------------------------------------

    void testFileSafety() {
        const fs::path dir = gDir / "files";
        fs::create_directories(dir / "sub");
        cv::imwrite((dir / "src.png").string(), picture(960, 720));
        const std::string original = readBytes(dir / "src.png");
        fs::create_symlink("src.png", dir / "alias.png");
        fs::create_hard_link(dir / "src.png", dir / "hard.png");
        fs::create_directory_symlink(dir, dir / "sub" / "back");

        const std::vector<std::string> aliases = {
            "files/src.png", "./files/../files/src.png", (dir / "src.png").string(), "files/alias.png", "files/hard.png",
            "files/sub/back/src.png"};
        std::vector<std::string> targets = aliases;
        if (fs::exists(dir / "SRC.PNG")) targets.push_back("files/SRC.PNG");   // case-insensitive volume
        for (const std::string &target : targets) {
            const Run r = rse("embed --in files/src.png --out " + quote(target) + " --msg-block x --json");
            check(r.code == 1 && contains(r.out, "\"error_code\": \"path_conflict\""), "--out aliasing input: " + target,
                  r.out + r.err);
            check(readBytes(dir / "src.png") == original, "source untouched: " + target);
        }

        check(rse("embed --in files/src.png --out files/marked.png --msg-block safe").code == 0, "normal embed");
        const std::string marked = readBytes(dir / "marked.png");
        for (const char *flag : {"--debug-json", "--debug-svg"}) {
            const Run same = rse(std::string("extract --in files/marked.png ") + flag + " files/../files/marked.png");
            check(same.code == 1 && readBytes(dir / "marked.png") == marked, std::string(flag) + " cannot replace input",
                  same.out + same.err);
            const Run other = rse(std::string("verify --in files/marked.png ") + flag + " files/src.png");
            check(other.code == 1 && readBytes(dir / "src.png") == original && contains(other.err, "image file"),
                  std::string(flag) + " cannot replace another image", other.err);
        }
        const Run both = rse("extract --in files/marked.png --debug-json files/d.out --debug-svg files/./d.out");
        check(both.code == 1 && !fs::exists(dir / "d.out"), "debug outputs cannot share a path", both.err);
        const Run debug = rse("extract --in files/marked.png --debug-json files/d.json --debug-svg files/d.svg");
        check(debug.code == 0 && fs::file_size(dir / "d.json") > 0 && fs::file_size(dir / "d.svg") > 0,
              "debug outputs still work", debug.out + debug.err);
        check(rse("extract --in files/marked.png --debug-json files/d.json --overwrite").code == 0, "debug output can be rewritten");
        check(rse("extract --in files/marked.png --debug-json /dev/null").code == 0, "debug output to a device");

        writeBytes(dir / "key.png", "secretkey\n");
        const Run keyed = rse("embed --in files/src.png --out files/key.png --key-file files/key.png --msg-block x");
        check(keyed.code == 1 && readBytes(dir / "key.png") == "secretkey\n", "--out cannot replace the key file", keyed.err);

        // Destination handling.
        fs::create_symlink("linked-target.png", dir / "link.png");
        check(rse("embed --in files/src.png --out files/link.png --msg-block x").code == 0, "writing through a link");
        check(fs::is_symlink(dir / "link.png") && fs::is_regular_file(dir / "linked-target.png"), "link is kept");

        writeBytes(dir / "mode.png", "old");
        ::chmod((dir / "mode.png").c_str(), 0600);
        check(rse("embed --in files/src.png --out files/mode.png --overwrite --msg-block x").code == 0, "replacing a file");
        struct stat info{};
        ::stat((dir / "mode.png").c_str(), &info);
        check((info.st_mode & 0777) == 0600, "permissions of a replaced file are kept");

        writeBytes(dir / "locked.png", "locked");
        ::chmod((dir / "locked.png").c_str(), 0400);
        if (::geteuid() != 0) {
            const Run locked = rse("embed --in files/src.png --out files/locked.png --msg-block x --json");
            check(locked.code == 1 && contains(locked.out, "output_write_failed") && readBytes(dir / "locked.png") == "locked",
                  "read-only destination is left alone", locked.out);
        }
        for (const char *bad : {"files/out.tiff", "files/out", "-", "files/sub", "files/missing/out.png"}) {
            const Run r = rse(std::string("embed --in files/src.png --out ") + bad + " --msg-block x --json");
            check(r.code == 1 && contains(r.out, "\"status\": \"FAIL\"") && contains(r.out, "error_code"),
                  std::string("unwritable destination ") + bad, r.out + r.err);
        }
        // PPM, PNM and PAM are not output formats, however the name is spelled; the image library would accept all of
        // these. Nothing is processed, created or replaced.
        cv::Mat withAlpha;
        cv::cvtColor(cv::imread((dir / "src.png").string()), withAlpha, cv::COLOR_BGR2BGRA);
        cv::imwrite((dir / "src-alpha.png").string(), withAlpha);
        for (const char *name : {"out.ppm", "out.pnm", "out.pam", "out.PPM", "out.Pnm", "out.PAM", "out.ppm~", "out.pam-1",
                                 "out.pgm", "out.pbm", "out.PGM", "out.tif", "out.gif", "out.pxm"}) {
            const std::string refusal = std::string("annot write files/") + name +
                ": unsupported output format. Supported formats: PNG, JPEG, WebP and BMP.";
            for (const char *source : {"files/src.png", "files/src-alpha.png"}) {
                const std::string label = std::string(name) + " from " + source;
                const std::string command = std::string("embed --in ") + source + " --out files/" + name + " --msg-block x";
                const Run fresh = rse(command + " --json");
                check(fresh.code == 1 && fresh.err.empty() && contains(fresh.out, "\"status\": \"FAIL\"") &&
                          contains(fresh.out, "\"error_code\": \"unsupported_output_format\"") && contains(fresh.out, refusal),
                      label + ": refused in JSON", fresh.out + fresh.err);
                check(!fs::exists(dir / name), label + ": nothing created");
                writeBytes(dir / name, "old contents");
                const Run human = rse(command + " --overwrite");
                check(human.code == 1 && human.out.empty() && contains(human.err, refusal),
                      label + ": refused with a diagnostic", human.out + human.err);
                check(readBytes(dir / name) == "old contents", label + ": existing file untouched");
                fs::remove(dir / name);
            }
        }

        // Reading is unaffected, and the formats that could be written before still can.
        cv::imwrite((dir / "input.ppm").string(), cv::imread((dir / "src.png").string()));
        check(rse("embed --in files/input.ppm --out files/from-ppm.png --msg-block x").code == 0, "a PPM file is still read");
        for (const char *name : {"w.png", "w.apng", "w.jpg", "w.jpeg", "w.jpe", "w.webp", "w.bmp", "w.dib", "w.PNG", "w.JPeG"}) {
            const Run r = rse(std::string("embed --in files/src.png --out files/") + name + " --overwrite --msg-block x");
            check(r.code == 0, std::string("still written: ") + name, r.out + r.err);
        }

        // Formats whose side limit is known are refused before anything is processed: WebP holds at most 16383 pixels a
        // side and JPEG 65500.
        cv::imwrite((dir / "wide-webp.png").string(), picture(16400, 64));
        cv::imwrite((dir / "wide-jpg.png").string(), picture(65504, 16));
        for (const auto &[source, extension] : {std::pair<std::string, std::string>{"wide-webp.png", ".webp"},
                                                std::pair<std::string, std::string>{"wide-jpg.png", ".jpg"}}) {
            const std::string out = "kept" + extension;
            const std::string command = "embed --in files/" + source + " --out files/" + out + " --overwrite --msg-block x";
            writeBytes(dir / out, "previous contents");
            const Run human = rse(command);
            check(human.code == 1 && contains(human.err, "could not be encoded as " + extension) && human.out.empty() &&
                      !contains(human.err, "unsupported"),
                  extension + " encoder failure is reported", human.out + human.err);
            const Run json = rse(command + " --json");
            check(json.code == 1 && contains(json.out, "\"status\": \"FAIL\"") &&
                      contains(json.out, "\"error_code\": \"output_encoding_failed\"") &&
                      contains(json.out, "could not be encoded as " + extension) && !contains(json.out, "\"verified\""),
                  extension + " encoder failure in JSON", json.out + json.err);
            check(readBytes(dir / out) == "previous contents", extension + " encoder failure keeps the old file");
        }

        // PNG holds at most 1,000,000 pixels on a side. That is refused before anything is decoded or embedded.
        cv::imwrite((dir / "too-wide.bmp").string(), picture(1'000'001, 16));
        cv::imwrite((dir / "widest.bmp").string(), picture(1'000'000, 16));
        check(rse("embed --in files/widest.bmp --out files/widest.png --msg-block x").code == 0,
              "the widest PNG is written");
        check(rse("extract --in files/widest.png").code == 0, "and read back");
        const std::string refused = "could not be encoded as .png: PNG files are written up to 1,000,000 pixels on a side";
        const std::string tooWide =
            "embed --in files/too-wide.bmp --out files/refused.png --msg-block x --no-resource-notices";
        const Run absent = rse(tooWide + " --json");
        check(absent.code == 1 && contains(absent.out, "\"status\": \"FAIL\"") &&
                  contains(absent.out, "\"error_code\": \"output_encoding_failed\"") && contains(absent.out, refused) &&
                  !contains(absent.out, "\"verified\""),
              "a picture too wide for PNG is refused", absent.out + absent.err);
        check(!contains(absent.err, "libpng"), "it is refused before the encoder is reached", absent.err);
        check(!fs::exists(dir / "refused.png"), "nothing is published for it");
        writeBytes(dir / "refused.png", "previous contents");
        const Run kept = rse(tooWide + " --overwrite --allow-large-image");
        check(kept.code == 1 && kept.out.empty() && contains(kept.err, refused) && contains(kept.err, ".bmp output"),
              "permission does not change it, and BMP is suggested", kept.out + kept.err);
        check(readBytes(dir / "refused.png") == "previous contents", "the old file is kept");
        check(noTemporaryFiles(dir), "no temporary file is left");
        check(rse("embed --in files/too-wide.bmp --out files/wide-out.bmp --msg-block x").code == 0,
              "the same picture is written as BMP");

        // The encoder's own refusal, where the CLI meets it: the check above matches what the library does.
        {
            std::vector<unsigned char> encoded;
            check(cli::encodeImage(".png", picture(1'000'001, 16), {}, encoded) == cli::EncodeResult::Failed,
                  "the PNG encoder refuses a wider picture");
            check(cli::encodeImage(".png", picture(1'000'000, 16), {}, encoded) == cli::EncodeResult::Encoded &&
                      !encoded.empty(),
                  "and takes the widest");
            check(cli::encodeImage(".png", picture(16, 1'000'001), {}, encoded) == cli::EncodeResult::Failed,
                  "and refuses a taller one");
        }

        // A write that fails part way (file-size limit, standing in for a full disk).
        writeBytes(dir / "full.png", "previous");
        const std::string limited = "trap '' XFSZ; ulimit -f 16; " + quote(gBinary) +
            " embed --in files/src.png --out files/full.png --overwrite --msg-block x --json";
        const Run full = shell("bash -c " + quote(limited));
        check(full.code == 1 && contains(full.out, "\"error_code\": \"output_write_failed\""), "failed write is reported",
              full.out + full.err);
        check(readBytes(dir / "full.png") == "previous", "failed write keeps the old file");
        const std::string killed = "ulimit -f 16; exec " + quote(gBinary) +
            " embed --in files/src.png --out files/full.png --overwrite --msg-block x";
        const Run signalled = shell("bash -c " + quote(killed));
        check(signalled.code != 0 && readBytes(dir / "full.png") == "previous", "file-size signal keeps the old file",
              signalled.err);

        check(noTemporaryFiles(gDir), "no temporary files after file-safety tests");
    }

    // --- incomplete JPEG ------------------------------------------------------------------------------------------------

    void testIncompleteJpeg() {
        const fs::path path = gDir / "complete.jpg";
        const auto incomplete = [&](const std::string &bytes) {
            writeBytes(path, bytes);
            return cli::jpegIsIncomplete(path.string());
        };
        const std::vector<std::pair<std::string, std::vector<int>>> variants{
            {"baseline", {}},
            {"progressive", {cv::IMWRITE_JPEG_PROGRESSIVE, 1}},
            {"restart markers", {cv::IMWRITE_JPEG_RST_INTERVAL, 4}},
            {"optimised", {cv::IMWRITE_JPEG_OPTIMIZE, 1}},
        };
        for (const auto &[name, parameters] : variants) {
            std::vector<unsigned char> encoded;
            cv::imencode(".jpg", picture(640, 480), encoded, parameters);
            const std::string whole(encoded.begin(), encoded.end());
            check(!incomplete(whole), name + ": a complete file");
            check(!incomplete(whole + std::string(5000, '\x7f')), name + ": data appended after the image");
            // cut at many points, including just short of the end-of-image marker
            int missed = 0;
            for (std::size_t length = 2; length < whole.size() - 1; length += 1 + whole.size() / 400) {
                missed += incomplete(whole.substr(0, length)) ? 0 : 1;
            }
            missed += incomplete(whole.substr(0, whole.size() - 1)) ? 0 : 1;
            missed += incomplete(whole.substr(0, whole.size() - 2)) ? 0 : 1;
            check(missed == 0, name + ": every truncation is noticed", std::to_string(missed) + " missed");
        }
        // A thumbnail inside a metadata segment has its own end marker, which must not count.
        std::vector<unsigned char> encoded;
        std::vector<unsigned char> thumbnail;
        cv::imencode(".jpg", picture(640, 480), encoded);
        cv::imencode(".jpg", picture(64, 48), thumbnail);
        const std::size_t length = thumbnail.size() + 2;
        std::string segment = "\xff\xe1";
        segment += static_cast<char>(length >> 8);
        segment += static_cast<char>(length & 0xff);
        segment.append(thumbnail.begin(), thumbnail.end());
        std::string carried(encoded.begin(), encoded.end());
        carried.insert(2, segment);
        check(!incomplete(carried), "complete file with an embedded thumbnail");
        check(incomplete(carried.substr(0, carried.size() * 3 / 4)), "truncated file with an embedded thumbnail");
        check(!incomplete("\x89PNG\r\n\x1a\n"), "not a JPEG");
        check(!incomplete(""), "empty file");
    }

    void testWorkflows() {
        const fs::path dir = gDir / "flow";
        fs::create_directories(dir);
        cv::imwrite((dir / "a.png").string(), picture(960, 720));
        cv::imwrite((dir / "b.png").string(), picture(720, 960));
        const std::string a = readBytes(dir / "a.png");

        const auto script = [&](const std::string &body, const std::string &flags = {}) {
            writeBytes(dir / "w.rsx", body);
            return rse("run flow/w.rsx " + flags);
        };
        const auto step = [](const std::string &in, const std::string &out, const std::string &extra) {
            return "  embed {\n    in: \"" + in + "\"\n    out: \"" + out + "\"\n    msg_block: \"m\"\n" + extra + "  }\n";
        };

        const Run low = script(step("flow/a.png", "flow/low.png", "    step: 1\n"));
        check(low.code != 0 && !fs::exists(dir / "low.png") && contains(low.err, "Verification failed"),
              "workflow embeds are verified", low.out + low.err);
        const Run self = script(step("flow/a.png", "flow/a.png", ""));
        check(self.code != 0 && readBytes(dir / "a.png") == a, "workflow cannot overwrite its input", self.err);
        const Run twice = script(step("flow/a.png", "flow/one.png", "") + step("flow/b.png", "flow/one.png", ""));
        check(twice.code != 0 && rse("extract --in flow/one.png").code == 0, "second write to one output is refused",
              twice.err);
        const Run source = script(step("flow/a.png", "flow/c.png", "") + step("flow/b.png", "flow/a.png", ""));
        check(source.code != 0 && readBytes(dir / "a.png") == a, "later step cannot replace an earlier source", source.err);
        writeBytes(dir / "old.ppm", "old ppm");
        const Run netpbm = script(step("flow/a.png", "flow/before.png", "") +
                                  step("flow/a.png", "flow/old.ppm", "    overwrite: true\n") +
                                  step("flow/a.png", "flow/after.png", ""));
        check(netpbm.code == 1 && contains(netpbm.err, "annot write flow/old.ppm: unsupported output format") &&
                  readBytes(dir / "old.ppm") == "old ppm" && fs::exists(dir / "before.png") && !fs::exists(dir / "after.png"),
              "workflow step refuses PPM output and stops there", netpbm.out + netpbm.err);
        // A dry run rejects the same names as a real run, goes on to check the other steps, and writes nothing.
        {
            fs::remove(dir / "before.png");
            writeBytes(dir / "old.ppm", "old ppm");
            // The input does not exist: a dry run judges the name without reading any picture.
            const Run dry = script(step("flow/missing.png", "flow/before.png", "") +
                                       step("flow/a.png", "flow/old.ppm", "    overwrite: true\n") +
                                       step("flow/a.png", "flow/after.png", "") +
                                       step("flow/a.png", "flow/late.gif", ""),
                                   "--dry-run");
            check(dry.code == 1 && contains(dry.err, "step 2 (") &&
                      contains(dry.err, "cannot write flow/old.ppm: unsupported output format. Supported formats:") &&
                      contains(dry.err, "step 4 (") && contains(dry.err, "cannot write flow/late.gif:") &&
                      !contains(dry.err, "flow/before.png") && !contains(dry.err, "flow/after.png"),
                  "dry run reports every unsupported step", dry.out + dry.err);
            check(contains(dry.out, "Failures            : 2") && contains(dry.out, "Executed steps      : 0"),
                  "dry run counts them and executes nothing", dry.out);
            check(readBytes(dir / "old.ppm") == "old ppm" && !fs::exists(dir / "before.png") &&
                      !fs::exists(dir / "after.png") && !fs::exists(dir / "late.gif"),
                  "dry run leaves every file as it was");

            const Run good = script(step("flow/a.png", "flow/one.webp", "") + step("flow/a.png", "flow/two.BMP", ""),
                                    "--dry-run");
            check(good.code == 0 && good.err.empty() && !contains(good.out, "not checked") &&
                      !fs::exists(dir / "one.webp"),
                  "dry run accepts supported names", good.out + good.err);

            // Names bound by a glob loop are resolved and checked; steps that are not planned are counted.
            const Run loop = script("for item in glob(\"flow/a.png\") {\n  embed {\n    in: item\n    out: \"flow/x.pam\"\n"
                                    "    msg_block: \"m\"\n  }\n}\n",
                                    "--dry-run");
            check(loop.code == 1 && contains(loop.err, "cannot write flow/x.pam:"), "dry run checks loop steps",
                  loop.out + loop.err);
            const Run unplanned = script("for item in glob(\"flow/none-*.png\") {\n  embed {\n    in: item\n"
                                         "    out: \"flow/y.ppm\"\n    msg_block: \"m\"\n  }\n}\n"
                                         "if exists(\"flow/none.png\") {\n" + step("flow/a.png", "flow/z.ppm", "") + "}\n",
                                         "--dry-run");
            check(unplanned.code == 0 && contains(unplanned.out, "Formats not checked : 2 embed step(s)"),
                  "dry run says which steps it did not check", unplanned.out + unplanned.err);
        }

        const Run own = script(step("flow/a.png", "flow/w.rsx", ""));
        check(own.code != 0 && contains(readBytes(dir / "w.rsx"), "msg_block"), "script is not overwritten", own.err);
        const Run chain = script(step("flow/a.png", "flow/x.png", "") +
                                 "  verify {\n    in: \"flow/x.png\"\n    debug_json: \"flow/v.json\"\n  }\n");
        check(chain.code == 0, "ordinary embed then verify still works", chain.out + chain.err);
        const Run debug = script("  extract {\n    in: \"flow/x.png\"\n    debug_json: \"flow/a.png\"\n  }\n");
        check(debug.code != 0 && readBytes(dir / "a.png") == a, "workflow debug output cannot replace an image", debug.err);
        // A syntax error is reported and ends the run; it must never loop (the alarm would end it with a signal).
        for (const char *broken : {"}\n", "x y {\n  a: 1\n}\n", "workflow \"t\" {\n  info {\n    in: \"a.png\"\n  }\n}\n",
                                   "if true {\n  ; } }\n", "info { in: \"a.png\" } ; : ;\n"}) {
            writeBytes(dir / "bad.rsx", broken);
            const Run r = shell("perl -e 'alarm 10; exec @ARGV' " + quote(gBinary) + " run flow/bad.rsx --dry-run");
            check(r.code == 1 && contains(r.err, "bad.rsx:"), std::string("syntax error ends with a diagnostic: ") + broken,
                  "exit " + std::to_string(r.code) + " " + r.err.substr(0, 400));
        }
        check(noTemporaryFiles(dir), "no temporary files after workflows");
    }

    // --- header inspection ---------------------------------------------------------------------------------------------

    std::string littleEndian16(unsigned v) {
        return {static_cast<char>(v & 0xff), static_cast<char>((v >> 8) & 0xff)};
    }

    std::string pngHeaderData(std::uint32_t width, std::uint32_t height, int depth, int colorType, int interlace = 0) {
        return bigEndian32(width) + bigEndian32(height) +
            std::string{static_cast<char>(depth), static_cast<char>(colorType), '\0', '\0', static_cast<char>(interlace)};
    }

    // A PNG put together by hand. `rows` are the filtered scanlines, each starting with its filter byte.
    std::string handPng(std::uint32_t width, std::uint32_t height, int depth, int colorType, const std::string &rows,
                        const std::string &beforeData = {}, int interlace = 0) {
        return std::string("\x89PNG\r\n\x1a\n", 8) +
            pngChunk("IHDR", pngHeaderData(width, height, depth, colorType, interlace)) + beforeData +
            pngChunk("IDAT", zlibStored(rows)) + pngChunk("IEND", {});
    }

    std::string scanlines(int width, int height, int bytesPerPixel) {
        std::string rows;
        for (int y = 0; y < height; ++y) {
            rows += '\0';
            for (int x = 0; x < width * bytesPerPixel; ++x) rows += static_cast<char>((x * 5 + y * 11) % 251);
        }
        return rows;
    }

    std::string adam7Lines(int width, int height) {
        std::string rows;
        const int passes[7][4] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                  {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
        for (const auto &pass : passes) {
            for (int y = pass[1]; y < height; y += pass[3]) {
                std::string row;
                for (int x = pass[0]; x < width; x += pass[2]) row += std::string(3, static_cast<char>((x + y) % 200));
                if (!row.empty()) rows += '\0' + row;
            }
        }
        return rows;
    }

    // A BMP with the usual 40-byte header, a longer one, or the old 12-byte one. The pixel bytes are arbitrary.
    std::string handBmp(int width, int height, int bits, int headerSize, const std::string &palette = {},
                        int compression = 0) {
        const int rows = height < 0 ? -height : height;
        const std::string data(static_cast<std::size_t>(((width * bits + 31) / 32) * 4) * rows, '\x35');
        std::string info = littleEndian32(static_cast<std::uint32_t>(headerSize));
        if (headerSize == 12) {
            info += littleEndian16(width) + littleEndian16(height) + littleEndian16(1) + littleEndian16(bits);
        } else {
            info += littleEndian32(static_cast<std::uint32_t>(width)) + littleEndian32(static_cast<std::uint32_t>(height)) +
                littleEndian16(1) + littleEndian16(bits) + littleEndian32(compression) +
                littleEndian32(static_cast<std::uint32_t>(data.size())) + std::string(16, '\0');
            if (compression == 3) { // colour masks: red, green, blue, alpha
                info += littleEndian32(0x00ff0000) + littleEndian32(0x0000ff00) + littleEndian32(0x000000ff) +
                    littleEndian32(0xff000000);
            }
            info.resize(headerSize, '\0');
        }
        const std::uint32_t offset = static_cast<std::uint32_t>(14 + info.size() + palette.size());
        return "BM" + littleEndian32(offset + static_cast<std::uint32_t>(data.size())) + littleEndian32(0) +
            littleEndian32(offset) + info + palette + data;
    }

    std::string paletteOf(int entries, bool colour) {
        std::string out;
        for (int i = 0; i < entries; ++i) {
            const char v = static_cast<char>(i * 255 / std::max(1, entries - 1));
            out += std::string{v, colour ? static_cast<char>(255 - v) : v, v, '\0'};
        }
        return out;
    }

    // Where the decoder returns a picture, the header must have told the same size, channel count and sample depth.
    void agreesWithDecoder(const std::string &name, const std::string &bytes) {
        writeBytes(gDir / name, bytes);
        const cv::Mat decoded = fromFile(name);
        const cli::ImageInspection header = cli::inspectImage((gDir / name).string());
        check(!decoded.empty(), name + ": the decoder reads the fixture");
        if (decoded.empty()) return;
        const auto &size = header.source.size;
        check(size && size->width == static_cast<std::uint32_t>(decoded.cols) &&
                  size->height == static_cast<std::uint32_t>(decoded.rows),
              name + ": size from the header matches the decoder",
              size ? std::to_string(size->width) + "x" + std::to_string(size->height) : "unknown");
        check(header.decoded.channels == decoded.channels() &&
                  header.decoded.bytesPerSample == static_cast<int>(decoded.elemSize1()),
              name + ": channels and sample depth from the header match the decoder",
              std::to_string(header.decoded.channels.value_or(-1)) + " vs " + std::to_string(decoded.channels()));
        check(header.decodedBytes() == static_cast<std::uint64_t>(decoded.total() * decoded.elemSize()),
              name + ": estimated pixel storage");
    }

    void testHeaderInspection() {
        const int w = 61, h = 45; // odd sizes, so that padding and interlacing are exercised
        cv::Mat colour = picture(w, h), alpha, grey, deep;
        cv::cvtColor(colour, alpha, cv::COLOR_BGR2BGRA);
        cv::cvtColor(colour, grey, cv::COLOR_BGR2GRAY);
        colour.convertTo(deep, CV_16U, 257);
        const auto encoded = [](const std::string &extension, const cv::Mat &image, const std::vector<int> &options = {}) {
            std::vector<unsigned char> bytes;
            cv::imencode(extension, image, bytes, options);
            return std::string(bytes.begin(), bytes.end());
        };

        agreesWithDecoder("h-rgb.png", encoded(".png", colour));
        agreesWithDecoder("h-rgba.png", encoded(".png", alpha));
        agreesWithDecoder("h-grey.png", encoded(".png", grey));
        agreesWithDecoder("h-deep.png", encoded(".png", deep));
        agreesWithDecoder("h-rgb.jpg", encoded(".jpg", colour));
        agreesWithDecoder("h-grey.jpg", encoded(".jpg", grey));
        const std::string progressive = encoded(".jpg", colour, {cv::IMWRITE_JPEG_PROGRESSIVE, 1});
        agreesWithDecoder("h-progressive.jpg", progressive);
        agreesWithDecoder("h-lossy.webp", encoded(".webp", colour, {cv::IMWRITE_WEBP_QUALITY, 80}));
        agreesWithDecoder("h-lossless.webp", encoded(".webp", colour));
        agreesWithDecoder("h-alpha.webp", encoded(".webp", alpha));
        agreesWithDecoder("h-lossy-alpha.webp", encoded(".webp", alpha, {cv::IMWRITE_WEBP_QUALITY, 80}));
        // Real transparency, which the WebP encoder records; an opaque alpha channel it drops.
        cv::Mat sheer = alpha.clone();
        for (int x = 0; x < w; ++x) sheer.col(x).forEach<cv::Vec4b>([x](cv::Vec4b &p, const int *) { p[3] = 40 + x * 3; });
        for (const auto &[name, quality] : {std::pair<std::string, int>{"h-sheer.webp", 101}, {"h-lossy-sheer.webp", 80}}) {
            agreesWithDecoder(name, encoded(".webp", sheer, {cv::IMWRITE_WEBP_QUALITY, quality}));
            const cli::ImageInspection seen = cli::inspectImage((gDir / name).string());
            check(seen.source.transparency == true && seen.decoded.channels == 4, name + ": transparency is seen");
        }
        agreesWithDecoder("h-rgb.bmp", encoded(".bmp", colour));
        agreesWithDecoder("h-rgba.bmp", encoded(".bmp", alpha));
        agreesWithDecoder("h-grey.bmp", encoded(".bmp", grey));
        for (const int binary : {0, 1}) {
            const std::string suffix = binary ? "-raw" : "-text";
            const std::vector<int> options{cv::IMWRITE_PXM_BINARY, binary};
            agreesWithDecoder("h" + suffix + ".ppm", encoded(".ppm", colour, options));
            agreesWithDecoder("h" + suffix + ".pgm", encoded(".pgm", grey, options));
            agreesWithDecoder("h" + suffix + ".pbm", encoded(".pbm", grey > 128, options));
        }
        agreesWithDecoder("h-deep.ppm", encoded(".ppm", deep));
        agreesWithDecoder("h.pam", encoded(".pam", colour, {cv::IMWRITE_PAM_TUPLETYPE, cv::IMWRITE_PAM_FORMAT_RGB}));
        agreesWithDecoder("h-comment.ppm", "P6 # one\n# two\n 61\t45 # three\n255\n" + std::string(w * h * 3, '\x40'));
        agreesWithDecoder("h-notype.pam", "P7\n# c\n\nWIDTH 61\nHEIGHT 45  \nDEPTH 3\nMAXVAL 255\nENDHDR\n" +
                                              std::string(w * h * 3, '\x40'));
        agreesWithDecoder("h-ga.pam", "P7\nWIDTH 61\nHEIGHT 45\nDEPTH 2\nMAXVAL 255\nTUPLTYPE GRAYSCALE_ALPHA\nENDHDR\n" +
                                          std::string(w * h * 2, '\x40'));

        // PNG forms that an encoder here does not produce.
        const std::string palette = pngChunk("PLTE", std::string(768, '\x55'));
        agreesWithDecoder("h-palette.png", handPng(w, h, 8, 3, scanlines(w, h, 1), palette));
        agreesWithDecoder("h-palette-trns.png",
                          handPng(w, h, 8, 3, scanlines(w, h, 1), palette + pngChunk("tRNS", std::string(9, '\x10'))));
        agreesWithDecoder("h-palette-bad.png", handPng(w, h, 8, 3, scanlines(w, h, 1),
                                                       palette + pngChunk("tRNS", std::string(9, '\x10'), true)));
        const std::string key = pngChunk("tRNS", std::string(6, '\0'));
        agreesWithDecoder("h-rgb-trns.png", handPng(w, h, 8, 2, scanlines(w, h, 3), key));
        agreesWithDecoder("h-rgb-trns-bad.png",
                          handPng(w, h, 8, 2, scanlines(w, h, 3), pngChunk("tRNS", std::string(6, '\0'), true)));
        agreesWithDecoder("h-grey-alpha.png", handPng(w, h, 8, 4, scanlines(w, h, 2)));
        agreesWithDecoder("h-grey4.png", handPng(w, h, 4, 0, scanlines(31, h, 1)));
        agreesWithDecoder("h-interlaced.png", handPng(w, h, 8, 2, adam7Lines(w, h), {}, 1));
        agreesWithDecoder("h-animated.png", handPng(w, h, 8, 2, scanlines(w, h, 3),
                                                    pngChunk("acTL", bigEndian32(1) + bigEndian32(0))));

        // BMP header variants.
        agreesWithDecoder("h-topdown.bmp", handBmp(w, -h, 24, 40));
        agreesWithDecoder("h-v5.bmp", handBmp(w, h, 24, 124));
        agreesWithDecoder("h-masks.bmp", handBmp(w, h, 32, 108, {}, 3));
        agreesWithDecoder("h-rgb32.bmp", handBmp(w, h, 32, 40));
        agreesWithDecoder("h-16.bmp", handBmp(w, h, 16, 40));
        agreesWithDecoder("h-pal-grey.bmp", handBmp(w, h, 8, 40, paletteOf(256, false)));
        agreesWithDecoder("h-pal-colour.bmp", handBmp(w, h, 8, 40, paletteOf(256, true)));
        agreesWithDecoder("h-pal1.bmp", handBmp(w, h, 1, 40, paletteOf(2, false)));

        // WebP without its container, which the decoder also accepts.
        const std::string lossless = encoded(".webp", colour);
        const std::string lossy = encoded(".webp", colour, {cv::IMWRITE_WEBP_QUALITY, 80});
        const auto chunkOf = [](const std::string &riff) {
            std::uint32_t length = 0;
            for (int i = 3; i >= 0; --i) length = (length << 8) | static_cast<unsigned char>(riff[16 + i]);
            return riff.substr(12, 8 + length);
        };
        agreesWithDecoder("h-bare.webp", chunkOf(lossless).substr(8));
        agreesWithDecoder("h-chunk-lossless.webp", chunkOf(lossless));
        agreesWithDecoder("h-chunk-lossy.webp", chunkOf(lossy));
        cv::Animation animation;
        cv::Mat second = colour.clone();
        second.setTo(cv::Scalar(1, 2, 3));
        animation.frames = {colour, second};
        animation.durations = {100, 100};
        cv::imwriteanimation((gDir / "h-animated.webp").string(), animation);
        agreesWithDecoder("h-animated.webp", readBytes(gDir / "h-animated.webp"));
        check(cli::inspectImage((gDir / "h-animated.webp").string()).source.animated, "animated WebP is marked so");

        // Damage that the decoder passes over must not hide the size from the header.
        const std::string jpeg = encoded(".jpg", colour);
        agreesWithDecoder("h-zero-length.jpg", jpeg.substr(0, 2) + std::string("\xff\xe0\x00\x00", 4) + jpeg.substr(2));
        agreesWithDecoder("h-nul.pam", "P7\nWIDTH 61" + std::string("\0x", 2) + "\nHEIGHT 45\nDEPTH 3\nMAXVAL 255" +
                                          std::string("\0\0junk", 6) + "\nENDHDR\n" + std::string(w * h * 3, '\x40'));
        agreesWithDecoder("h-negative.pam", "P7\nWIDTH 61\nHEIGHT 45\nDEPTH 3\nMAXVAL -55\nENDHDR\n" +
                                                std::string(w * h * 3, '\x40'));
        // An FF 00 pair ahead of the EXIF block is read as a segment with a length, and the block after it still counts.
        const std::string exif = std::string("Exif\0\0", 6) + tiffWithOrientation(6, false);
        const std::string app1 = std::string("\xff\xe1", 2) + static_cast<char>((exif.size() + 2) >> 8) +
                                 static_cast<char>((exif.size() + 2) & 0xff) + exif;
        writeBytes(gDir / "h-stuffed.jpg",
                   jpeg.substr(0, 2) + std::string("\xff\x00\x00\x06" "abcd", 8) + app1 + jpeg.substr(2));
        check(cli::inspectImage((gDir / "h-stuffed.jpg").string()).source.orientation == 6,
              "EXIF after a stuffed byte pair is honoured");

        // PNG honours EXIF wherever it is.
        const std::string tiff = tiffWithOrientation(6, false);
        const std::string plain = encoded(".png", colour);
        writeBytes(gDir / "h-late-exif.png",
                   plain.substr(0, plain.size() - 12) + pngChunk("eXIf", tiff) + plain.substr(plain.size() - 12));
        check(cli::inspectImage((gDir / "h-late-exif.png").string()).source.orientation == 6,
              "EXIF after the image data is honoured");

        // What else the header says.
        const auto look = [&](const std::string &name) { return cli::inspectImage((gDir / name).string()); };
        check(look("h-progressive.jpg").source.progressive && !look("h-rgb.jpg").source.progressive,
              "progressive JPEG is told apart");
        check(look("h-interlaced.png").source.progressive && !look("h-rgb.png").source.progressive,
              "interlaced PNG is told apart");
        check(look("h-animated.png").source.animated && !look("h-rgb.png").source.animated, "APNG is marked so");
        check(look("h-palette-trns.png").source.transparency == true && look("h-palette.png").source.transparency == false &&
                  look("h-rgb-trns.png").source.transparency == true && look("h-rgb-trns-bad.png").source.transparency == false,
              "transparency is reported only where the decoder honours it");
        check(look("h-deep.png").source.bitsPerSample == 16 && look("h-grey4.png").source.bitsPerSample == 4 &&
                  look("h-text.pbm").source.bitsPerSample == 1,
              "encoded sample depth is reported");
        check(look("h-rgb.png").fileBytes == fs::file_size(gDir / "h-rgb.png") && look("h-rgb.png").readable,
              "compressed size is reported");

        writeBytes(gDir / "h-turned.jpg", withExif(".jpg", encoded(".jpg", colour), 6, w, h, false));
        const cli::ImageInspection turned = look("h-turned.jpg");
        check(turned.source.size && turned.source.size->width == 61 && turned.orientedSize() &&
                  turned.orientedSize()->width == 45 && turned.orientedSize()->height == 61,
              "stored and oriented sizes are kept apart");
        // EXIF after stray bytes is not looked for (as before), and the size is still found, as the decoder finds it.
        const std::string rotated = withExif(".jpg", encoded(".jpg", colour), 6, w, h, false);
        writeBytes(gDir / "h-stray.jpg", rotated.substr(0, 2) + std::string("\xff\xff") + rotated.substr(2));
        check(look("h-stray.jpg").source.orientation == 6 && look("h-stray.jpg").source.size.has_value(),
              "JPEG fill bytes are passed over");

        // Headers that do not give a usable size: nothing is guessed, and nothing is reported as zero.
        const std::string png = encoded(".png", colour);
        const auto unknown = [&](const std::string &what, const std::string &bytes) {
            writeBytes(gDir / "h-bad.bin", bytes);
            const cli::ImageInspection header = look("h-bad.bin");
            check(!header.source.size && !header.pixelCount() && !header.decodedBytes() && !header.orientedSize(),
                  "no size is taken from " + what);
        };
        unknown("an empty file", "");
        unknown("a few bytes of PNG", png.substr(0, 20));
        unknown("a zero width", handPng(0, 5, 8, 2, "x"));
        unknown("a zero height", handPng(5, 0, 8, 2, "x"));
        unknown("a width past 2^31", handPng(0x80000000u, 5, 8, 2, "x"));
        unknown("a first chunk that is not IHDR",
                std::string("\x89PNG\r\n\x1a\n", 8) + pngChunk("tEXt", std::string(13, 'a')) + png.substr(8));
        unknown("a JPEG with no frame", std::string("\xff\xd8\xff\xd9", 4));
        unknown("a JPEG cut before its frame", progressive.substr(0, 20));
        unknown("a JPEG frame of height 0", std::string("\xff\xd8\xff\xc0\x00\x0b\x08\x00\x00\x00\x10\x01\x01\x11\x00", 15));
        unknown("a segment shorter than itself", std::string("\xff\xd8\xff\xe0\x00\x01", 6));
        unknown("a BMP of the lowest height", handBmp(4, 4, 24, 40).substr(0, 22) + littleEndian32(0x80000000u) +
                                                  handBmp(4, 4, 24, 40).substr(26));
        unknown("a BMP of negative width", handBmp(4, 4, 24, 40).substr(0, 18) + littleEndian32(0xfffffffcu) +
                                               handBmp(4, 4, 24, 40).substr(22));
        unknown("a BMP with an unknown header", handBmp(4, 4, 24, 40).substr(0, 14) + littleEndian32(20) +
                                                    handBmp(4, 4, 24, 40).substr(18));
        unknown("letters where a number belongs", "P6\nab cd\n255\n");
        unknown("a number past 2^31", "P6\n99999999999999999999 4\n255\n");
        unknown("a netpbm maximum of 0", "P6\n4 4\n0\n");
        unknown("a netpbm maximum past 65535", "P6\n4 4\n70000\n");
        unknown("a netpbm header that just stops", "P6\n4 4");
        unknown("a comment without an end", "P6\n# " + std::string(100000, 'c'));
        unknown("a PAM without a height", "P7\nWIDTH 4\nDEPTH 3\nMAXVAL 255\nENDHDR\n");
        unknown("a PAM with two widths", "P7\nWIDTH 4\nWIDTH 5\nHEIGHT 4\nDEPTH 3\nMAXVAL 255\nENDHDR\n");
        unknown("a PAM with an unknown field", "P7\nWIDTH 4\nCOLOUR 1\nENDHDR\n");
        unknown("a PAM of five channels", "P7\nWIDTH 4\nHEIGHT 4\nDEPTH 5\nMAXVAL 255\nENDHDR\n");
        unknown("a WebP with a wrong start code", lossy.substr(0, 23) + "xyz" + lossy.substr(26));
        unknown("text", "not a picture at all, but long enough to be looked at closely by every reader");

        // Sizes that do not fit are reported as they are, and arithmetic on them does not wrap.
        writeBytes(gDir / "h-wide.png", handPng(1000000, 1, 8, 2, "x"));
        check(look("h-wide.png").pixelCount() == 1000000u, "a very wide picture");
        writeBytes(gDir / "h-tall.png", handPng(1, 0x7fffffffu, 8, 2, "x"));
        check(look("h-tall.png").pixelCount() == 0x7fffffffull, "a very tall picture");
        writeBytes(gDir / "h-most.png", handPng(0x7fffffffu, 0x7fffffffu, 16, 6, "x"));
        check(look("h-most.png").pixelCount() == 0x7fffffffull * 0x7fffffffull && !look("h-most.png").decodedBytes(),
              "pixel storage past 64 bits is unknown, not wrapped");

        check(!cli::inspectImage((gDir / "h-none.png").string()).readable && !cli::inspectImage(gDir.string()).readable,
              "a missing file and a folder are not readable");
    }

    // --- pictures that can be described but not marked ------------------------------------------------------------------

    void testUnsupportedPixels() {
        const fs::path dir = gDir / "kinds";
        fs::create_directories(dir);
        const int w = 400, h = 320;
        const cv::Mat colour = picture(w, h);
        cv::Mat grey, deep, deepGrey, deepAlpha;
        cv::cvtColor(colour, grey, cv::COLOR_BGR2GRAY);
        colour.convertTo(deep, CV_16U, 257);
        grey.convertTo(deepGrey, CV_16U, 257);
        cv::cvtColor(deep, deepAlpha, cv::COLOR_BGR2BGRA);
        cv::imwrite((dir / "rgb.png").string(), colour);
        cv::imwrite((dir / "deep.png").string(), deep);
        cv::imwrite((dir / "deep-grey.png").string(), deepGrey);
        cv::imwrite((dir / "deep-alpha.png").string(), deepAlpha);
        cv::imwrite((dir / "deep.ppm").string(), deep);
        const std::string pam = "P7\nWIDTH 400\nHEIGHT 320\nDEPTH 2\nMAXVAL ";
        writeBytes(dir / "two.pam", pam + "255\nTUPLTYPE GRAYSCALE_ALPHA\nENDHDR\n" + std::string(w * h * 2, '\x60'));
        writeBytes(dir / "deep-two.pam",
                   pam + "65535\nTUPLTYPE GRAYSCALE_ALPHA\nENDHDR\n" + std::string(w * h * 4, '\x60'));
        // Stored in two channels, decoded into four: supported. So is a 1-bit picture.
        writeBytes(dir / "grey-alpha.png", handPng(w, h, 8, 4, scanlines(w, h, 2)));
        writeBytes(dir / "one-bit.png", handPng(w, h, 1, 0, scanlines(w / 8, h, 1)));

        const Run plain = rse("info --in kinds/rgb.png --message hi --json");
        check(contains(plain.out, "\"fits\": true") && !contains(plain.out, "embeddable") &&
                  !contains(plain.out, "input_unsupported"),
              "an ordinary picture is reported as before", plain.out);
        const auto capacityOf = [](const std::string &json) {
            const std::size_t at = json.find("\"capacity_bits\": ");
            return at == std::string::npos ? std::string() : json.substr(at, json.find(',', at) - at);
        };
        for (const std::string name : {"grey-alpha.png", "one-bit.png"}) {
            const Run r = rse("info --in kinds/" + name + " --message hi --json");
            check(contains(r.out, "\"fits\": true") && !contains(r.out, "embeddable"), name + ": supported", r.out);
        }
        const Run both = rse("embed --in kinds/grey-alpha.png --out kinds/out.png --msg-block hi");
        check(both.code == 0 && rse("extract --in kinds/out.png").code == 0, "grey with alpha is marked and read back",
              both.err);
        // Black and white alone may not hold a mark, but it is not refused for what it is.
        check(!contains(rse("embed --in kinds/one-bit.png --out kinds/bit.png --msg-block hi --json").out, "invalid_image"),
              "a 1-bit picture is not refused as unsupported");

        for (const std::string name :
             {"deep.png", "deep-grey.png", "deep-alpha.png", "deep.ppm", "two.pam", "deep-two.pam"}) {
            const std::string in = "info --in kinds/" + name;
            const Run json = rse(in + " --json");
            check(json.code == 0 && contains(json.out, "\"width\": 400") && contains(json.out, "\"height\": 320") &&
                      contains(json.out, "\"embeddable\": false") && contains(json.out, "\"input_unsupported\": true") &&
                      !contains(json.out, "input_incomplete") && !contains(json.out, "\"fits\""),
                  name + ": described, and said not to be embeddable", json.out);
            check(!capacityOf(json.out).empty() && capacityOf(json.out) == capacityOf(plain.out),
                  name + ": the figures for its dimensions are still given in JSON", json.out);
            const Run message = rse(in + " --message hi --json");
            check(message.code == 0 && contains(message.out, "\"fits\": false") &&
                      contains(message.out, "\"message_bytes\": 2"),
                  name + ": no message fits", message.out);
            const Run human = rse(in + " --message hi");
            check(human.code == 0 && contains(human.out, "not suitable") && contains(human.out, "Dimensions") &&
                      contains(human.out, name == "two.pam" ? "two channels." : "16-bit samples.") &&
                      !contains(human.out, "Usable message") && !contains(human.out, "Fits"),
                  name + ": the report on screen offers no capacity", human.out);
            const Run mosaic = rse(in + " --protocol mosaic --message hi --json");
            check(mosaic.code == 0 && contains(mosaic.out, "\"fits\": false") &&
                      contains(mosaic.out, "\"embeddable\": false") && contains(mosaic.out, "\"input_unsupported\": true"),
                  name + ": Mosaic says the same, without trying to embed", mosaic.out + mosaic.err);
            const Run mosaicHuman = rse(in + " --protocol mosaic --message hi");
            check(mosaicHuman.code == 0 && contains(mosaicHuman.out, "not suitable") &&
                      !contains(mosaicHuman.out, "Supported") && !contains(mosaicHuman.out, "Fits"),
                  name + ": Mosaic on screen", mosaicHuman.out + mosaicHuman.err);
            for (const std::string extra : {"", " --key k", " --protocol mosaic"}) {
                const Run e = rse("embed --in kinds/" + name + " --out kinds/no.png --msg-block " + std::string(3000, 'x') +
                                  extra + " --json");
                check(e.code == 1 && contains(e.out, "\"error_code\": \"invalid_image\""),
                      name + ": embed refuses it" + extra, e.out);
            }
        }
        check(!fs::exists(dir / "no.png"), "nothing is written for a refused picture");

        // Large enough for Mosaic, which answers "does it fit" by embedding: only for a picture embed would take.
        cv::Mat roomy, roomyDeep;
        roomy = picture(1200, 1200);
        roomy.convertTo(roomyDeep, CV_16U, 257);
        cv::imwrite((dir / "roomy.png").string(), roomy);
        cv::imwrite((dir / "roomy-deep.png").string(), roomyDeep);
        const Run fits = rse("info --in kinds/roomy.png --protocol mosaic --message hi --json");
        check(contains(fits.out, "\"supported\": true") && contains(fits.out, "\"fits\": true"),
              "a picture large enough for Mosaic is tried", fits.out);
        const Run not16 = rse("info --in kinds/roomy-deep.png --protocol mosaic --message hi --json");
        check(not16.code == 0 && contains(not16.out, "\"supported\": true") && contains(not16.out, "\"fits\": false") &&
                  contains(not16.out, "\"embeddable\": false"),
              "and the same size at 16 bits is not", not16.out + not16.err);
        writeBytes(dir / "info.rsx", "info {\n  in: \"kinds/deep.png\"\n}\n");
        const Run flow = rse("run kinds/info.rsx");
        check(flow.code == 0 && contains(flow.out, "not suitable") && !contains(flow.out, "Usable message"),
              "a workflow info step says the same", flow.out + flow.err);
    }

    // --- BMP with the old OS/2 header -----------------------------------------------------------------------------------

    // Rows bottom first, each padded to four bytes. `values` holds palette indices (up to 8 bits), or BGR or BGRA.
    std::string bmpRows(const cv::Mat &values, int bits) {
        const std::size_t rowBytes = static_cast<std::size_t>((values.cols * bits + 31) / 32) * 4;
        std::string out;
        for (int y = values.rows - 1; y >= 0; --y) {
            std::string row(rowBytes, '\0');
            for (int x = 0; x < values.cols; ++x) {
                if (bits <= 8) {
                    const int index = values.at<unsigned char>(y, x);
                    row[x * bits / 8] = static_cast<char>(row[x * bits / 8] | index << (8 - bits - x * bits % 8));
                } else {
                    for (int c = 0; c < bits / 8; ++c) {
                        row[x * bits / 8 + c] = static_cast<char>(values.ptr<unsigned char>(y, x)[c]);
                    }
                }
            }
            out += row;
        }
        return out;
    }

    std::string os2Bmp(const cv::Mat &values, int bits, const std::vector<cv::Vec3b> &palette, int gap = 0) {
        std::string entries;
        for (const cv::Vec3b &colour : palette) {
            entries += std::string{static_cast<char>(colour[0]), static_cast<char>(colour[1]), static_cast<char>(colour[2])};
        }
        const std::string rows = bmpRows(values, bits);
        const auto offset = static_cast<std::uint32_t>(14 + 12 + entries.size() + gap);
        return "BM" + littleEndian32(offset + static_cast<std::uint32_t>(rows.size())) + littleEndian32(0) +
            littleEndian32(offset) + littleEndian32(12) + littleEndian16(values.cols) + littleEndian16(values.rows) +
            littleEndian16(1) + littleEndian16(bits) + entries + std::string(gap, '\x7e') + rows;
    }

    // What the fixture means, worked out from its own numbers and nothing else.
    cv::Mat meaning(const cv::Mat &values, const std::vector<cv::Vec3b> &palette, bool grey) {
        cv::Mat out(values.size(), grey ? CV_8UC1 : CV_8UC3);
        for (int y = 0; y < values.rows; ++y) {
            for (int x = 0; x < values.cols; ++x) {
                if (palette.empty()) {
                    const unsigned char *p = values.ptr<unsigned char>(y, x);
                    out.at<cv::Vec3b>(y, x) = cv::Vec3b(p[0], p[1], p[2]);
                } else if (grey) {
                    out.at<unsigned char>(y, x) = palette[values.at<unsigned char>(y, x)][0];
                } else {
                    out.at<cv::Vec3b>(y, x) = palette[values.at<unsigned char>(y, x)];
                }
            }
        }
        return out;
    }

    bool samePixels(const cv::Mat &a, const cv::Mat &b) {
        return a.type() == b.type() && a.size() == b.size() && cv::norm(a, b, cv::NORM_INF) == 0;
    }

    std::vector<cv::Vec3b> os2Palette(int bits, bool grey) {
        std::vector<cv::Vec3b> palette;
        for (int i = 0; i < 1 << bits; ++i) {
            const auto level = static_cast<unsigned char>(i * 255 / ((1 << bits) - 1));
            palette.push_back(grey ? cv::Vec3b(level, level, level)
                                   : cv::Vec3b(static_cast<unsigned char>(i * 37 + 200),
                                               static_cast<unsigned char>(i * 91 + 30), level));
        }
        return palette;
    }

    void testOs2Bmp() {
        const fs::path dir = gDir / "os2";
        fs::create_directories(dir);
        const auto load = [&](const std::string &bytes) {
            writeBytes(dir / "f.bmp", bytes);
            return cli::loadOrientedImage((dir / "f.bmp").string());
        };
        const auto pattern = [](int w, int h, int bits) {
            cv::Mat values(h, w, bits <= 8 ? CV_8UC1 : CV_8UC(bits / 8));
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w * values.channels(); ++x) {
                    values.ptr<unsigned char>(y)[x] =
                        static_cast<unsigned char>((x * 29 + y * 71 + 3) % (bits <= 8 ? 1 << bits : 256));
                }
            }
            return values;
        };

        for (const int bits : {1, 4, 8, 24, 32}) {
            for (const bool grey : {false, true}) {
                if (grey && bits > 8) continue;
                const std::vector<cv::Vec3b> palette = bits <= 8 ? os2Palette(bits, grey) : std::vector<cv::Vec3b>{};
                int wrong = 0;
                for (const int w : {1, 2, 3, 5, 9, 31, 32, 33}) {
                    for (const int h : {1, 2, 7}) {
                        const cv::Mat values = pattern(w, h, bits);
                        const cli::LoadedImage got = load(os2Bmp(values, bits, palette, w % 3 == 0 ? 6 : 0));
                        const cli::ImageInspection header = cli::inspectImage((dir / "f.bmp").string());
                        const cv::Mat expected = meaning(values, palette, grey);
                        wrong += got.status == cli::ImageLoadStatus::Ok && samePixels(got.image, expected) &&
                                         header.source.os2Header &&
                                         header.decoded.channels == (grey ? 1 : 3) &&
                                         header.orientedSize()->width == static_cast<std::uint32_t>(w)
                                     ? 0 : 1;
                    }
                }
                check(wrong == 0, std::to_string(bits) + "-bit " + (grey ? "grey" : "colour") +
                                      " OS/2 BMP keeps its values", std::to_string(wrong) + " wrong");
            }
        }

        const std::vector<cv::Vec3b> colours = os2Palette(8, false);
        const cv::Mat values = pattern(33, 21, 8);
        const std::string whole = os2Bmp(values, 8, colours);
        check(samePixels(load(whole + std::string(5000, 'x')).image, meaning(values, colours, false)),
              "bytes after the last row are ignored");
        const auto unreadable = [&](const std::string &what, const std::string &bytes) {
            const cli::LoadedImage got = load(bytes);
            check(got.status == cli::ImageLoadStatus::Undecodable && got.image.empty(), what + " is not read");
        };
        unreadable("an OS/2 BMP short of its last byte", whole.substr(0, whole.size() - 1));
        unreadable("an OS/2 BMP cut inside its palette", whole.substr(0, 200));
        unreadable("an OS/2 BMP cut inside its header", whole.substr(0, 20));
        unreadable("an OS/2 BMP of no width", whole.substr(0, 18) + littleEndian16(0) + whole.substr(20));
        unreadable("a 16-bit OS/2 BMP", whole.substr(0, 24) + littleEndian16(16) + whole.substr(26));
        unreadable("an OS/2 BMP whose rows start past its end",
                   whole.substr(0, 10) + littleEndian32(0x7fffff00u) + whole.substr(14));

        // A size past the decoder's limit, on a small file: reported as before, and the limit flags still come first.
        writeBytes(dir / "huge.bmp", whole.substr(0, 18) + littleEndian16(65535) + littleEndian16(65535) +
                                         littleEndian16(1) + littleEndian16(24) + std::string(64, '\0'));
        check(contains(rse("info --in os2/huge.bmp --json").out, "\"error_code\": \"image_too_large\""),
              "a declared size past the decoder's limit is refused as before");
        check(contains(rse("info --in os2/huge.bmp --max-pixels 1000 --json").out, "\"error_code\": \"limit_exceeded\""),
              "and the pixel limit speaks first");

        // From end to end: colour is kept in the marked picture, and a marked picture saved this way is read.
        const cv::Mat colour = picture(640, 480);
        writeBytes(dir / "colour.bmp", os2Bmp(colour, 24, {}));
        const Run info = rse("info --in os2/colour.bmp --message hi --json");
        check(contains(info.out, "\"width\": 640") && contains(info.out, "\"fits\": true"), "info reads it", info.out);
        const Run embed = rse("embed --in os2/colour.bmp --out os2/marked.png --msg-block kept");
        const cv::Mat marked = cv::imread((dir / "marked.png").string(), cv::IMREAD_UNCHANGED);
        check(embed.code == 0 && marked.type() == CV_8UC3 && meanDifference(marked, colour) < 6.0,
              "the marked picture has the colours of the source", embed.out + embed.err);
        writeBytes(dir / "marked.bmp", os2Bmp(marked, 24, {}));
        const Run extract = rse("extract --in os2/marked.bmp");
        check(extract.code == 0 && contains(extract.out, "kept"), "the message is read from an OS/2 BMP", extract.out);
        check(contains(rse("info --in os2/colour.bmp --max-pixels 307199 --json").out, "limit_exceeded") &&
                  !contains(rse("info --in os2/colour.bmp --max-pixels 307200 --json").out, "limit_exceeded"),
              "the pixel limit at its boundary");
        writeBytes(dir / "grey.bmp", os2Bmp(pattern(640, 480, 8), 8, os2Palette(8, true)));
        check(rse("embed --in os2/grey.bmp --out os2/grey-marked.png --msg-block g").code == 0 &&
                  rse("extract --in os2/grey-marked.png").code == 0,
              "a grey OS/2 BMP is marked and read back");
        writeBytes(dir / "w.rsx", "embed {\n  in: \"os2/colour.bmp\"\n  out: \"os2/flow.png\"\n  msg_block: \"f\"\n}\n");
        const Run flow = rse("run os2/w.rsx");
        const cv::Mat flowed = cv::imread((dir / "flow.png").string(), cv::IMREAD_UNCHANGED);
        check(flow.code == 0 && flowed.type() == CV_8UC3 && meanDifference(flowed, colour) < 6.0,
              "a workflow keeps the colours too", flow.out + flow.err);

        // Ordinary BMPs, colour and grey, are read as before.
        cv::Mat grey;
        cv::cvtColor(colour, grey, cv::COLOR_BGR2GRAY);
        for (const cv::Mat &source : {colour, grey}) {
            cv::imwrite((dir / "w.bmp").string(), source);
            check(samePixels(cli::loadOrientedImage((dir / "w.bmp").string()).image, source) &&
                      !cli::inspectImage((dir / "w.bmp").string()).source.os2Header,
                  "a Windows BMP keeps its channels and values");
        }
        check(noTemporaryFiles(dir), "no temporary files after OS/2 tests");
    }

    // --- colour masks of 32-bit BMPs -----------------------------------------------------------------------------------

    constexpr std::uint32_t kByte0 = 0x000000ffu, kByte1 = 0x0000ff00u, kByte2 = 0x00ff0000u, kByte3 = 0xff000000u;

    struct Masked {
        std::array<std::uint32_t, 3> masks{kByte2, kByte1, kByte0}; // red, green, blue
        int header = 40;
        int compression = 3;
        std::uint32_t alphaMask = 0; // inside the header, where it has room
        int spare = -1;              // the value of the byte no colour uses; -1 makes it differ from pixel to pixel
        bool topDown = false;
        int offset = -1;             // where the header says the rows start; -1 is where they do
    };

    // A 32-bit BMP holding `colour` (8-bit, three channels) in the layout its masks describe.
    std::string maskedBmp(const cv::Mat &colour, const Masked &how) {
        std::uint32_t unused = 0xffffffffu;
        for (const std::uint32_t mask : how.masks) unused &= ~mask;
        std::string rows;
        for (int row = 0; row < colour.rows; ++row) {
            const int y = how.topDown ? row : colour.rows - 1 - row;
            for (int x = 0; x < colour.cols; ++x) {
                const cv::Vec3b bgr = colour.at<cv::Vec3b>(y, x);
                std::uint32_t pixel = 0;
                for (int c = 0; c < 3; ++c) {
                    const std::uint32_t mask = how.masks[static_cast<std::size_t>(c)];
                    if (mask != 0) pixel |= (static_cast<std::uint32_t>(bgr[2 - c]) << std::countr_zero(mask)) & mask;
                }
                const auto filler = static_cast<std::uint32_t>(how.spare < 0 ? (x * 11 + y * 3 + 7) % 256 : how.spare);
                pixel |= (filler * 0x01010101u) & unused;
                rows += littleEndian32(pixel);
            }
        }
        std::string info = littleEndian32(static_cast<std::uint32_t>(how.header)) +
            littleEndian32(static_cast<std::uint32_t>(colour.cols)) +
            littleEndian32(static_cast<std::uint32_t>(how.topDown ? -colour.rows : colour.rows)) + littleEndian16(1) +
            littleEndian16(32) + littleEndian32(static_cast<std::uint32_t>(how.compression)) +
            littleEndian32(static_cast<std::uint32_t>(rows.size())) + std::string(16, '\0');
        std::string after;
        if (how.compression == 3) {
            const std::string masks =
                littleEndian32(how.masks[0]) + littleEndian32(how.masks[1]) + littleEndian32(how.masks[2]);
            if (how.header == 40) {
                after = masks;
            } else {
                info += masks + littleEndian32(how.alphaMask);
            }
        }
        info.resize(static_cast<std::size_t>(how.header), '\0');
        const auto offset = static_cast<std::uint32_t>(how.offset >= 0 ? how.offset : 14 + info.size() + after.size());
        return "BM" + littleEndian32(offset + static_cast<std::uint32_t>(rows.size())) + littleEndian32(0) +
            littleEndian32(offset) + info + after + rows;
    }

    cv::Mat colourPattern(int width, int height) {
        cv::Mat image(height, width, CV_8UC3);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                image.at<cv::Vec3b>(y, x) = cv::Vec3b(static_cast<unsigned char>(10 + x * 7 + y * 5),
                                                      static_cast<unsigned char>(90 + x + y * 17),
                                                      static_cast<unsigned char>(200 + x * 3 + y));
            }
        }
        return image;
    }

    void testBmpMasks() {
        const fs::path dir = gDir / "masks";
        fs::create_directories(dir);
        const auto load = [&](const std::string &bytes) {
            writeBytes(dir / "f.bmp", bytes);
            return cli::loadOrientedImage((dir / "f.bmp").string());
        };
        const auto inspect = [&] { return cli::inspectImage((dir / "f.bmp").string()); };
        const std::array<std::uint32_t, 4> byte{kByte0, kByte1, kByte2, kByte3};

        // Every way of giving red, green and blue a byte each.
        for (const int header : {40, 52}) {
            int wrong = 0, disagree = 0, cases = 0;
            for (int r = 0; r < 4; ++r) {
                for (int g = 0; g < 4; ++g) {
                    for (int b = 0; b < 4; ++b) {
                        if (r == g || r == b || g == b) continue;
                        Masked how{{byte[r], byte[g], byte[b]}, header};
                        for (const int w : {1, 2, 3, 5, 31, 32, 33}) {
                            for (const int h : {1, 2, 7}) {
                                how.topDown = (w + h) % 2 == 0;
                                const cv::Mat colour = colourPattern(w, h);
                                const cli::LoadedImage got = load(maskedBmp(colour, how));
                                const cli::ImageInspection seen = inspect();
                                ++cases;
                                wrong += got.status == cli::ImageLoadStatus::Ok && samePixels(got.image, colour) &&
                                                 seen.source.maskedBytes == std::array<int, 3>{r, g, b} &&
                                                 seen.source.color == cli::ColorModel::Rgb &&
                                                 seen.source.transparency == false && seen.decoded.channels == 4
                                             ? 0 : 1;
                            }
                        }
                        // The same pixels behind a header whose masks the decoder reads for itself.
                        Masked longer = how;
                        longer.header = 124;
                        const cv::Mat colour = colourPattern(33, 7);
                        writeBytes(dir / "v5.bmp", maskedBmp(colour, longer));
                        const cv::Mat reference = fromFile("masks/v5.bmp");
                        disagree += reference.channels() == 4 &&
                                            samePixels(load(maskedBmp(colour, how)).image, threeChannels(reference))
                                        ? 0 : 1;
                    }
                }
            }
            const std::string what = "masks behind a " + std::to_string(header) + "-byte header";
            check(wrong == 0, what + " give the colours they describe",
                  std::to_string(wrong) + " wrong of " + std::to_string(cases));
            check(disagree == 0, what + " read as the decoder reads them in a 124-byte header",
                  std::to_string(disagree));
        }

        // The unused byte is not transparency, whatever it holds. A fourth mask after the three means nothing here.
        const cv::Mat small = colourPattern(33, 7);
        for (const int spare : {0, 255, -1}) {
            Masked how;
            how.spare = spare;
            const cli::LoadedImage got = load(maskedBmp(small, how));
            check(samePixels(got.image, small), "standard masks, unused byte " + std::to_string(spare) + ": no alpha");
        }

        // Longer headers and files without masks are read as before.
        for (const int header : {56, 108, 124}) {
            Masked how{{kByte0, kByte1, kByte2}, header};
            cli::LoadedImage got = load(maskedBmp(small, how));
            check(got.image.type() == CV_8UC3 && samePixels(got.image, small) &&
                      inspect().source.transparency == false && inspect().source.color == cli::ColorModel::Rgb,
                  std::to_string(header) + "-byte header without an alpha mask has three channels, colours exact");
            how.alphaMask = kByte3;
            got = load(maskedBmp(small, how));
            bool kept = got.image.type() == CV_8UC4 && samePixels(threeChannels(got.image), small);
            for (int x = 0; kept && x < small.cols; ++x) {
                kept = got.image.at<cv::Vec4b>(0, x)[3] == (x * 11 + 7) % 256;
            }
            check(kept, std::to_string(header) + "-byte header with an alpha mask keeps its alpha");
            check(inspect().source.transparency == true && !inspect().source.maskedBytes,
                  std::to_string(header) + "-byte header with an alpha mask is left to the decoder");

            // Declared alpha is kept even when every value of it is opaque.
            how.spare = 255;
            got = load(maskedBmp(small, how));
            check(got.image.type() == CV_8UC4 && samePixels(threeChannels(got.image), small),
                  std::to_string(header) + "-byte header: opaque but declared alpha is kept");
        }
        // The other arrangements of whole bytes, without alpha.
        for (const int header : {56, 108, 124}) {
            int wrong = 0;
            for (const std::array<std::uint32_t, 3> &masks :
                 {std::array<std::uint32_t, 3>{kByte0, kByte1, kByte2}, {kByte3, kByte2, kByte1}, {kByte1, kByte3, kByte0}}) {
                const cli::LoadedImage got = load(maskedBmp(small, Masked{masks, header}));
                wrong += got.status == cli::ImageLoadStatus::Ok && samePixels(got.image, small) ? 0 : 1;
            }
            check(wrong == 0, std::to_string(header) + "-byte header: other whole-byte arrangements are exact");
        }
        // What the decoder would get wrong behind a longer header is refused before it is decoded.
        for (const int header : {56, 108, 124}) {
            const std::string in = "-byte header with ";
            const auto refused = [&](const std::string &what, const Masked &how) {
                const cli::LoadedImage got = load(maskedBmp(small, how));
                check(got.status == cli::ImageLoadStatus::Undecodable && got.image.empty(),
                      std::to_string(header) + in + what + " is not read");
            };
            refused("no red mask", Masked{{0, kByte1, kByte0}, header});
            refused("no green mask", Masked{{kByte2, 0, kByte0}, header});
            refused("no blue mask", Masked{{kByte2, kByte1, 0}, header});
            refused("no colour masks", Masked{{0, 0, 0}, header});
            refused("two colours in one byte", Masked{{kByte2, kByte2, kByte0}, header});
            refused("overlapping masks", Masked{{0x00ffff00u, kByte1, kByte0}, header});
            refused("a mask in two pieces", Masked{{0x00f0000fu, kByte1, 0x000f00f0u}, header});
            refused("alpha over a colour", Masked{{kByte2, kByte1, kByte0}, header, 3, kByte1});
            refused("alpha in two pieces", Masked{{kByte2, kByte1, kByte0}, header, 3, 0x81000000u});
            const Masked tenBit{{0x3ff00000u, 0x000ffc00u, 0x000003ffu}, header};
            writeBytes(dir / "f.bmp", maskedBmp(small, tenBit));
            check(!inspect().source.maskedBytes || (*inspect().source.maskedBytes)[0] >= 0,
                  std::to_string(header) + in + "ten-bit masks is left to the decoder");
            std::string cut = maskedBmp(small, Masked{{kByte2, kByte1, kByte0}, header});
            check(load(cut.substr(0, 66)).status == cli::ImageLoadStatus::Undecodable,
                  std::to_string(header) + in + "masks cut short is not read");
        }
        {
            Masked how;
            how.compression = 0;
            check(samePixels(load(maskedBmp(small, how)).image, small) && !inspect().source.maskedBytes,
                  "a 32-bit BMP without masks is read as before");
        }

        // Masks that cannot be followed exactly: nothing is decoded.
        const auto unreadable = [&](const std::string &what, const std::string &bytes) {
            const cli::LoadedImage got = load(bytes);
            check(got.status == cli::ImageLoadStatus::Undecodable && got.image.empty(), what + " is not read");
        };
        const std::array<std::pair<const char *, std::array<std::uint32_t, 3>>, 8> bad{{
            {"a missing red mask", {0, kByte1, kByte0}},
            {"a missing green mask", {kByte2, 0, kByte0}},
            {"a missing blue mask", {kByte2, kByte1, 0}},
            {"two colours in one byte", {kByte2, kByte2, kByte0}},
            {"masks that overlap", {0x00ffff00u, kByte1, kByte0}},
            {"a mask across two bytes", {0x0007f800u, kByte0, kByte3}},
            {"ten-bit masks", {0x3ff00000u, 0x000ffc00u, 0x000003ffu}},
            {"a mask in two pieces", {0x00f0000fu, kByte1, 0x000f00f0u}},
        }};
        for (const auto &[what, masks] : bad) {
            unreadable(what, maskedBmp(small, Masked{masks}));
        }
        // Only the stated header size differs from a file that is read: the masks and rows are where they were.
        for (const int header : {36, 44, 48}) {
            std::string odd = maskedBmp(small, Masked{});
            odd.replace(14, 4, littleEndian32(static_cast<std::uint32_t>(header)));
            unreadable("masks behind a " + std::to_string(header) + "-byte header", odd);
        }
        for (const int offset : {54, 65}) {
            Masked how;
            how.offset = offset;
            unreadable("rows that start inside the masks, at " + std::to_string(offset), maskedBmp(small, how));
        }
        const std::string whole = maskedBmp(small, Masked{});
        for (const std::size_t length : {std::size_t{33}, std::size_t{54}, std::size_t{65}, whole.size() - 1}) {
            unreadable("a masked BMP cut at " + std::to_string(length), whole.substr(0, length));
        }

        // From end to end, against the same colours saved as PNG.
        const cv::Mat colour = picture(640, 480);
        cv::imwrite((dir / "source.png").string(), colour);
        const Run fromPng = rse("embed --in masks/source.png --out masks/from-png.png --msg-block masks --json");
        const cv::Mat expected = cv::imread((dir / "from-png.png").string(), cv::IMREAD_UNCHANGED);
        check(fromPng.code == 0 && expected.type() == CV_8UC3, "the reference embeds", fromPng.out + fromPng.err);
        const std::array<std::pair<const char *, Masked>, 4> layouts{{
            {"standard", Masked{{kByte2, kByte1, kByte0}, 40, 3, 0, 0}},
            {"reversed", Masked{{kByte0, kByte1, kByte2}, 40, 3, 0, 0}},
            {"xbgr", Masked{{kByte1, kByte2, kByte3}, 52}},
            {"xrgb", Masked{{kByte3, kByte2, kByte1}, 40}},
        }};
        for (const auto &[name, how] : layouts) {
            const std::string in = std::string("masks/") + name + ".bmp";
            const std::string out = std::string("masks/") + name + ".png";
            writeBytes(gDir / in, maskedBmp(colour, how));
            const Run embed = rse("embed --in " + in + " --out " + out + " --msg-block masks --json");
            const cv::Mat marked = cv::imread((gDir / out).string(), cv::IMREAD_UNCHANGED);
            const bool same = embed.code == 0 && !marked.empty() && samePixels(marked, expected);
            check(same, std::string(name) + ": marked pixels are those of the same colours in a PNG",
                  embed.out + embed.err);
            char figure[64] = "";
            if (same) {
                std::snprintf(figure, sizeof figure, "\"snr\": %.2f",
                              roadscript::watermark::SNRRatio(colour, marked));
            }
            check(same && contains(embed.out, figure) && contains(fromPng.out, figure),
                  std::string(name) + ": signal-to-noise is measured against the source colours", embed.out + figure);
            writeBytes(dir / "again.bmp", maskedBmp(marked.empty() ? colour : marked, how));
            const Run extract = rse("extract --in masks/again.bmp");
            check(extract.code == 0 && contains(extract.out, "masks"),
                  std::string(name) + ": the message is recovered from the same layout", extract.out + extract.err);
            check(rse("verify --in masks/again.bmp").code == 0, std::string(name) + ": verify");
        }
        const Run info = rse("info --in masks/reversed.bmp --message hi --json");
        check(contains(info.out, "\"width\": 640") && contains(info.out, "\"fits\": true") &&
                  !contains(info.out, "input_unsupported"),
              "info reads a masked BMP", info.out);
        const Run toBmp = rse("embed --in masks/reversed.bmp --out masks/out.bmp --msg-block masks");
        check(toBmp.code == 0 && samePixels(cv::imread((dir / "out.bmp").string(), cv::IMREAD_UNCHANGED), expected),
              "written as BMP, the pixels are the same", toBmp.out + toBmp.err);
        writeBytes(dir / "w.rsx",
                   "embed {\n  in: \"masks/reversed.bmp\"\n  out: \"masks/flow.png\"\n  msg_block: \"masks\"\n}\n");
        const Run flow = rse("run masks/w.rsx");
        check(flow.code == 0 && samePixels(cv::imread((dir / "flow.png").string(), cv::IMREAD_UNCHANGED), expected),
              "a workflow gives the same pixels", flow.out + flow.err);

        // A refusal writes nothing, and the limits are still looked at first.
        writeBytes(dir / "bad.bmp", maskedBmp(colour, Masked{{kByte2, kByte2, kByte0}}));
        const Run refusedEmbed = rse("embed --in masks/bad.bmp --out masks/bad.png --msg-block masks --json");
        check(refusedEmbed.code != 0 && !fs::exists(dir / "bad.png") && contains(refusedEmbed.out, "colour masks") &&
                  contains(refusedEmbed.out, "\"error_code\": \"invalid_image\""),
              "embed refuses unusable masks and writes nothing", refusedEmbed.out);
        for (const std::string command : {"extract --in masks/bad.bmp", "verify --in masks/bad.bmp", "info --in masks/bad.bmp"}) {
            const Run r = rse(command);
            check(r.code != 0 && contains(r.err, "colour masks") && contains(r.err, "24-bit BMP"),
                  "unusable masks are explained: " + command, r.out + r.err);
        }

        // A V5 file without alpha, end to end: the same marked pixels and figure as the colours in a PNG.
        writeBytes(dir / "v5rgb.bmp", maskedBmp(colour, Masked{{kByte2, kByte1, kByte0}, 124}));
        const Run v5 = rse("embed --in masks/v5rgb.bmp --out masks/v5rgb.png --msg-block masks --json");
        check(v5.code == 0 && v5.err.empty() &&
                  samePixels(cv::imread((dir / "v5rgb.png").string(), cv::IMREAD_UNCHANGED), expected) &&
                  jsonValue(v5.out, "snr") == jsonValue(fromPng.out, "snr"),
              "a V5 BMP without alpha embeds as its colours do", v5.out + v5.err);
        check(contains(rse("embed --in masks/v5rgb.bmp --out masks/v5rgb.jpg --msg-block masks --json").out, "\"OK\""),
              "and needs no transparency warning for JPEG");

        check(contains(rse("embed --in masks/bad.bmp --out masks/bad.png --msg-block m --max-pixels 100 --json").out,
                       "limit_exceeded"),
              "the pixel limit speaks before the masks");
        check(noTemporaryFiles(dir), "no temporary files after mask tests");
    }

    // --- damaged transparency ------------------------------------------------------------------------------------------

    void testDamagedTransparency() {
        const fs::path dir = gDir / "trns";
        fs::create_directories(dir);
        const std::string note = "tRNS) is damaged or misplaced";
        const auto flagged = [&](const std::string &bytes) {
            writeBytes(dir / "f.png", bytes);
            return cli::inspectImage((dir / "f.png").string()).source.damagedTransparency;
        };
        const std::string value{'\0', '\x7f'};
        const std::array<std::pair<const char *, std::string>, 3> damaged{{
            {"a bad checksum", greyPng(8, transparentGrey(127, true))},
            {"a wrong length", greyPng(8, pngChunk("tRNS", value + "x"))},
            {"after the image data", greyPng(8, {}, pngChunk("tRNS", value))},
        }};
        for (const auto &[what, bytes] : damaged) {
            check(flagged(bytes), std::string("a tRNS chunk with ") + what + " is noticed");
            writeBytes(dir / "bad.png", bytes);
            const Run embed = rse("embed --in trns/bad.png --out trns/out.png --msg-block trns --overwrite --json");
            check(embed.code == 0 && contains(embed.err, note) && !contains(embed.out, "tRNS") &&
                      embed.out.rfind("{\n", 0) == 0 && fromFile("trns/out.png").channels() == 3,
                  std::string("embed warns on standard error: ") + what, embed.out + embed.err);
            const Run info = rse("info --in trns/bad.png --json");
            check(info.code == 0 && contains(info.err, note) && info.out.rfind("{\n", 0) == 0,
                  std::string("info warns: ") + what, info.out + info.err);
            const Run extract = rse("extract --in trns/out.png");
            check(extract.code == 0 && !contains(extract.err, note), "extraction needs no such warning", extract.err);
        }
        for (const auto &[what, bytes] : std::array<std::pair<const char *, std::string>, 3>{{
                 {"none", greyPng(8)},
                 {"a valid one", greyPng(8, transparentGrey(127))},
                 {"a damaged one and then a valid one", greyPng(8, transparentGrey(3, true) + transparentGrey(127))},
             }}) {
            check(!flagged(bytes), std::string("tRNS: ") + what + " is not flagged");
            writeBytes(dir / "good.png", bytes);
            const Run embed = rse("embed --in trns/good.png --out trns/good-out.png --msg-block trns --overwrite");
            check(embed.code == 0 && !contains(embed.err, note), std::string("no warning: ") + what, embed.err);
        }
        check(noTemporaryFiles(dir), "no temporary files after transparency tests");
    }

    // --- a source replaced while it is being processed ------------------------------------------------------------------

    // A PAM file stores red first and on its own scale, and the decoder leaves both that way. The expected picture of
    // each case is worked out here from the stored samples, and saved as a PNG to embed beside the PAM.
    void testPam() {
        const fs::path dir = gDir / "pam";
        fs::create_directories(dir);
        const int width = 640;
        const int height = 480;
        cv::Mat scene;
        cv::cvtColor(picture(width, height), scene, cv::COLOR_BGR2BGRA);
        // Full white and black, so that the top and bottom of every range are among the samples.
        cv::rectangle(scene, cv::Rect(width / 2, height / 2, 48, 48), cv::Scalar(255, 255, 255, 255), cv::FILLED);
        cv::rectangle(scene, cv::Rect(width / 2 + 48, height / 2, 48, 48), cv::Scalar(0, 0, 0, 255), cv::FILLED);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                scene.at<cv::Vec4b>(y, x)[3] = static_cast<unsigned char>(255 * x / (width - 1));
            }
        }
        struct Case {
            const char *name;
            int depth;
            int maximum;
            const char *type;
        };
        const Case cases[] = {{"rgb", 3, 255, "RGB"},          {"rgb-untyped", 3, 255, ""},
                              {"rgb-254", 3, 254, "RGB"},      {"rgb-100", 3, 100, "RGB"},
                              {"rgba", 4, 255, "RGB_ALPHA"},   {"rgba-31", 4, 31, "RGB_ALPHA"},
                              {"grey", 1, 255, "GRAYSCALE"},   {"grey-untyped", 1, 255, ""},
                              {"grey-100", 1, 100, "GRAYSCALE"}};
        for (const Case &c : cases) {
            std::string bytes = "P7\nWIDTH 640\nHEIGHT 480\nDEPTH " + std::to_string(c.depth) + "\nMAXVAL " +
                std::to_string(c.maximum) + "\n" + (*c.type ? "TUPLTYPE " + std::string(c.type) + "\n" : std::string()) +
                "ENDHDR\n";
            cv::Mat expected(height, width, CV_8UC(c.depth));
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const cv::Vec4b &bgra = scene.at<cv::Vec4b>(y, x);
                    // as a PAM stores them: red, green, blue, alpha, or one grey sample
                    const int full[4] = {c.depth == 1 ? bgra[1] : bgra[2], bgra[1], bgra[0], bgra[3]};
                    unsigned char *out = expected.ptr<unsigned char>(y) + x * c.depth;
                    for (int i = 0; i < c.depth; ++i) {
                        const int stored = (full[i] * c.maximum + 127) / 255;
                        bytes += static_cast<char>(stored);
                        out[c.depth >= 3 && i < 3 ? 2 - i : i] = static_cast<unsigned char>(stored * 255 / c.maximum);
                    }
                }
            }
            const std::string name = c.name;
            const std::string label = "PAM " + name + ": ";
            writeBytes(dir / (name + ".pam"), bytes);
            cv::imwrite((dir / (name + ".png")).string(), expected);

            const cli::LoadedImage loaded = cli::loadOrientedImage((dir / (name + ".pam")).string());
            check(loaded.status == cli::ImageLoadStatus::Ok && loaded.image.type() == expected.type() &&
                      cv::norm(loaded.image, expected, cv::NORM_INF) == 0,
                  label + "every sample is read where it belongs, at full range");

            const auto embed = [&](const std::string &source, const std::string &output) {
                return rse("embed --in pam/" + source + " --out pam/" + output + " --message 'pam payload' --json");
            };
            const Run fromPam = embed(name + ".pam", name + "-a.png");
            const Run fromPng = embed(name + ".png", name + "-b.png");
            check(fromPam.code == 0 && fromPng.code == 0, label + "embeds as its PNG does", fromPam.out + fromPng.out);
            check(!jsonValue(fromPam.out, "snr").empty() &&
                      jsonValue(fromPam.out, "snr") == jsonValue(fromPng.out, "snr") &&
                      jsonValue(fromPam.out, "width") == "640" && jsonValue(fromPam.out, "height") == "480",
                  label + "same SNR and size as its PNG", fromPam.out + fromPng.out);
            const cv::Mat a = cv::imread((dir / (name + "-a.png")).string(), cv::IMREAD_UNCHANGED);
            const cv::Mat b = cv::imread((dir / (name + "-b.png")).string(), cv::IMREAD_UNCHANGED);
            check(!a.empty() && a.type() == b.type() && a.size() == b.size() && cv::norm(a, b, cv::NORM_INF) == 0,
                  label + "the same output pixels as from its PNG");
            if (c.depth == 4 && !a.empty() && a.channels() == 4) {
                cv::Mat alphaOut;
                cv::Mat alphaIn;
                cv::extractChannel(a, alphaOut, 3);
                cv::extractChannel(expected, alphaIn, 3);
                check(cv::norm(alphaOut, alphaIn, cv::NORM_INF) == 0, label + "alpha kept exactly");
            }
            const Run back = rse("extract --in pam/" + name + "-a.png --json");
            check(back.code == 0 && contains(back.out, "pam payload"), label + "message recovered", back.out);
        }

        // A sample above the declared maximum counts as the maximum, as it does in a text-format PNM.
        writeBytes(dir / "above.pam", "P7\nWIDTH 2\nHEIGHT 1\nDEPTH 1\nMAXVAL 100\nENDHDR\n" + std::string({'\x64', '\xc8'}));
        const cli::LoadedImage above = cli::loadOrientedImage((dir / "above.pam").string());
        check(above.status == cli::ImageLoadStatus::Ok && above.image.type() == CV_8UC1 &&
                  above.image.at<unsigned char>(0, 0) == 255 && above.image.at<unsigned char>(0, 1) == 255,
              "a PAM sample above its maximum is full, not wrapped round");

        writeBytes(dir / "above-large.pam", "P7\nWIDTH 640\nHEIGHT 480\nDEPTH 1\nMAXVAL 100\nENDHDR\n" +
                                                std::string(static_cast<std::size_t>(width) * height, '\xc8'));
        const Run warned = rse("extract --in pam/above-large.pam");
        check(contains(warned.err, "above the maximum"), "a PAM with samples above its maximum warns too", warned.err);

        // Refused as before: two channels, and four without a tuple type, which the decoder cannot place. Refused now:
        // a maximum of 1, which the decoder reads as packed bits.
        writeBytes(dir / "rgba-untyped.pam", "P7\nWIDTH 640\nHEIGHT 480\nDEPTH 4\nMAXVAL 255\nENDHDR\n" +
                                                 std::string(static_cast<std::size_t>(width) * height * 4, '\x60'));
        const Run four = rse("embed --in pam/rgba-untyped.pam --out pam/no.png --message m --json");
        check(four.code == 1 && contains(four.out, "invalid_image"), "an untyped four-channel PAM is still refused",
              four.out);
        writeBytes(dir / "grey-alpha.pam", "P7\nWIDTH 640\nHEIGHT 480\nDEPTH 2\nMAXVAL 255\nTUPLTYPE GRAYSCALE_ALPHA\n"
                                           "ENDHDR\n" + std::string(static_cast<std::size_t>(width) * height * 2, '\x60'));
        writeBytes(dir / "one-bit.pam", "P7\nWIDTH 640\nHEIGHT 480\nDEPTH 1\nMAXVAL 1\nTUPLTYPE BLACKANDWHITE\nENDHDR\n" +
                                            std::string(static_cast<std::size_t>(width) * height, '\x01'));
        const Run two = rse("embed --in pam/grey-alpha.pam --out pam/no.png --message m --json");
        check(two.code == 1 && contains(two.out, "invalid_image"), "a two-channel PAM is still refused", two.out);
        for (const char *command : {"info", "embed --out pam/no.png --message m", "extract", "verify"}) {
            const Run r = rse(std::string(command) + " --in pam/one-bit.pam --json");
            check(r.code == 1 && contains(r.out, "invalid_image") && contains(r.out, "maximum value of 1"),
                  "a one-bit PAM is refused by " + std::string(command), r.out);
        }
        check(cli::loadOrientedImage((dir / "one-bit.pam").string()).status == cli::ImageLoadStatus::Undecodable,
              "the loader does not decode a one-bit PAM");
        check(!fs::exists(dir / "no.png"), "nothing is written for a refused PAM");
    }

    std::string pnmHeader(int kind, int width, int height, int maximum) {
        return "P" + std::to_string(kind) + "\n" + std::to_string(width) + " " + std::to_string(height) + "\n" +
            std::to_string(maximum) + "\n";
    }

    // Samples as a binary or a text PNM stores them.
    std::string pnmSamples(int kind, const std::vector<int> &samples) {
        std::string out;
        for (const int sample : samples) {
            if (kind >= 5) {
                out += static_cast<char>(sample);
            } else {
                out += std::to_string(sample) + "\n";
            }
        }
        return out;
    }

    // The decoder scales text-format PGM and PPM to 0..255 itself, rounding down, and takes a sample above the maximum
    // as the maximum. It hands binary ones over as stored, so the loader does the same to them.
    void testPnmRange() {
        const fs::path dir = gDir / "pnm";
        fs::create_directories(dir);
        const auto load = [&](const std::string &name, const std::string &bytes) {
            writeBytes(dir / name, bytes);
            return cli::loadOrientedImage((dir / name).string());
        };
        const auto reads = [](const cli::LoadedImage &loaded, const cv::Mat &expected) {
            return loaded.status == cli::ImageLoadStatus::Ok && loaded.image.type() == expected.type() &&
                loaded.image.size() == expected.size() && cv::norm(loaded.image, expected, cv::NORM_INF) == 0;
        };

        // Every 8-bit maximum against every byte value, so every rounding boundary and every sample past the maximum.
        std::string wrong;
        for (int maximum = 1; maximum <= 255 && wrong.empty(); ++maximum) {
            std::vector<int> values(256);
            cv::Mat expected(1, 256, CV_8UC1);
            for (int v = 0; v < 256; ++v) {
                values[v] = v;
                expected.at<unsigned char>(0, v) = static_cast<unsigned char>(std::min(v, maximum) * 255 / maximum);
            }
            const cli::LoadedImage binary = load("all.pgm", pnmHeader(5, 256, 1, maximum) + pnmSamples(5, values));
            const cli::LoadedImage text = load("all-text.pgm", pnmHeader(2, 256, 1, maximum) + pnmSamples(2, values));
            if (!reads(binary, expected) || !reads(text, expected) ||
                binary.samplesAboveMaximum != (maximum < 255) || text.samplesAboveMaximum) {
                wrong = "maximum " + std::to_string(maximum);
            }
        }
        check(wrong.empty(), "every maximum from 1 to 255 reads every byte value alike from binary and text PGM", wrong);

        // Values worked out by hand: black, the first step, either side of half, the step below the top, and the top.
        struct Table {
            int maximum;
            std::vector<int> stored;
            std::vector<int> read;
        };
        const Table tables[] = {{1, {0, 1}, {0, 255}},
                                {2, {0, 1, 2}, {0, 127, 255}},
                                {15, {0, 1, 7, 8, 14, 15}, {0, 17, 119, 136, 238, 255}},
                                {63, {0, 1, 31, 32, 62, 63}, {0, 4, 125, 129, 250, 255}},
                                {100, {0, 1, 50, 99, 100}, {0, 2, 127, 252, 255}},
                                {127, {0, 1, 63, 64, 126, 127}, {0, 2, 126, 128, 252, 255}},
                                {254, {0, 1, 127, 128, 253, 254}, {0, 1, 127, 128, 253, 255}},
                                {255, {0, 1, 127, 128, 254, 255}, {0, 1, 127, 128, 254, 255}}};
        for (const Table &table : tables) {
            const int width = static_cast<int>(table.stored.size());
            cv::Mat grey(1, width, CV_8UC1);
            // Colour: red takes the value, green the one before it, blue the one before that; decoded blue first.
            cv::Mat colour(1, width, CV_8UC3);
            std::vector<int> triples;
            for (int x = 0; x < width; ++x) {
                grey.at<unsigned char>(0, x) = static_cast<unsigned char>(table.read[x]);
                for (int c = 0; c < 3; ++c) {
                    const int index = (x + width - c) % width;
                    triples.push_back(table.stored[index]);
                    colour.at<cv::Vec3b>(0, x)[2 - c] = static_cast<unsigned char>(table.read[index]);
                }
            }
            for (const int kind : {2, 3, 5, 6}) {
                const bool isColour = kind == 3 || kind == 6;
                const cli::LoadedImage loaded = load("table.pnm", pnmHeader(kind, width, 1, table.maximum) +
                                                         pnmSamples(kind, isColour ? triples : table.stored));
                check(reads(loaded, isColour ? colour : grey) && !loaded.samplesAboveMaximum,
                      "P" + std::to_string(kind) + " with a maximum of " + std::to_string(table.maximum) +
                          " is read at full range");
            }
        }

        // The maximum is found past comments and leading zeros, and samples that look like blank space are samples.
        cv::Mat spaced(1, 4, CV_8UC1);
        const unsigned char scaled[] = {25, 81, 33, 255};
        std::copy(scaled, scaled + 4, spaced.ptr<unsigned char>(0));
        check(reads(load("header.pgm", "P5\n# one\n4 1\n# two\r0100\n" + pnmSamples(5, {10, 32, 13, 100})), spaced),
              "a binary PGM maximum behind comments and leading zeros is used");

        // PBM has no maximum: 1 is black.
        cv::Mat bits(1, 8, CV_8UC1);
        for (int x = 0; x < 8; ++x) {
            bits.at<unsigned char>(0, x) = x % 2 == 0 ? 0 : 255;
        }
        check(reads(load("text.pbm", "P1\n8 1\n1 0 1 0 1 0 1 0\n"), bits) &&
                  reads(load("binary.pbm", "P4\n8 1\n\xaa"), bits),
              "PBM is read as before");

        // Whole pictures: a PGM or PPM embeds exactly as a PNG of the same picture.
        const int width = 640;
        const int height = 480;
        cv::Mat scene = picture(width, height);
        cv::rectangle(scene, cv::Rect(width / 2, height / 2, 48, 48), cv::Scalar(255, 255, 255), cv::FILLED);
        cv::rectangle(scene, cv::Rect(width / 2 + 48, height / 2, 48, 48), cv::Scalar(0, 0, 0), cv::FILLED);
        for (const int maximum : {15, 63, 100, 127, 254, 255}) {
            for (const int kind : {5, 6}) {
                const int channels = kind == 6 ? 3 : 1;
                std::vector<int> samples;
                cv::Mat expected(height, width, CV_8UC(channels));
                for (int y = 0; y < height; ++y) {
                    for (int x = 0; x < width; ++x) {
                        const cv::Vec3b &bgr = scene.at<cv::Vec3b>(y, x);
                        for (int c = 0; c < channels; ++c) {
                            const int full = channels == 1 ? bgr[1] : bgr[2 - c]; // red first
                            const int stored = (full * maximum + 127) / 255;
                            samples.push_back(stored);
                            expected.ptr<unsigned char>(y)[x * channels + (channels == 1 ? 0 : 2 - c)] =
                                static_cast<unsigned char>(stored * 255 / maximum);
                        }
                    }
                }
                const std::string name = "p" + std::to_string(kind) + "-" + std::to_string(maximum);
                const std::string label = "P" + std::to_string(kind) + " maximum " + std::to_string(maximum) + ": ";
                const cli::LoadedImage loaded = load(name + ".pnm", pnmHeader(kind, width, height, maximum) +
                                                                        pnmSamples(kind, samples));
                check(reads(loaded, expected), label + "every sample of the picture is read at full range");
                cv::imwrite((dir / (name + ".png")).string(), expected);
                const auto embed = [&](const std::string &source, const std::string &output) {
                    return rse("embed --in pnm/" + source + " --out pnm/" + output + " --message 'pnm payload' --json");
                };
                const Run fromPnm = embed(name + ".pnm", name + "-a.png");
                const Run fromPng = embed(name + ".png", name + "-b.png");
                check(fromPnm.code == 0 && fromPng.code == 0 && !contains(fromPnm.err, "above the maximum"),
                      label + "embeds as its PNG does, without a warning", fromPnm.out + fromPnm.err + fromPng.out);
                check(!jsonValue(fromPnm.out, "snr").empty() &&
                          jsonValue(fromPnm.out, "snr") == jsonValue(fromPng.out, "snr") &&
                          jsonValue(fromPnm.out, "width") == "640" && jsonValue(fromPnm.out, "height") == "480",
                      label + "same SNR and size as its PNG", fromPnm.out + fromPng.out);
                const cv::Mat a = cv::imread((dir / (name + "-a.png")).string(), cv::IMREAD_UNCHANGED);
                const cv::Mat b = cv::imread((dir / (name + "-b.png")).string(), cv::IMREAD_UNCHANGED);
                check(!a.empty() && a.type() == CV_8UC3 && b.type() == CV_8UC3 && a.size() == b.size() &&
                          cv::norm(a, b, cv::NORM_INF) == 0,
                      label + "the same output pixels as from its PNG, without alpha");
                const Run back = rse("extract --in pnm/" + name + "-a.png --json");
                check(back.code == 0 && contains(back.out, "pnm payload"), label + "message recovered", back.out);
            }
        }

        // A sample above the maximum is read as the maximum, and the command says so.
        for (const int kind : {5, 6}) {
            std::string bytes = pnmHeader(kind, width, height, 100);
            for (int i = 0; i < width * height * (kind == 6 ? 3 : 1); ++i) {
                bytes += static_cast<char>(i % 997 == 0 ? 200 : 20 + (i * 7 + i / width) % 80);
            }
            writeBytes(dir / "above.pnm", bytes);
            const std::string label = "P" + std::to_string(kind) + " with samples above its maximum: ";
            const Run made = rse("embed --in pnm/above.pnm --out pnm/above.png --message m --overwrite --json");
            check(made.code == 0 && contains(made.err, "above the maximum") && !contains(made.out, "above the maximum"),
                  label + "embed warns on standard error", made.out + made.err);
            for (const char *command : {"extract", "verify"}) {
                const Run r = rse(std::string(command) + " --in pnm/above.pnm");
                check(contains(r.err, "above the maximum"), label + command + " warns", r.err);
            }
        }

        // 16-bit samples are not supported, and a header the decoder refuses is not read.
        for (const int maximum : {256, 1023, 65535}) {
            writeBytes(dir / "deep.ppm",
                       pnmHeader(6, width, height, maximum) + std::string(width * height * 6, '\x01'));
            for (const char *command : {"embed --out pnm/deep.png --message m", "extract", "verify"}) {
                const Run r = rse(std::string(command) + " --in pnm/deep.ppm --json");
                check(r.code == 1 && contains(r.out, "invalid_image") && !fs::exists(dir / "deep.png"),
                      "a maximum of " + std::to_string(maximum) + " is refused by " + command, r.out);
            }
        }
        for (const int maximum : {0, 65536}) {
            writeBytes(dir / "bad.pgm", pnmHeader(5, 4, 1, maximum) + "abcd");
            const Run r = rse("embed --in pnm/bad.pgm --out pnm/bad.png --message m --json");
            check(r.code == 1 && contains(r.out, "invalid_image") && !fs::exists(dir / "bad.png"),
                  "a maximum of " + std::to_string(maximum) + " is refused", r.out);
        }
        writeBytes(dir / "limit.ppm", pnmHeader(6, width, height, 100) + std::string(width * height * 3, '\x32'));
        const Run limited = rse("embed --in pnm/limit.ppm --out pnm/limit.png --message m --max-pixels 1000 --json");
        check(limited.code == 1 && contains(limited.out, "limit_exceeded") && !fs::exists(dir / "limit.png"),
              "a pixel limit applies to a low-range PPM before it is read", limited.out);
    }

    void testSourceReplacement() {
        const fs::path dir = gDir / "source";
        fs::create_directories(dir);
        const fs::path a = dir / "a.bmp";
        const fs::path b = dir / "b.bmp";
        const auto fresh = [&] {
            fs::remove(a);
            fs::remove(b);
            cv::imwrite(a.string(), picture(640, 480));
            cv::imwrite(b.string(), cv::Mat(480, 640, CV_8UC3, cv::Scalar(9, 8, 7))); // same size and length
        };
        const auto status = [](const cli::ImageInspection &header) { return cli::loadOrientedImage(header).status; };

        fresh();
        check(fs::file_size(a) == fs::file_size(b), "the two pictures have the same length");
        cli::ImageInspection header = cli::inspectImage(a.string());
        check(status(header) == cli::ImageLoadStatus::Ok && status(header) == cli::ImageLoadStatus::Ok,
              "an untouched file loads, more than once");

        const auto written = fs::last_write_time(a);
        fs::last_write_time(b, written);
        fs::rename(b, a);
        check(fs::last_write_time(a) == written && status(header) == cli::ImageLoadStatus::Inconsistent,
              "another file of the same length and time under the same name is not used");

        fresh();
        header = cli::inspectImage(a.string());
        const auto before = fs::last_write_time(a);
        writeBytes(a, readBytes(b)); // the same file, written over
        fs::last_write_time(a, before);
        check(status(header) == cli::ImageLoadStatus::Inconsistent,
              "a file rewritten in place with its old time put back is not used");

        fresh();
        const fs::path link = dir / "link.bmp";
        fs::remove(link);
        fs::create_symlink("a.bmp", link);
        header = cli::inspectImage(link.string());
        check(status(header) == cli::ImageLoadStatus::Ok, "a link to an untouched file loads");
        fs::last_write_time(b, fs::last_write_time(a));
        fs::remove(link);
        fs::create_symlink("b.bmp", link);
        check(status(header) == cli::ImageLoadStatus::Inconsistent, "a link that now leads elsewhere is not used");
        const Run viaLink = rse("embed --in source/link.bmp --out source/out.png --msg-block link");
        check(viaLink.code == 0, "embed reads through a link as before", viaLink.err);
    }

    // --- checks before decoding ----------------------------------------------------------------------------------------

    void testPreflight() {
        const int w = 400, h = 300;
        const cv::Mat colour = picture(w, h);
        const std::vector<std::string> names{"p.png", "p.jpg", "p.webp", "p.bmp", "p.ppm", "p.pam"};
        for (const std::string &name : names) {
            std::vector<int> options;
            if (name == "p.pam") options = {cv::IMWRITE_PAM_TUPLETYPE, cv::IMWRITE_PAM_FORMAT_RGB};
            cv::imwrite((gDir / name).string(), colour, options);
        }
        // Orientation 6: stored 400 x 300, seen 300 x 400. Limits apply to what is seen.
        writeBytes(gDir / "p-turned.jpg", withExif(".jpg", encode(".jpg", colour), 6, w, h, false));

        const auto refused = [](const Run &r) { return r.code == 1 && contains(r.out, "\"error_code\": \"limit_exceeded\""); };
        const auto accepted = [](const Run &r) { return !contains(r.out, "limit_exceeded") && !contains(r.out, "invalid_image"); };
        const auto command = [](const std::string &verb, const std::string &in, const std::string &limit) {
            return verb + " --in " + in + (verb == "embed" ? " --out p-out.png --overwrite --msg-block m" : "") + " " + limit +
                " --json";
        };
        for (const std::string &name : names) {
            for (const std::string verb : {"info", "embed", "extract", "verify"}) {
                const std::string label = verb + " " + name;
                check(refused(rse(command(verb, name, "--max-pixels 119999"))), label + ": refused one pixel over");
                check(accepted(rse(command(verb, name, "--max-pixels 120000"))), label + ": accepted at the limit");
                check(accepted(rse(command(verb, name, "--max-pixels 120001"))), label + ": accepted under the limit");
            }
        }
        check(refused(rse("info --in p.png --max-width 399 --json")) && accepted(rse("info --in p.png --max-width 400 --json")) &&
                  refused(rse("info --in p.png --max-height 299 --json")) &&
                  accepted(rse("info --in p.png --max-height 300 --json")),
              "width and height limits at their boundaries");
        check(refused(rse("info --in p-turned.jpg --max-width 299 --json")) &&
                  accepted(rse("info --in p-turned.jpg --max-width 300 --json")) &&
                  refused(rse("info --in p-turned.jpg --max-height 399 --json")) &&
                  accepted(rse("info --in p-turned.jpg --max-height 400 --json")),
              "limits apply to the picture as it is seen");

        // Refused from the header: the pixel data is missing or unreadable, so a decoder could not have got this far.
        const std::string png = readBytes(gDir / "p.png");
        writeBytes(gDir / "p-cut.png", png.substr(0, 60));
        writeBytes(gDir / "p-cut.jpg", readBytes(gDir / "p.jpg").substr(0, 400));
        writeBytes(gDir / "p-cut.bmp", readBytes(gDir / "p.bmp").substr(0, 60));
        writeBytes(gDir / "p-cut.ppm", readBytes(gDir / "p.ppm").substr(0, 30));
        writeBytes(gDir / "p-huge.png", handPng(100000, 100000, 8, 2, "x"));
        for (const std::string name : {"p-cut.png", "p-cut.bmp", "p-cut.ppm", "p-huge.png"}) {
            check(refused(rse("extract --in " + name + " --max-pixels 1000 --json")),
                  name + ": over the limit without decoding");
        }
        check(refused(rse("extract --in p-cut.jpg --max-pixels 1000 --json")), "cut JPEG: over the limit without decoding");
        check(contains(rse("extract --in p-cut.png --max-pixels 120000 --json").out, "invalid_image"),
              "the same cut file within the limit is refused by the decoder");
        check(contains(rse("info --in p-huge.png --json").out, "\"error_code\": \"image_too_large\""),
              "without a limit the decoder's own refusal is as before");
        check(refused(shell("OPENCV_IO_MAX_IMAGE_PIXELS=1000000000000 " + quote(gBinary) +
                            " info --in p-huge.png --max-pixels 1000 --json")),
              "the limit does not depend on the decoder's environment setting");
        const Run human = rse("embed --in p-huge.png --out p-huge-out.png --msg-block m --max-pixels 1000");
        check(human.code == 1 && contains(human.err, "Set by") && contains(human.err, "10,000,000,000 pixels") &&
                  !fs::exists(gDir / "p-huge-out.png"),
              "the diagnostic gives the size and the flag", human.err);

        // With a limit set, a header without a usable size is not decoded.
        writeBytes(gDir / "p-nosize.ppm", "P6\nabc\n");
        const Run nosize = rse("info --in p-nosize.ppm --max-pixels 1000");
        check(nosize.code == 1 && contains(nosize.err, "not a readable image") &&
                  contains(nosize.err, "size limit could not be checked. Nothing was decoded."),
              "an unreadable header with a limit says so", nosize.err);
        const Run nolimit = rse("info --in p-nosize.ppm");
        check(nolimit.code == 1 && contains(nolimit.err, "not a readable image") && !contains(nolimit.err, "size limit"),
              "without a limit the diagnostic is as before", nolimit.err);
        writeBytes(gDir / "p-text.png", "plain text that is long enough to be looked at by every one of the readers");
        check(contains(rse("info --in p-text.png --max-pixels 10 --json").out, "invalid_image"),
              "a file that is no image stays invalid_image with a limit");
        check(contains(rse("info --in p-absent.png --max-pixels 10 --json").out, "input_not_found"),
              "a missing file is still reported as missing");

        // Representations the CLI does not handle are refused from the header, with the messages used before.
        cv::Mat deep;
        picture(600, 500).convertTo(deep, CV_16U, 257);
        cv::imwrite((gDir / "p-deep.png").string(), deep);
        writeBytes(gDir / "p-deep-cut.png", readBytes(gDir / "p-deep.png").substr(0, 60));
        writeBytes(gDir / "p-ga.pam", "P7\nWIDTH 600\nHEIGHT 500\nDEPTH 2\nMAXVAL 255\nENDHDR\n");
        for (const std::string name : {"p-deep.png", "p-deep-cut.png"}) {
            const Run e = rse("embed --in " + name + " --out p-deep-out.png --msg-block m --json");
            check(contains(e.out, "\"error_code\": \"invalid_image\"") &&
                      contains(e.out, "unsupported image format (8-bit grayscale, color or color with alpha only)"),
                  name + ": embed refuses 16-bit input", e.out);
            for (const std::string verb : {"extract", "verify"}) {
                const Run r = rse(verb + " --in " + name + " --json");
                check(contains(r.out, "\"error_code\": \"invalid_image\"") && contains(r.out, "unsupported image format"),
                      name + ": " + verb + " refuses 16-bit input", r.out);
            }
        }
        check(contains(rse("extract --in p-deep.png --max-pixels 10 --json").out, "limit_exceeded"),
              "a limit speaks before the sample depth");
        check(contains(rse("embed --in p-deep.png --out p-deep-out.png --msg-block " + std::string(3000, 'x') + " --json").out,
                       "invalid_image"),
              "what the picture is comes before how long a message it could hold");
        check(contains(rse("embed --in p-deep.png --out p-deep-out.png --msg-block long --max-message-bytes 3 --json").out,
                       "limit_exceeded"),
              "the message limit that was set still comes first");
        check(rse("info --in p-deep.png --json").code == 0, "info still describes a 16-bit picture");

        // In a workflow every source is checked before it is decoded; earlier outputs stay.
        const fs::path dir = gDir / "pflow";
        fs::create_directories(dir);
        cv::imwrite((dir / "small.png").string(), picture(320, 240));
        cv::imwrite((dir / "large.png").string(), picture(640, 480));
        writeBytes(dir / "large-cut.png", readBytes(dir / "large.png").substr(0, 60));
        const auto step = [](const std::string &in, const std::string &out) {
            return "embed {\n  in: \"" + in + "\"\n  out: \"" + out + "\"\n  msg_block: \"m\"\n  max_pixels: 100000\n}\n";
        };
        writeBytes(dir / "limit.rsx", step("pflow/small.png", "pflow/one.png") + step("pflow/large-cut.png", "pflow/two.png"));
        const Run flow = rse("run pflow/limit.rsx");
        check(flow.code == 1 && contains(flow.err, "max-pixels") && fs::exists(dir / "one.png") && !fs::exists(dir / "two.png"),
              "workflow applies the limit before decoding and keeps earlier outputs", flow.out + flow.err);
        const Run dry = rse("run pflow/limit.rsx --dry-run --overwrite");
        check(dry.code == 0, "dry run does not inspect source pictures", dry.out + dry.err);

        // What the header said no longer applies if the file is not the one that was read.
        cli::ImageInspection header = cli::inspectImage((gDir / "p.png").string());
        check(cli::loadOrientedImage(header).status == cli::ImageLoadStatus::Ok, "an inspected picture loads");
        cli::ImageInspection wrong = header;
        wrong.source.size = cli::ImageSize{10, 10};
        check(cli::loadOrientedImage(wrong).status == cli::ImageLoadStatus::Inconsistent &&
                  cli::loadOrientedImage(wrong).image.empty(),
              "a picture of another size than its header is not used");
        // Same picture size, so only the file's own length or time can show that it was written again.
        const fs::path again = gDir / "p.png";
        const auto written = fs::last_write_time(again);
        std::ofstream(again, std::ios::binary | std::ios::app) << 'x'; // the decoder ignores what follows the picture
        fs::last_write_time(again, written);
        check(cli::loadOrientedImage(header).status == cli::ImageLoadStatus::Inconsistent,
              "a file whose length changed after inspection is not used");
        header = cli::inspectImage(again.string());
        fs::last_write_time(again, fs::last_write_time(again) + std::chrono::seconds(5));
        check(cli::loadOrientedImage(header).status == cli::ImageLoadStatus::Inconsistent,
              "a file written again after inspection is not used");
        check(noTemporaryFiles(gDir), "no temporary files after preflight tests");
    }
} // namespace

int main(int argc, char **argv) {
    const char *fromEnvironment = std::getenv("RSE_BIN");
    gBinary = fromEnvironment != nullptr
        ? fromEnvironment
        : (fs::absolute(fs::path(argc > 0 ? argv[0] : ".")).parent_path() / "rse").string();
    if (!fs::exists(gBinary)) {
        std::cerr << "[FAIL] rse binary not found: " << gBinary << "\n";
        return 1;
    }
    gBinary = fs::absolute(gBinary).string();
    gDir = fs::temp_directory_path() / ("rse-integrity-" + std::to_string(::getpid()));
    fs::remove_all(gDir);
    fs::create_directories(gDir);

    testSignalToNoise();
    testVerification();
    testChannels();
    testGreyTransparency();
    testHiddenColour();
    testOrientation();
    testPresentationFormats();
    testTerminalSafety();
    testFileSafety();
    testPam();
    testPnmRange();
    testIncompleteJpeg();
    testWorkflows();
    testHeaderInspection();
    testPreflight();
    testUnsupportedPixels();
    testOs2Bmp();
    testBmpMasks();
    testDamagedTransparency();
    testSourceReplacement();

    fs::remove_all(gDir);
    std::cout << "cli integrity: " << (gChecks - gFailures) << "/" << gChecks << " checks passed\n";
    return gFailures == 0 ? 0 : 1;
}
