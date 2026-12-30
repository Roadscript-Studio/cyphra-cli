#include "cli_file_safety.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace roadscript::cli {
    namespace {
        namespace fs = std::filesystem;

        // State read by the signal handler: plain storage only.
        constexpr std::size_t kMaxTemporaryPath = 4096;
        char gTemporaryPath[kMaxTemporaryPath];
        volatile std::sig_atomic_t gTemporaryActive = 0;
        volatile std::sig_atomic_t gPublished = 0;
        volatile std::sig_atomic_t gJsonMode = 0;
        volatile std::sig_atomic_t gInWorkflow = 0;

        constexpr std::array<int, 4> kSignals{SIGINT, SIGTERM, SIGHUP, SIGXFSZ};
        std::array<struct sigaction, kSignals.size()> gPrevious{};
        std::array<bool, kSignals.size()> gInstalled{};

        void writeAll(int fd, const char *text) {
            const ssize_t ignored = ::write(fd, text, std::strlen(text));
            (void) ignored;
        }

        // Async-signal-safe: unlink, write, sigaction and raise only.
        void onInterrupt(int signalNumber) {
            if (gTemporaryActive) {
                // If the temporary name is already gone, the rename that publishes it has happened.
                if (::unlink(gTemporaryPath) != 0 && errno == ENOENT) {
                    gPublished = 1;
                }
                gTemporaryActive = 0;
            }
            if (gPublished) {
                writeAll(STDERR_FILENO, "\nInterrupted after the output file had been saved.\n");
            } else {
                writeAll(STDERR_FILENO, gInWorkflow
                    ? "\nInterrupted. The running step wrote no output; what earlier steps saved is kept.\n"
                    : "\nInterrupted. No output was written; existing files were not changed.\n");
                if (gJsonMode) {
                    writeAll(STDOUT_FILENO, "{\n  \"status\": \"FAIL\",\n  \"error_code\": \"interrupted\",\n"
                                            "  \"error\": \"interrupted before the output was saved\"\n}\n");
                }
            }
            struct sigaction standard{};
            standard.sa_handler = SIG_DFL;
            ::sigaction(signalNumber, &standard, nullptr);
            ::raise(signalNumber);
        }

        std::string lowerAscii(std::string value) {
            std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            return value;
        }

        bool hasImageExtension(const std::string &path) {
            static constexpr std::array<const char *, 18> kExtensions{
                ".png", ".jpg", ".jpeg", ".webp", ".bmp", ".tif", ".tiff", ".gif", ".heic",
                ".heif", ".avif", ".psd", ".dng", ".cr2", ".cr3", ".nef", ".arw", ".raw"};
            const std::string extension = lowerAscii(fs::path(path).extension().string());
            return std::any_of(kExtensions.begin(), kExtensions.end(),
                               [&](const char *candidate) { return extension == candidate; });
        }

        // Canonical parent + file name, for a file that may not exist.
        std::pair<fs::path, std::string> parentAndName(const std::string &path) {
            std::error_code ec;
            const fs::path absolute = fs::absolute(fs::path(resolveDestinationPath(path)), ec);
            fs::path parent = fs::weakly_canonical(absolute.parent_path(), ec);
            if (ec) {
                parent = absolute.parent_path().lexically_normal();
            }
            return {parent, absolute.filename().string()};
        }
    } // namespace

    std::string resolveDestinationPath(const std::string &path) {
        fs::path current(path);
        std::error_code ec;
        for (int depth = 0; depth < 32; ++depth) {
            if (!fs::is_symlink(fs::symlink_status(current, ec)) || ec) {
                break;
            }
            const fs::path target = fs::read_symlink(current, ec);
            if (ec) {
                break;
            }
            current = target.is_absolute() ? target : current.parent_path() / target;
        }
        return current.string();
    }

    bool pathsReferToSameFile(const std::string &a, const std::string &b) {
        if (a.empty() || b.empty()) {
            return false;
        }
        std::error_code ec;
        const bool aExists = fs::exists(a, ec);
        const bool bExists = fs::exists(b, ec);
        if (aExists && bExists) {
            const bool same = fs::equivalent(a, b, ec);
            return !ec && same;
        }
        const auto [aParent, aName] = parentAndName(a);
        const auto [bParent, bName] = parentAndName(b);
        if (lowerAscii(aName) != lowerAscii(bName)) {
            return false;
        }
        std::error_code parentError;
        const bool sameParent = fs::equivalent(aParent, bParent, parentError);
        return parentError ? aParent == bParent : sameParent;
    }

    std::optional<std::string> destinationProblem(const std::string &destination) {
        if (destination.empty()) {
            return "the output path is empty";
        }
        const fs::path path(destination);
        std::error_code ec;
        const fs::file_status status = fs::status(path, ec);
        if (fs::exists(status)) {
            if (fs::is_directory(status)) {
                return "the output path is a directory";
            }
            if (!fs::is_regular_file(status)) {
                return "the output path is not a regular file";
            }
            if (::access(destination.c_str(), W_OK) != 0) {
                return "the existing output file is not writable";
            }
        }
        const fs::path parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
        if (!fs::is_directory(parent, ec)) {
            return "the output folder does not exist";
        }
        if (::access(parent.c_str(), W_OK | X_OK) != 0) {
            return "the output folder is not writable";
        }
        return std::nullopt;
    }

    bool looksLikeImageFile(const std::string &path) {
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) {
            return false;
        }
        std::ifstream in(path, std::ios::binary);
        std::array<unsigned char, 16> h{};
        in.read(reinterpret_cast<char *>(h.data()), static_cast<std::streamsize>(h.size()));
        const std::size_t n = static_cast<std::size_t>(in.gcount());
        const auto starts = [&](const char *magic, std::size_t length, std::size_t at = 0) {
            return n >= at + length && std::memcmp(h.data() + at, magic, length) == 0;
        };
        return starts("\x89PNG", 4) || starts("\xff\xd8\xff", 3) || starts("GIF8", 4) || starts("BM", 2) ||
            (starts("RIFF", 4) && starts("WEBP", 4, 8)) || starts("II*\0", 4) || starts("MM\0*", 4) ||
            (starts("ftyp", 4, 4) && (starts("heic", 4, 8) || starts("heix", 4, 8) || starts("mif1", 4, 8) ||
                                      starts("avif", 4, 8))) ||
            starts("\0\0\0\x0cjP  ", 8) || starts("8BPS", 4) || starts("ftypcrx ", 8, 4) ||
            starts("#?RADIANCE", 10) || starts("\x59\xa6\x6a\x95", 4) ||
            (n >= 3 && h[0] == 'P' && h[1] >= '1' && h[1] <= '7' && std::isspace(h[2]) != 0) || hasImageExtension(path);
    }

    InterruptGuard::InterruptGuard(bool jsonMode, bool inWorkflow) {
        gJsonMode = jsonMode ? 1 : 0;
        gInWorkflow = inWorkflow ? 1 : 0;
        gPublished = 0;
        for (std::size_t i = 0; i < kSignals.size(); ++i) {
            struct sigaction current{};
            gInstalled[i] = false;
            if (::sigaction(kSignals[i], nullptr, &current) != 0 || current.sa_handler == SIG_IGN) {
                continue;
            }
            struct sigaction action{};
            action.sa_handler = onInterrupt;
            sigemptyset(&action.sa_mask);
            gInstalled[i] = ::sigaction(kSignals[i], &action, &gPrevious[i]) == 0;
        }
    }

    InterruptGuard::~InterruptGuard() {
        for (std::size_t i = 0; i < kSignals.size(); ++i) {
            if (gInstalled[i]) {
                ::sigaction(kSignals[i], &gPrevious[i], nullptr);
                gInstalled[i] = false;
            }
        }
    }

    namespace {
        // Moves `from` to `to` only if nothing is at `to`. Returns 0, or the errno of the failure.
        int moveWithoutReplacing(const char *from, const char *to) {
#if defined(__APPLE__)
            if (::renamex_np(from, to, RENAME_EXCL) == 0) {
                return 0;
            }
            if (errno != ENOTSUP && errno != EINVAL) {
                return errno;
            }
#endif
            // Signals are held back so an interrupt cannot land between the two steps below and be misreported.
            sigset_t block;
            sigset_t previous;
            sigemptyset(&block);
            for (const int signalNumber : kSignals) {
                sigaddset(&block, signalNumber);
            }
            ::sigprocmask(SIG_BLOCK, &block, &previous);

            int failure = 0;
            if (::link(from, to) == 0) {
                ::unlink(from);
            } else if (errno == EEXIST) {
                failure = EEXIST;
            } else {
                // No hard links (exFAT and some network volumes): claim the name exclusively, then rename over the claim.
                const int claim = ::open(to, O_WRONLY | O_CREAT | O_EXCL, 0600);
                if (claim < 0) {
                    failure = errno;
                } else {
                    ::close(claim);
                    if (::rename(from, to) != 0) {
                        failure = errno;
                        ::unlink(to);
                    }
                }
            }
            if (failure == 0) {
                gPublished = 1;
                gTemporaryActive = 0;
            }
            ::sigprocmask(SIG_SETMASK, &previous, nullptr);
            return failure;
        }
    } // namespace

    AtomicFile::AtomicFile(const std::string &destination, const std::string &extension)
        : destination_(destination) {
        const fs::path path(destination);
        const fs::path parent = path.parent_path().empty() ? fs::path(".") : path.parent_path();
        // Keep the name well under the 255-byte limit of common file systems.
        const std::string stem = path.stem().string().substr(0, 80);
        std::string pattern = (parent / ("." + stem + ".rse-tmp-XXXXXX" + extension)).string();
        if (pattern.size() + 1 > kMaxTemporaryPath) {
            throw std::runtime_error("the output path is too long");
        }
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const int fd = ::mkstemps(buffer.data(), static_cast<int>(extension.size()));
        if (fd < 0) {
            throw std::runtime_error(std::string("could not create a temporary file next to the output: ") +
                                     std::strerror(errno));
        }
        temporary_ = buffer.data();
        std::memcpy(gTemporaryPath, temporary_.c_str(), temporary_.size() + 1);
        gTemporaryActive = 1;

        // mkstemps creates owner-only files. Keep the permissions of a file being replaced, else use the usual default.
        struct stat existing{};
        mode_t mode = 0;
        if (::stat(destination.c_str(), &existing) == 0) {
            mode = existing.st_mode & 07777;
        } else {
            const mode_t mask = ::umask(0);
            ::umask(mask);
            mode = 0666 & ~mask;
        }
        ::fchmod(fd, mode);
        ::close(fd);
    }

    AtomicFile::~AtomicFile() {
        if (!published_ && !temporary_.empty()) {
            ::unlink(temporary_.c_str());
        }
        gTemporaryActive = 0;
    }

    bool AtomicFile::write(const void *data, std::size_t size, std::string &error) {
        const int fd = ::open(temporary_.c_str(), O_WRONLY | O_TRUNC);
        if (fd < 0) {
            error = std::string("could not open the temporary file: ") + std::strerror(errno);
            return false;
        }
        const char *next = static_cast<const char *>(data);
        std::size_t left = size;
        while (left > 0) {
            const ssize_t written = ::write(fd, next, left);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                error = std::string("could not write the output: ") + std::strerror(written < 0 ? errno : ENOSPC);
                ::close(fd);
                return false;
            }
            next += written;
            left -= static_cast<std::size_t>(written);
        }
        if (::close(fd) != 0) {
            error = std::string("could not write the output: ") + std::strerror(errno);
            return false;
        }
        return true;
    }

    PublishResult AtomicFile::publish(bool replaceExisting, std::string &error) {
        const int fd = ::open(temporary_.c_str(), O_RDONLY);
        if (fd < 0) {
            error = std::string("could not reopen the temporary file: ") + std::strerror(errno);
            return PublishResult::Failed;
        }
        const bool synced = ::fsync(fd) == 0;
        const int syncError = errno;
        ::close(fd);
        if (!synced) {
            error = std::string("could not write the output to disk: ") + std::strerror(syncError);
            return PublishResult::Failed;
        }
        if (replaceExisting) {
            if (::rename(temporary_.c_str(), destination_.c_str()) != 0) {
                error = std::string("could not replace the output file: ") + std::strerror(errno);
                return PublishResult::Failed;
            }
        } else if (const int failure = moveWithoutReplacing(temporary_.c_str(), destination_.c_str())) {
            if (failure == EEXIST) {
                return PublishResult::DestinationExists;
            }
            error = std::string("could not create the output file: ") + std::strerror(failure);
            return PublishResult::Failed;
        }
        published_ = true;
        gPublished = 1;
        gTemporaryActive = 0;
        return PublishResult::Published;
    }
} // namespace roadscript::cli
