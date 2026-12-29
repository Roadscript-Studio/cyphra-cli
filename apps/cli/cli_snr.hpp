#pragma once

#include <opencv2/core/mat.hpp>

namespace roadscript::cli {
    // Signal-to-noise ratio, in dB, of `marked` against `original` over the three color channels. It is the figure
    // roadscript::watermark::SNRRatio gives for 3-channel copies of the two images, computed from the pixels in place,
    // so its memory use does not grow with the image.
    //
    // Both images are 8-bit with 1, 3 or 4 channels and have the same size; gray counts as three equal channels and
    // alpha is ignored. Returns +infinity when the images do not differ. Throws std::runtime_error otherwise.
    double signalToNoiseDb(const cv::Mat &original, const cv::Mat &marked);
}
