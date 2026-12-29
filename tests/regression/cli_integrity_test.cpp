// Processing integrity and file safety: verified embedding, EXIF orientation, terminal safety, transactional output
// and path collisions. Runs the `rse` binary next to this test (or the path in RSE_BIN) on synthetic images.

#include "apps/cli/cli_file_safety.hpp"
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
            // The PNG library may note the chunk on standard error; the CLI claims no transparency.
            check(r.code == 0 && !contains(r.err, "transparency") &&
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

        // A supported encoder that refuses the picture, after the watermark has been made: WebP holds at most 16383
        // pixels a side and JPEG 65500.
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
    testIncompleteJpeg();
    testWorkflows();

    fs::remove_all(gDir);
    std::cout << "cli integrity: " << (gChecks - gFailures) << "/" << gChecks << " checks passed\n";
    return gFailures == 0 ? 0 : 1;
}
