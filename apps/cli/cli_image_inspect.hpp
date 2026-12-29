#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

// What a picture's own header says about it, read without decoding any pixels. It covers the formats the CLI can read:
// PNG, JPEG, WebP, BMP and the netpbm family (PBM, PGM, PPM, PAM). The header is not trusted: whatever it says, the
// decoded picture is checked again.
//
// Reading moves forward through the file in constant memory (an EXIF block of at most 1 MiB aside), so the work is
// bounded by the length of the file. These bounds are on the reading, not on the size of picture that is accepted.
namespace roadscript::cli {
    enum class ImageFormat { Unrecognized, Png, Jpeg, Webp, Bmp, Pnm, Pam };

    enum class ColorModel { Unknown, Grey, GreyAlpha, Rgb, Rgba, Palette, Cmyk };

    struct ImageSize {
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    // What the file declares about its own contents. An absent value is unknown, never zero.
    struct SourceMetadata {
        std::optional<ImageSize> size; // as stored, before orientation; each side 1 to 2^31 - 1
        std::optional<int> bitsPerSample; // as encoded
        ColorModel color = ColorModel::Unknown;
        std::optional<bool> transparency; // an alpha channel, or a transparent value or palette entry
        // PNG grey-scale only: the sample value, at the file's bit depth, that its tRNS chunk makes fully transparent.
        // A tRNS chunk that is invalid (wrong length, bad checksum, after the image data) is not reported; the decoder
        // ignores such a chunk too.
        std::optional<int> transparentGrey;
        int orientation = 1; // the EXIF value, 1..8
        bool progressive = false; // progressive JPEG or interlaced PNG
        bool animated = false; // APNG or animated WebP; only one frame is ever read
        bool os2Header = false; // a BMP with the 12-byte header of OS/2 1.x
        // A 32-bit BMP whose colour masks follow or sit in a header of less than 56 bytes, which the decoder does not
        // read: which byte of each stored pixel is red, green and blue, in that order. All -1 when the file does not
        // give three separate whole bytes in a 40- or 52-byte header, and then it is not decoded.
        std::optional<std::array<int, 3>> maskedBytes;
    };

    // How the decoder is expected to hand the pixels over. Before orientation, before the CLI turns a grey-scale PNG
    // with a transparent value into four channels, and before it takes a masked BMP (see maskedBytes) down to three.
    struct ExpectedPixels {
        std::optional<int> channels;
        std::optional<int> bytesPerSample;
    };

    struct ImageInspection {
        std::string path;
        bool readable = false; // a regular file that could be opened
        std::uint64_t fileBytes = 0;
        std::filesystem::file_time_type modified{};
        ImageFormat format = ImageFormat::Unrecognized;
        SourceMetadata source;
        ExpectedPixels decoded;

        // The size as the picture is meant to be seen, which is what size limits apply to.
        std::optional<ImageSize> orientedSize() const;

        std::optional<std::uint64_t> pixelCount() const;

        // The bytes of the decoded pixel buffer alone. Nothing when unknown or too large to count.
        std::optional<std::uint64_t> decodedBytes() const;
    };

    ImageInspection inspectImage(const std::string &path);
} // namespace roadscript::cli
