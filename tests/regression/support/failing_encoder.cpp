// Test only, for cli_encoder_failure_test.py: link this in place of apps/cli/cli_image_encode.cpp to make an `rse`
// whose encoder always fails. It is not part of any build of the CLI, and `rse` has no switch that does this.
#include "apps/cli/cli_image_encode.hpp"

namespace roadscript::cli {
    EncodeResult encodeImage(const std::string &, const cv::Mat &, const std::vector<int> &,
                             std::vector<unsigned char> &encoded) {
        encoded.assign(64, 0x2a); // the start of a file, which must never be written anywhere
        return EncodeResult::Failed;
    }
} // namespace roadscript::cli
