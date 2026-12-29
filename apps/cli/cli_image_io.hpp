#pragma once

#include <opencv2/core.hpp>

#include <optional>
#include <string>

// The one way the CLI reads pictures, and the one rule for which names it writes pictures to.
// Pixels are returned as the picture is meant to be seen: a recorded EXIF
// orientation (JPEG APP1, PNG eXIf, WebP EXIF) is applied exactly once. Images the CLI writes carry no EXIF data,
// so reading them back never rotates them again. A grey-scale PNG that marks
// one grey value as transparent is returned with an alpha channel.
namespace roadscript::cli {
    enum class ImageLoadStatus {
        Ok,
        NotFound,
        NotAFile,
        Undecodable,
        OutOfMemory,
    };

    struct LoadedImage {
        cv::Mat image;          // as cv::IMREAD_UNCHANGED, then oriented; empty unless status is Ok
        ImageLoadStatus status = ImageLoadStatus::Ok;
        int orientation = 1;    // the EXIF value that was applied (1..8)
    };

    LoadedImage loadOrientedImage(const std::string &path);

    // What a PNG file declares about itself, read from its chunks without decoding any pixels.
    struct PngHeader {
        int bitDepth = 0;
        int colorType = 0; // 0 grey, 2 colour, 3 palette, 4 grey with alpha, 6 colour with alpha
        // Grey-scale only: the sample value, at the file's bit depth, that its tRNS chunk makes fully transparent. A
        // tRNS chunk that is invalid (wrong length, bad checksum, after the image data) is not reported; the decoder
        // ignores such a chunk too.
        std::optional<int> transparentGrey;
    };

    // Nothing for a file that does not start as a PNG does.
    std::optional<PngHeader> readPngHeader(const std::string &path);

    // True when `embed` can write a picture under this name: PNG (.png, .apng), JPEG (.jpg, .jpeg, .jpe), WebP (.webp)
    // or BMP (.bmp, .dib), in any case. Only the name is looked at. It does not promise that a particular picture can be
    // encoded.
    bool isSupportedOutputPath(const std::string &path);

    std::string unsupportedOutputMessage(const std::string &path);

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
