#include "safe_save.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <thread>

#include <kj/io.h>

#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#endif

namespace room {
namespace {

namespace fs = std::filesystem;

[[noreturn]] void fail(const std::string &what)
{
    throw std::system_error(errno, std::generic_category(), what);
}

struct Descriptor {
    int fd;
    Descriptor(int value, const std::string &what) : fd(value)
    {
        if (fd < 0) fail(what);
    }
    ~Descriptor() { close(fd); }
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
};

struct FileStatus {
    FileRevision revision;
    std::uint64_t links;
};

// Hidden siblings carry a marker no user picks: .<name>.room-lock, .<name>.room-safe-save-<pid>-<n>
// and, on Windows, .<name>.room-backup.
fs::path sibling(const fs::path &target, const std::string &suffix)
{
    return target.parent_path() / fs::u8path("." + target.filename().u8string() + suffix);
}

// Platform layer: everything below that differs between POSIX and Windows lives here.
#ifdef _WIN32
using Pid = DWORD;

[[noreturn]] void failWindows(const std::string &what)
{
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), what);
}

HANDLE osHandle(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }

// Binary mode: text mode would turn every LF byte of a message into CRLF.
int openFile(const fs::path &path, int flags)
{
    return _wopen(path.c_str(), flags | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
}

bool writable(const fs::path &path) { return _waccess(path.c_str(), 2) == 0; }

constexpr int noFollow = 0; // creating symlinks needs a privilege on Windows

Pid currentPid() { return GetCurrentProcessId(); }

// Exclusive LockFileEx lock; false while another handle holds it.
bool tryLock(int fd, const std::string &what)
{
    OVERLAPPED whole{};
    if (LockFileEx(osHandle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &whole))
        return true;
    if (GetLastError() != ERROR_LOCK_VIOLATION) failWindows(what);
    return false;
}

void unlock(int fd)
{
    OVERLAPPED whole{};
    UnlockFileEx(osHandle(fd), 0, MAXDWORD, MAXDWORD, &whole);
}

// A process whose id cannot be opened as invalid, or that has exited, is gone. Anything else
// (for example access denied) counts as running.
bool processGone(Pid pid)
{
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return exited;
}

// No uid to compare on Windows; only the writer's pid decides.
bool ownRegularFile(const fs::path &path) { return fs::symlink_status(path).type() == fs::file_type::regular; }

// _commit is FlushFileBuffers: data and file metadata reach the disk.
void flushFile(int fd, const std::string &path)
{
    if (_commit(fd)) fail("Flush " + path);
}

// The CRT's stat has no file index and always reports one link, so ask the file system.
FileStatus statusOf(int fd, const std::string &path)
{
    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(osHandle(fd), &info)) failWindows("Stat " + path);
    const auto join = [](DWORD high, DWORD low) { return std::uint64_t(high) << 32 | low; };
    return {{info.dwVolumeSerialNumber, join(info.nFileIndexHigh, info.nFileIndexLow),
             join(info.nFileSizeHigh, info.nFileSizeLow),
             static_cast<std::int64_t>(join(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime))},
            info.nNumberOfLinks};
}

// ReplaceFileW carries owner, ACL and attributes of the existing file over.
void restrictTemporary(int, const std::string &) {}
void keepAccess(const std::string &, int, int) {}

fs::path backupOf(const fs::path &target) { return sibling(target, ".room-backup"); }

// An existing target is replaced with ReplaceFileW, which keeps its owner, ACL and attributes.
// It moves the old file to the backup sibling first, so that on failure both files keep their
// names. If the new file cannot take the target's name afterwards (1177), the target is gone:
// the backup is moved back and the save fails; if that fails too, both files are kept and the
// error says what to rename. A new target is a rename that fails if the name was taken. The
// open file handles of other programs must allow deleting, or this fails. Clears `temporary`
// once that file must not be removed. Returns why removing the backup after success failed, or
// an empty string.
std::string publish(fs::path &temporary, const fs::path &target, bool replacing)
{
    if (!replacing) {
        if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) failWindows("Replace " + target.u8string());
        temporary.clear();
        return {};
    }
    const fs::path backup = backupOf(target);
    if (!ReplaceFileW(target.c_str(), temporary.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) failWindows("Replace " + target.u8string());
        if (MoveFileExW(backup.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH))
            throw std::system_error(static_cast<int>(error), std::system_category(),
                                    "Replace " + target.u8string() + " (the old file was put back)");
        const std::string saved = temporary.u8string();
        temporary.clear();
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Saving " + target.u8string() + " failed partway and the old file could not be put back: rename " +
                                    backup.u8string() + " back to " + target.u8string() + "; the newer content is in " + saved);
    }
    temporary.clear();
    std::error_code error;
    if (!fs::remove(backup, error)) return "removing " + backup.u8string() + " failed: " + error.message();
    return {};
}
#else
using Pid = pid_t;

int openFile(const fs::path &path, int flags) { return open(path.c_str(), flags | O_CLOEXEC, 0666); }

bool writable(const fs::path &path) { return access(path.c_str(), W_OK) == 0; }

constexpr int noFollow = O_NOFOLLOW;

Pid currentPid() { return getpid(); }

// Exclusive flock; false while another descriptor holds it.
bool tryLock(int fd, const std::string &what)
{
    while (flock(fd, LOCK_EX | LOCK_NB)) {
        if (errno == EWOULDBLOCK) return false;
        if (errno != EINTR) fail(what);
    }
    return true;
}

void unlock(int fd) { flock(fd, LOCK_UN); }

bool processGone(Pid pid) { return kill(pid, 0) != 0 && errno == ESRCH; }

// Only this user's regular files; symlinks and other users' files are never touched.
bool ownRegularFile(const fs::path &path)
{
    struct stat st;
    return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid();
}

void flushFile(int fd, const std::string &path)
{
    if (fsync(fd)) fail("Flush " + path);
}

FileStatus statusOf(int fd, const std::string &path)
{
    struct stat st;
    if (fstat(fd, &st)) fail("Stat " + path);
#ifdef __APPLE__
    const timespec modified = st.st_mtimespec;
#else
    const timespec modified = st.st_mtim;
#endif
    return {{static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino),
             static_cast<std::uint64_t>(st.st_size),
             static_cast<std::int64_t>(modified.tv_sec) * 1000000000 + modified.tv_nsec},
            static_cast<std::uint64_t>(st.st_nlink)};
}

// The replacement must not be readable by others before its final rights are applied.
void restrictTemporary(int temporary, const std::string &name)
{
    if (fchmod(temporary, 0600)) fail("Restrict temporary for " + name);
}

// The replacement keeps the group, the mode bits and, on Linux, the access ACL (named entries
// included). Its owner is the saver, as for any file they create; only root keeps the old owner.
// Applied after writing: writing or changing ownership can clear set-id bits.
void keepAccess(const std::string &name, int original, int temporary)
{
    struct stat st, fresh;
    if (fstat(original, &st) || fstat(temporary, &fresh)) fail("Read ownership of " + name);
    const uid_t owner = geteuid() == 0 ? st.st_uid : fresh.st_uid;
    if ((fresh.st_uid != owner || fresh.st_gid != st.st_gid) && fchown(temporary, owner, st.st_gid))
        fail("Cannot save " + name + " with its group (id " + std::to_string(st.st_gid) +
             ") kept: you are not a member of that group. " +
             (st.st_uid == geteuid() ? "You own the file: change its group to one of yours, or ask an administrator to add you to it"
                                     : "Ask an administrator to add you to it, or the file's owner to change its group"));
    if (fchmod(temporary, st.st_mode & 07777)) fail("Keep permissions of " + name);
#ifdef __linux__
    constexpr const char *attribute = "system.posix_acl_access";
    const auto size = fgetxattr(original, attribute, nullptr, 0);
    if (size < 0) {
        if (errno != ENODATA && errno != ENOTSUP) fail("Read access ACL of " + name);
        // The sibling may have inherited an ACL from the folder; absence also matters.
        if (fremovexattr(temporary, attribute) && errno != ENODATA && errno != ENOTSUP)
            fail("Remove inherited access ACL for " + name);
    } else {
        std::vector<char> acl(static_cast<size_t>(size));
        if (fgetxattr(original, attribute, acl.data(), acl.size()) != size) fail("Read access ACL of " + name);
        if (fsetxattr(temporary, attribute, acl.data(), acl.size(), 0)) fail("Keep access ACL of " + name);
    }
#endif
}

// rename() replaces atomically. A failing folder flush only weakens durability across a power
// loss after the save has happened, so it is printed instead of thrown. Clears `temporary` once
// it is published. Nothing can fail after that, so it returns an empty string.
std::string publish(fs::path &temporary, const fs::path &target, bool)
{
    Descriptor folder(open(target.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC),
                      "Open folder of " + target.string());
    if (rename(temporary.c_str(), target.c_str())) fail("Replace " + target.string());
    temporary.clear();
    if (fsync(folder.fd))
        std::fprintf(stderr, "ROOM: saved %s, but flushing its folder failed: %s\n", target.c_str(), std::strerror(errno));
    return {};
}
#endif

const std::string temporaryMarker = ".room-safe-save-";

// Saving creates files next to the target.
std::string inFolder(const fs::path &target)
{
    return " (saving needs write access to the folder " + target.parent_path().u8string() + ")";
}

// Exclusive lock on the hidden sibling lock file, never through a symlink. Opened read-only, so
// a lock file another user created works too. The file stays on disk: unlinking it would let a
// waiting writer and a new writer lock different files. Gives up loudly after `timeout`, so a
// hung writer cannot freeze its waiters.
struct WriterLock : Descriptor {
    WriterLock(const fs::path &target, std::chrono::milliseconds timeout)
        : Descriptor(openFile(sibling(target, ".room-lock"), O_CREAT | O_RDONLY | noFollow),
                     "Cannot save " + target.u8string() + ": cannot open its lock file" + inFolder(target))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!tryLock(fd, "Cannot save " + target.u8string() + ": cannot lock it")) {
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("Cannot save " + target.u8string() + ": another save still holds its lock after " +
                                         std::to_string(timeout.count()) + " ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    ~WriterLock() { unlock(fd); }
};

// Remove temporaries that crashed writers of this target left behind: regular files of this
// user (of any user on Windows) with exactly our name pattern whose writer process is gone.
// Anything else is left alone. Nothing is removed while a Windows backup of the target exists:
// a temporary may then hold the newest content (see publish).
void removeStaleTemporaries(const fs::path &target)
{
    if (fs::exists(sibling(target, ".room-backup"))) return;
    const auto prefix = sibling(target, temporaryMarker).filename().u8string();
    for (const auto &entry : fs::directory_iterator(target.parent_path())) {
        const auto name = entry.path().filename().u8string();
        if (name.rfind(prefix, 0) != 0) continue;
        const char *cursor = name.data() + prefix.size(), *end = name.data() + name.size();
        unsigned long long pid = 0, counter = 0;
        const auto [afterPid, pidError] = std::from_chars(cursor, end, pid);
        if (pidError != std::errc() || afterPid == cursor || afterPid == end || *afterPid != '-') continue;
        const auto [afterCounter, counterError] = std::from_chars(afterPid + 1, end, counter);
        if (counterError != std::errc() || afterCounter == afterPid + 1 || afterCounter != end) continue;
        if (pid == 0 || pid > static_cast<unsigned long long>(std::numeric_limits<Pid>::max())) continue;
        if (!ownRegularFile(entry.path()) || !processGone(static_cast<Pid>(pid))) continue;
        fs::remove(entry.path());
    }
}

#ifdef _WIN32
// A backup is left over when removing it after a save failed (the target holds the newest
// content), or when a replace failed partway and the old file could not be put back (the target
// is missing; the newer content is in a temporary). Refuses with what to do in either case.
[[noreturn]] void refuseLeftoverBackup(const fs::path &target, const fs::path &backup)
{
    const std::string start = "Cannot save " + target.u8string() + ": " + backup.u8string() + " is left over from an earlier save";
    if (fs::exists(target))
        throw std::runtime_error(start + "; " + target.u8string() + " is the newer file, check the backup and move it away first");
    std::string newer;
    const auto prefix = sibling(target, temporaryMarker).filename().u8string();
    for (const auto &entry : fs::directory_iterator(target.parent_path()))
        if (entry.path().filename().u8string().rfind(prefix, 0) == 0) newer += (newer.empty() ? "" : ", ") + entry.path().u8string();
    throw std::runtime_error(start + " that failed partway: rename " + backup.u8string() + " back to " + target.u8string() +
                             (newer.empty() ? "" : "; the newer content is in " + newer));
}
#endif

// Sibling temporary, created with the umask applied like an ordinary new file.
// Removed unless published.
struct Temporary {
    fs::path path;
    int fd = -1;
    explicit Temporary(const fs::path &target)
    {
        static std::atomic<unsigned> counter{0};
        do {
            path = sibling(target, temporaryMarker + std::to_string(currentPid()) + "-" + std::to_string(counter++));
            fd = openFile(path, O_CREAT | O_EXCL | O_WRONLY);
        } while (fd < 0 && errno == EEXIST);
        if (fd < 0) fail("Cannot save " + target.u8string() + ": cannot create " + path.u8string() + inFolder(target));
    }
    // Windows cannot rename a file that is still open, so close before publishing.
    void close()
    {
        if (fd >= 0 && ::close(fd)) fail("Close " + path.u8string());
        fd = -1;
    }
    ~Temporary()
    {
        if (fd >= 0) ::close(fd);
        std::error_code ignored;
        if (!path.empty()) fs::remove(path, ignored);
    }
    Temporary(const Temporary &) = delete;
    Temporary &operator=(const Temporary &) = delete;
};

// What safeSave() hands to its caller's writer: every byte goes straight into the temporary.
struct TemporaryStream final : kj::OutputStream {
    const Temporary &tmp;
    explicit TemporaryStream(const Temporary &temporary) : tmp(temporary) {}
    using kj::OutputStream::write;
    void write(const void *data, size_t size) override
    {
        const auto *p = static_cast<const char *>(data);
        while (size) {
            const auto n = ::write(tmp.fd, p, static_cast<unsigned>(std::min<std::size_t>(size, 1u << 30)));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) fail("Write " + tmp.path.u8string());
            p += n;
            size -= static_cast<std::size_t>(n);
        }
    }
};

FileRevision revisionOf(const fs::path &file, const std::string &name)
{
    const Descriptor opened(openFile(file, O_RDONLY), "Open " + name);
    return statusOf(opened.fd, name).revision;
}

} // namespace

fs::path savedFile(const std::string &path) { return fs::weakly_canonical(fs::absolute(fs::path(path))); }

FileRevision fileRevision(const std::string &path) { return revisionOf(fs::path(path), path); }

std::vector<std::uint8_t> readFile(const std::string &path, FileRevision &revision)
{
    const Descriptor file(openFile(fs::path(path), O_RDONLY), "Open " + path);
    revision = statusOf(file.fd, path).revision;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(revision.size));
    for (std::size_t done = 0; done < bytes.size();) {
        const auto n = read(file.fd, bytes.data() + done, static_cast<unsigned>(std::min<std::size_t>(bytes.size() - done, 1u << 30)));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) fail("Read " + path);
        if (n == 0) throw std::runtime_error("Read " + path + ": the file shrank while it was read");
        done += static_cast<std::size_t>(n);
    }
    return bytes;
}

FileRevision safeSave(const std::string &path, const std::function<void(kj::OutputStream &)> &write,
                      const std::optional<FileRevision> &expected, std::chrono::milliseconds lockTimeout)
{
    const fs::path target = savedFile(path);
    const std::string name = target.u8string();
    if (!fs::is_directory(target.parent_path()))
        throw std::runtime_error("Cannot save " + name + ": the folder " + target.parent_path().u8string() + " does not exist");

    WriterLock lock(target, lockTimeout);
#ifdef _WIN32
    if (const fs::path backup = backupOf(target); fs::exists(backup)) refuseLeftoverBackup(target, backup);
#endif
    removeStaleTemporaries(target);

    std::optional<Descriptor> original;
    if (const int fd = openFile(target, O_RDONLY); fd >= 0) original.emplace(fd, name);
    else if (errno != ENOENT) fail("Open " + name);
    const bool replacing = original.has_value();

    if (expected && !replacing) throw std::runtime_error("Save conflict: " + name + " was removed since it was opened");
    if (replacing) {
        const FileStatus current = statusOf(original->fd, name);
        if (expected && current.revision != *expected)
            throw std::runtime_error("Save conflict: " + name + " was changed since it was opened");
        // rename() ignores the target's mode, so refuse a read-only target like an ordinary write would.
        if (!writable(target)) fail("Cannot save " + name + ": the file is read-only");
        if (current.links > 1)
            throw std::runtime_error("Cannot save " + name + ": it has " + std::to_string(current.links) +
                                     " hard links, and replacing it would leave the other names with the old content");
    }

    Temporary tmp(target);
    if (replacing) restrictTemporary(tmp.fd, name);
    TemporaryStream stream(tmp);
    write(stream);
    if (replacing) keepAccess(name, original->fd, tmp.fd);
    flushFile(tmp.fd, tmp.path.u8string());
    tmp.close();
    original.reset(); // ReplaceFileW needs the target closed

    std::string problem = publish(tmp.path, target, replacing);
    std::optional<FileRevision> revision;
    try {
        revision = revisionOf(target, name);
    } catch (const std::exception &e) {
        problem += (problem.empty() ? "" : "; ") + std::string("reading its revision back failed: ") + e.what();
    }
    if (!problem.empty()) throw SavedWithError(name + " was saved, but " + problem, revision);
    return *revision;
}

} // namespace room
