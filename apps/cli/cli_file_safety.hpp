#pragma once

#include <cstddef>
#include <optional>
#include <string>

// File safety for every path the CLI writes: collision checks by file identity (not by spelling), destination checks,
// and transactional publication through a temporary file in the destination directory.
namespace roadscript::cli {
    // True when both names refer to the same file. Existing files are compared by identity, so relative spellings,
    // symbolic links, hard links and letter case on a case-insensitive volume are all covered. Names that do not exist yet
    // are compared by resolved parent directory and file name, ignoring ASCII case (conservative).
    bool pathsReferToSameFile(const std::string &a, const std::string &b);

    // The file that would actually be written for `path`: symbolic links are followed (to the link's target, which may
    // not exist yet), so publishing replaces the target and keeps the link, as writing through the link did before.
    std::string resolveDestinationPath(const std::string &path);

    // Why `destination` cannot be written, or nothing. Checked before any processing starts.
    std::optional<std::string> destinationProblem(const std::string &destination);

    // True when an existing file starts like a common image format. Used to stop diagnostic output replacing a picture.
    bool looksLikeImageFile(const std::string &path);

    // While one of these is alive, SIGINT, SIGTERM, SIGHUP and SIGXFSZ remove the active temporary file, say what was
    // (not) written and then end the process with the original signal. Signals the parent process ignores stay ignored.
    // SIGKILL and power loss cannot be handled: a temporary file can remain, but the destination is never partial.
    class InterruptGuard {
    public:
        explicit InterruptGuard(bool jsonMode, bool inWorkflow = false);
        ~InterruptGuard();
        InterruptGuard(const InterruptGuard &) = delete;
        InterruptGuard &operator=(const InterruptGuard &) = delete;
    };

    enum class PublishResult {
        Published,
        DestinationExists, // only when replacement was not authorised
        Failed,
    };

    // A temporary file next to `destination`. Nothing reaches `destination` until publish() succeeds; destruction without
    // publication removes the temporary file and leaves any existing destination untouched.
    class AtomicFile {
    public:
        // `destination` must already be resolved. `extension` (with the dot) is kept on the temporary name so that
        // encoders that choose a format from the file name produce the right one. Throws std::runtime_error.
        AtomicFile(const std::string &destination, const std::string &extension);
        ~AtomicFile();
        AtomicFile(const AtomicFile &) = delete;
        AtomicFile &operator=(const AtomicFile &) = delete;

        const std::string &temporaryPath() const { return temporary_; }
        // Writes the whole content into the temporary file. Every short or failed write is reported.
        bool write(const void *data, std::size_t size, std::string &error);
        // Flushes the temporary file to disk and moves it to the destination in one step. Without `replaceExisting`, a
        // file that is at the destination at that moment, however recently it appeared, is left alone.
        PublishResult publish(bool replaceExisting, std::string &error);

    private:
        std::string destination_;
        std::string temporary_;
        bool published_ = false;
    };
} // namespace roadscript::cli
