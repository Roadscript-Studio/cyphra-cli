#include "cli_image_encode.hpp"

#include "cli_failure.hpp"

#include <opencv2/imgcodecs.hpp>

#include <cerrno>

namespace roadscript::cli {
    EncodeResult encodeImage(const std::string &extension, const cv::Mat &image, const std::vector<int> &options,
                             std::vector<unsigned char> &encoded) {
        bool accepted = false;
        // errno tells a refused allocation inside a codec library, which the failure hooks do not see, apart from a
        // picture that the encoder cannot hold.
        errno = 0;
        try {
            accepted = cv::imencode(extension, image, encoded, options);
        } catch (const cv::Exception &e) {
            if (e.code == cv::Error::StsNoMem || mentionsAllocationFailure(e.what())) {
                return EncodeResult::OutOfMemory;
            }
        }
        const bool succeeded = accepted && !encoded.empty();
        if (allocationFailed() || (!succeeded && errno == ENOMEM)) {
            return EncodeResult::OutOfMemory;
        }
        return succeeded ? EncodeResult::Encoded : EncodeResult::Failed;
    }
} // namespace roadscript::cli
