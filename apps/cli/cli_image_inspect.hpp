#pragma once

#include <array>
#include <cstdint>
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
        // PNG only: a tRNS chunk that the decoder ignores (wrong length, bad checksum, after the image data), so the
        // transparency it meant to give is lost.
        bool damagedTransparency = false;
        int orientation = 1; // the EXIF value, 1..8
        bool progressive = false; // progressive JPEG or interlaced PNG
        bool animated = false; // APNG or animated WebP; only one frame is ever read
        bool os2Header = false; // a BMP with the 12-byte header of OS/2 1.x
        // A PAM or binary PGM/PPM whose 8-bit samples end at a maximum below 255. The decoder hands them over as stored, so
        // they are scaled to 0..255 after decoding.
        std::optional<int> unscaledMaximum;
        // A 32-bit BMP with colour masks whose decoded pixels have to be put in order or cut down to three channels:
        // which byte of each decoded pixel is red, green and blue, in that order. Behind a header of less than 56 bytes
        // the decoder does not read the masks; behind a longer one it does, but it adds an opaque alpha channel when the
        // file declares none. All -1 when the masks cannot be read reliably, and then the file is not decoded.
        std::optional<std::array<int, 3>> maskedBytes;
    };

    // How the decoder is expected to hand the pixels over. Before orientation, before the CLI turns a grey-scale PNG
    // with a transparent value into four channels, and before it takes a masked BMP (see maskedBytes) down to three.
    struct ExpectedPixels {
        std::optional<int> channels;
        std::optional<int> bytesPerSample;
    };

    // Which file a name leads to (a link is followed), how long it is, and when it was last written and changed. The
    // change time cannot be set by a program, so a rewrite that puts the old modification time back still shows.
    struct FileStamp {
        std::uint64_t device = 0;
        std::uint64_t inode = 0;
        std::uint64_t bytes = 0;
        std::int64_t modifiedSeconds = 0;
        std::int64_t modifiedNanoseconds = 0;
        std::int64_t changedSeconds = 0;
        std::int64_t changedNanoseconds = 0;
        bool operator==(const FileStamp &) const = default;
    };

    // Nothing when the file cannot be looked at.
    std::optional<FileStamp> fileStamp(const std::string &path);

    struct ImageInspection {
        std::string path;
        bool readable = false; // a regular file that could be opened
        std::uint64_t fileBytes = 0;
        std::optional<FileStamp> stamp; // taken before the header was read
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

    // A PAM with a maximum of 1 stores one byte a sample, which the pinned decoder reads as one bit a sample, so what it
    // returns is not the picture. Such a file is refused.
    inline bool isOneBitPam(const ImageInspection &inspected) {
        return inspected.format == ImageFormat::Pam && inspected.source.bitsPerSample == 1;
    }
} // namespace roadscript::cli
