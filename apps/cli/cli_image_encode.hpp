#pragma once

#include <opencv2/core.hpp>

#include <string>
#include <vector>

// The one place the CLI turns pixels into an image file's bytes. It is a unit of its own so that the failure of an
// encoder, which no picture that passes the checks can be made to cause, can be tested by linking another in its place.
namespace roadscript::cli {
    enum class EncodeResult {
        Encoded,
        OutOfMemory,
        Failed, // the encoder could not produce the file
    };

    // Encodes `image` in the format `extension` (with the dot) names, into `encoded`.
    EncodeResult encodeImage(const std::string &extension, const cv::Mat &image, const std::vector<int> &options,
                             std::vector<unsigned char> &encoded);
} // namespace roadscript::cli
