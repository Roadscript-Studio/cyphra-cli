#pragma once

#include <opencv2/core.hpp>

#include <string>

// The one way the CLI reads pictures. Pixels are returned as the picture is meant to be seen: a recorded EXIF
// orientation (JPEG APP1, PNG eXIf, WebP EXIF) is applied exactly once. Images the CLI writes carry no EXIF data,
// so reading them back never rotates them again.
namespace roadscript::cli {
    enum class ImageLoadStatus {
        Ok,
        NotFound,
        NotAFile,
        Undecodable,
    };

    struct LoadedImage {
        cv::Mat image;          // as cv::IMREAD_UNCHANGED, then oriented; empty unless status is Ok
        ImageLoadStatus status = ImageLoadStatus::Ok;
        int orientation = 1;    // the EXIF value that was applied (1..8)
    };

    LoadedImage loadOrientedImage(const std::string &path);

    // True when a JPEG file ends before its end-of-image marker, as a partial download or copy does. Decoders still
    // return a picture for such a file, with the missing part filled in. The check follows the marker structure, so data
    // appended after the image is fine; it cannot detect damage inside a file that is otherwise complete. False for
    // anything that is not a JPEG.
    bool jpegIsIncomplete(const std::string &path);

    // The EXIF orientation recorded in a JPEG, PNG or WebP file; 1 when there is none or it is not usable.
    int readExifOrientation(const std::string &path);

    // `orientation` is an EXIF value; anything outside 2..8 returns the image unchanged.
    cv::Mat applyExifOrientation(const cv::Mat &image, int orientation);
} // namespace roadscript::cli
