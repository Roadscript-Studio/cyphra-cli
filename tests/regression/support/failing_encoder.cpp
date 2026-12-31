// Test only, for cli_encoder_failure_test.py: link this in place of apps/cli/cli_image_encode.cpp to make an `rse`
// whose encoder the test controls. It is not part of any build of the CLI, and `rse` has no switch that does this.
//
// The encoder fails unless the test says otherwise:
//   RSE_TEST_ENCODER=encode       it encodes the picture it was given, as the real one does
//   RSE_TEST_ENCODER=file:<path>  it "encodes" into that file's bytes, whatever picture it was given
//   RSE_TEST_ENCODER_SEEN=<path>  the pixels it was given are written there, row by row, in memory order
#include "apps/cli/cli_image_encode.hpp"

#include <opencv2/imgcodecs.hpp>

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string_view>

namespace roadscript::cli {
    EncodeResult encodeImage(const std::string &extension, const cv::Mat &image, const std::vector<int> &options,
                             std::vector<unsigned char> &encoded) {
        if (const char *seen = std::getenv("RSE_TEST_ENCODER_SEEN")) {
            std::ofstream out(seen, std::ios::binary);
            for (int y = 0; y < image.rows; ++y) {
                out.write(reinterpret_cast<const char *>(image.ptr(y)),
                          static_cast<std::streamsize>(image.cols * image.elemSize()));
            }
        }
        const char *mode = std::getenv("RSE_TEST_ENCODER");
        const std::string_view wanted = mode ? mode : "";
        if (wanted == "encode") {
            return cv::imencode(extension, image, encoded, options) ? EncodeResult::Encoded : EncodeResult::Failed;
        }
        if (wanted.starts_with("file:")) {
            std::ifstream in(std::string(wanted.substr(5)), std::ios::binary);
            encoded.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            return encoded.empty() ? EncodeResult::Failed : EncodeResult::Encoded;
        }
        encoded.assign(64, 0x2a); // the start of a file, which must never be written anywhere
        return EncodeResult::Failed;
    }
} // namespace roadscript::cli
