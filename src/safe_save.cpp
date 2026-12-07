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
#include <vector>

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
#include <climits>
#include <dirent.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
#endif

namespace room {
namespace {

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

bool isSlash(char c)
{
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

std::string joinPath(const std::string &dir, const std::string &name)
{
    if (dir.empty()) return name;
    if (isSlash(dir.back())) return dir + name;
#ifdef _WIN32
    if (dir.size() == 2 && dir[1] == ':') return dir + "\\" + name;
#endif
    return dir +
#ifdef _WIN32
           "\\"
#else
           "/"
#endif
           + name;
}

std::string fileNameOf(const std::string &path)
{
    std::size_t i = path.size();
    while (i > 0 && isSlash(path[i - 1])) --i;
    const std::size_t end = i;
    while (i > 0 && !isSlash(path[i - 1])) --i;
    return path.substr(i, end - i);
}

// Hidden siblings: .<name>.room-lock, .<name>.room-safe-save-<pid>-<n>, .<name>.room-backup.
std::string sibling(const std::string &target, const std::string &suffix)
{
    return joinPath(savedFileParent(target), "." + fileNameOf(target) + suffix);
}

#ifdef _WIN32
using Pid = DWORD;

[[noreturn]] void failWindows(const std::string &what)
{
    throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), what);
}

std::wstring utf8ToWide(const std::string &utf8)
{
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                           static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) failWindows("Decode UTF-8 path " + utf8);
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                            wide.data(), needed) != needed)
        failWindows("Decode UTF-8 path " + utf8);
    return wide;
}

std::string wideToUtf8(const wchar_t *wide, int length = -1)
{
    if (!wide || (length == 0) || (length < 0 && !*wide)) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide, length, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) failWindows("Encode UTF-8 path");
    std::string utf8(static_cast<std::size_t>(needed), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide, length, utf8.data(), needed, nullptr, nullptr) != needed)
        failWindows("Encode UTF-8 path");
    if (length < 0 && !utf8.empty() && utf8.back() == '\0') utf8.pop_back();
    return utf8;
}

HANDLE osHandle(int fd) { return reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }

int openFile(const std::string &path, int flags)
{
    return _wopen(utf8ToWide(path).c_str(), flags | _O_BINARY | _O_NOINHERIT, _S_IREAD | _S_IWRITE);
}

bool writable(const std::string &path) { return _waccess(utf8ToWide(path).c_str(), 2) == 0; }

constexpr int noFollow = 0;

Pid currentPid() { return GetCurrentProcessId(); }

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

bool processGone(Pid pid)
{
    const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
    const bool exited = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return exited;
}

bool pathExists(const std::string &path)
{
    return GetFileAttributesW(utf8ToWide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool isDirectory(const std::string &path)
{
    const DWORD attr = GetFileAttributesW(utf8ToWide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool removePath(const std::string &path)
{
    const std::wstring wide = utf8ToWide(path);
    const DWORD attr = GetFileAttributesW(wide.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return RemoveDirectoryW(wide.c_str()) != 0;
    return DeleteFileW(wide.c_str()) != 0;
}

bool ownRegularFile(const std::string &path)
{
    const DWORD attr = GetFileAttributesW(utf8ToWide(path).c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY) && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}

void flushFile(int fd, const std::string &path)
{
    if (_commit(fd)) fail("Flush " + path);
}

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

void restrictTemporary(int, const std::string &) {}
void keepAccess(const std::string &, int, int) {}

std::string backupOf(const std::string &target) { return sibling(target, ".room-backup"); }

std::string publish(std::string &temporary, const std::string &target, bool replacing)
{
    const std::wstring temporaryWide = utf8ToWide(temporary);
    const std::wstring targetWide = utf8ToWide(target);
    if (!replacing) {
        if (!MoveFileExW(temporaryWide.c_str(), targetWide.c_str(), MOVEFILE_WRITE_THROUGH))
            failWindows("Replace " + target);
        temporary.clear();
        return {};
    }
    const std::string backup = backupOf(target);
    const std::wstring backupWide = utf8ToWide(backup);
    if (!ReplaceFileW(targetWide.c_str(), temporaryWide.c_str(), backupWide.c_str(), 0, nullptr, nullptr)) {
        const DWORD error = GetLastError();
        if (error != ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) failWindows("Replace " + target);
        if (MoveFileExW(backupWide.c_str(), targetWide.c_str(), MOVEFILE_WRITE_THROUGH))
            throw std::system_error(static_cast<int>(error), std::system_category(),
                                    "Replace " + target + " (the old file was put back)");
        const std::string saved = temporary;
        temporary.clear();
        throw std::system_error(static_cast<int>(error), std::system_category(),
                                "Saving " + target + " failed partway and the old file could not be put back: rename " +
                                    backup + " back to " + target + "; the newer content is in " + saved);
    }
    temporary.clear();
    if (!removePath(backup)) {
        const DWORD error = GetLastError();
        return "removing " + backup + " failed: " +
               std::system_error(static_cast<int>(error), std::system_category()).what();
    }
    return {};
}

template <typename Fn>
void forEachEntry(const std::string &dir, Fn &&fn)
{
    const std::wstring pattern = utf8ToWide(joinPath(dir, "*"));
    WIN32_FIND_DATAW data;
    const HANDLE find = FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return;
        failWindows("List " + dir);
    }
    do {
        const std::string name = wideToUtf8(data.cFileName);
        if (name == "." || name == "..") continue;
        fn(name, joinPath(dir, name));
    } while (FindNextFileW(find, &data));
    FindClose(find);
}

std::string currentDirectory()
{
    const DWORD needed = GetCurrentDirectoryW(0, nullptr);
    if (!needed) failWindows("Get current directory");
    std::wstring wide(needed, L'\0');
    if (!GetCurrentDirectoryW(needed, wide.data())) failWindows("Get current directory");
    if (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    return wideToUtf8(wide.c_str());
}

std::string absolutePath(const std::string &path)
{
    const std::wstring wide = utf8ToWide(path);
    const DWORD needed = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
    if (!needed) failWindows("Resolve " + path);
    std::wstring full(needed, L'\0');
    const DWORD written = GetFullPathNameW(wide.c_str(), needed, full.data(), nullptr);
    if (!written) failWindows("Resolve " + path);
    full.resize(written);
    return wideToUtf8(full.c_str());
}

// Lexical absolute cleanup (. / ..). Avoids GetFinalPathNameByHandleW (missing in MinGW 8.1 headers).
std::string weaklyCanonical(const std::string &absolute)
{
    std::wstring wide = utf8ToWide(absolute);
    for (wchar_t &c : wide)
        if (c == L'/') c = L'\\';

    std::wstring root;
    std::size_t i = 0;
    if (wide.size() >= 2 && ((wide[0] >= L'A' && wide[0] <= L'Z') || (wide[0] >= L'a' && wide[0] <= L'z')) &&
        wide[1] == L':') {
        root.assign(wide, 0, 2);
        i = 2;
        if (i < wide.size() && wide[i] == L'\\') {
            root += L'\\';
            ++i;
        }
    } else if (wide.size() >= 2 && wide[0] == L'\\' && wide[1] == L'\\') {
        i = 2;
        int seen = 0;
        while (i < wide.size() && seen < 2) {
            if (wide[i] == L'\\') ++seen;
            ++i;
        }
        root.assign(wide, 0, i);
    } else {
        root = L"\\";
        if (!wide.empty() && wide[0] == L'\\') i = 1;
    }

    std::vector<std::wstring> parts;
    while (i < wide.size()) {
        while (i < wide.size() && wide[i] == L'\\') ++i;
        if (i >= wide.size()) break;
        const std::size_t start = i;
        while (i < wide.size() && wide[i] != L'\\') ++i;
        std::wstring part(wide, start, i - start);
        if (part == L"." || part.empty()) continue;
        if (part == L"..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(std::move(part));
    }

    std::wstring built = root;
    for (const auto &part : parts) {
        if (!built.empty() && built.back() != L'\\') built += L'\\';
        built += part;
    }
    if (built.size() == 2 && built[1] == L':') built += L'\\';
    return wideToUtf8(built.c_str());
}

#else
using Pid = pid_t;

int openFile(const std::string &path, int flags) { return open(path.c_str(), flags | O_CLOEXEC, 0666); }

bool writable(const std::string &path) { return access(path.c_str(), W_OK) == 0; }

constexpr int noFollow = O_NOFOLLOW;

Pid currentPid() { return getpid(); }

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

bool pathExists(const std::string &path) { return access(path.c_str(), F_OK) == 0; }

bool isDirectory(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool removePath(const std::string &path) { return unlink(path.c_str()) == 0 || errno == ENOENT; }

bool ownRegularFile(const std::string &path)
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

void restrictTemporary(int temporary, const std::string &name)
{
    if (fchmod(temporary, 0600)) fail("Restrict temporary for " + name);
}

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
        if (fremovexattr(temporary, attribute) && errno != ENODATA && errno != ENOTSUP)
            fail("Remove inherited access ACL for " + name);
    } else {
        std::vector<char> acl(static_cast<size_t>(size));
        if (fgetxattr(original, attribute, acl.data(), acl.size()) != size) fail("Read access ACL of " + name);
        if (fsetxattr(temporary, attribute, acl.data(), acl.size(), 0)) fail("Keep access ACL of " + name);
    }
#endif
}

std::string publish(std::string &temporary, const std::string &target, bool)
{
    Descriptor folder(open(savedFileParent(target).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC),
                      "Open folder of " + target);
    if (rename(temporary.c_str(), target.c_str())) fail("Replace " + target);
    temporary.clear();
    if (fsync(folder.fd))
        std::fprintf(stderr, "ROOM: saved %s, but flushing its folder failed: %s\n", target.c_str(), std::strerror(errno));
    return {};
}

template <typename Fn>
void forEachEntry(const std::string &dir, Fn &&fn)
{
    DIR *stream = opendir(dir.c_str());
    if (!stream) fail("List " + dir);
    while (dirent *entry = readdir(stream)) {
        const char *name = entry->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) continue;
        fn(std::string(name), joinPath(dir, name));
    }
    closedir(stream);
}

std::string currentDirectory()
{
    char buffer[PATH_MAX];
    if (!getcwd(buffer, sizeof buffer)) fail("Get current directory");
    return buffer;
}

std::string absolutePath(const std::string &path)
{
    if (!path.empty() && path[0] == '/') return path;
    return joinPath(currentDirectory(), path);
}

std::string weaklyCanonical(const std::string &absolute)
{
    std::vector<std::string> parts;
    std::size_t i = 0;
    if (!absolute.empty() && absolute[0] == '/') ++i;
    while (i < absolute.size()) {
        while (i < absolute.size() && absolute[i] == '/') ++i;
        if (i >= absolute.size()) break;
        const std::size_t start = i;
        while (i < absolute.size() && absolute[i] != '/') ++i;
        std::string part = absolute.substr(start, i - start);
        if (part == ".") continue;
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        parts.push_back(std::move(part));
    }

    std::string built = "/";
    for (const auto &part : parts) {
        const std::string candidate = built == "/" ? "/" + part : built + "/" + part;
        char resolved[PATH_MAX];
        // Resolve every existing component (including a final symlink) like weakly_canonical.
        if (realpath(candidate.c_str(), resolved))
            built = resolved;
        else
            built = candidate;
    }
    if (built.empty()) built = "/";
    return built;
}
#endif

const std::string temporaryMarker = ".room-safe-save-";

std::string inFolder(const std::string &target)
{
    return " (saving needs write access to the folder " + savedFileParent(target) + ")";
}

struct WriterLock : Descriptor {
    WriterLock(const std::string &target, std::chrono::milliseconds timeout)
        : Descriptor(openFile(sibling(target, ".room-lock"), O_CREAT | O_RDONLY | noFollow),
                     "Cannot save " + target + ": cannot open its lock file" + inFolder(target))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!tryLock(fd, "Cannot save " + target + ": cannot lock it")) {
            if (std::chrono::steady_clock::now() >= deadline)
                throw std::runtime_error("Cannot save " + target + ": another save still holds its lock after " +
                                         std::to_string(timeout.count()) + " ms");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    ~WriterLock() { unlock(fd); }
};

void removeStaleTemporaries(const std::string &target)
{
    if (pathExists(sibling(target, ".room-backup"))) return;
    const auto prefix = fileNameOf(sibling(target, temporaryMarker));
    forEachEntry(savedFileParent(target), [&](const std::string &name, const std::string &full) {
        if (name.rfind(prefix, 0) != 0) return;
        const char *cursor = name.data() + prefix.size(), *end = name.data() + name.size();
        unsigned long long pid = 0, counter = 0;
        const auto [afterPid, pidError] = std::from_chars(cursor, end, pid);
        if (pidError != std::errc() || afterPid == cursor || afterPid == end || *afterPid != '-') return;
        const auto [afterCounter, counterError] = std::from_chars(afterPid + 1, end, counter);
        if (counterError != std::errc() || afterCounter == afterPid + 1 || afterCounter != end) return;
        if (pid == 0 || pid > static_cast<unsigned long long>(std::numeric_limits<Pid>::max())) return;
        if (!ownRegularFile(full) || !processGone(static_cast<Pid>(pid))) return;
        removePath(full);
    });
}

#ifdef _WIN32
[[noreturn]] void refuseLeftoverBackup(const std::string &target, const std::string &backup)
{
    const std::string start = "Cannot save " + target + ": " + backup + " is left over from an earlier save";
    if (pathExists(target))
        throw std::runtime_error(start + "; " + target + " is the newer file, check the backup and move it away first");
    std::string newer;
    const auto prefix = fileNameOf(sibling(target, temporaryMarker));
    forEachEntry(savedFileParent(target), [&](const std::string &name, const std::string &full) {
        if (name.rfind(prefix, 0) == 0) newer += (newer.empty() ? "" : ", ") + full;
    });
    throw std::runtime_error(start + " that failed partway: rename " + backup + " back to " + target +
                             (newer.empty() ? "" : "; the newer content is in " + newer));
}
#endif

struct Temporary {
    std::string path;
    int fd = -1;
    explicit Temporary(const std::string &target)
    {
        static std::atomic<unsigned> counter{0};
        do {
            path = sibling(target, temporaryMarker + std::to_string(currentPid()) + "-" + std::to_string(counter++));
            fd = openFile(path, O_CREAT | O_EXCL | O_WRONLY);
        } while (fd < 0 && errno == EEXIST);
        if (fd < 0) fail("Cannot save " + target + ": cannot create " + path + inFolder(target));
    }
    void close()
    {
        if (fd >= 0 && ::close(fd)) fail("Close " + path);
        fd = -1;
    }
    ~Temporary()
    {
        if (fd >= 0) ::close(fd);
        if (!path.empty()) removePath(path);
    }
    Temporary(const Temporary &) = delete;
    Temporary &operator=(const Temporary &) = delete;
};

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
            if (n <= 0) fail("Write " + tmp.path);
            p += n;
            size -= static_cast<std::size_t>(n);
        }
    }
};

FileRevision revisionOf(const std::string &file, const std::string &name)
{
    const Descriptor opened(openFile(file, O_RDONLY), "Open " + name);
    return statusOf(opened.fd, name).revision;
}

} // namespace

std::string savedFileParent(const std::string &absolutePath)
{
    if (absolutePath.empty()) return {};
    std::size_t end = absolutePath.size();
    while (end > 1 && isSlash(absolutePath[end - 1])) --end;
#ifdef _WIN32
    if (end == 2 && absolutePath[1] == ':') return absolutePath.substr(0, 2) + "\\";
    if (end == 1 && isSlash(absolutePath[0])) return "\\";
#else
    if (end == 1 && absolutePath[0] == '/') return "/";
#endif
    std::size_t i = end;
    while (i > 0 && !isSlash(absolutePath[i - 1])) --i;
    if (i == 0) {
#ifdef _WIN32
        if (end >= 2 && absolutePath[1] == ':') return absolutePath.substr(0, 2) + "\\";
#endif
        return {};
    }
#ifdef _WIN32
    // C:\file -> C:\
    if (i == 3 && absolutePath[1] == ':' && isSlash(absolutePath[2])) return absolutePath.substr(0, 3);
#endif
    if (i == 1 && isSlash(absolutePath[0])) {
#ifdef _WIN32
        return "\\";
#else
        return "/";
#endif
    }
    return absolutePath.substr(0, i - 1);
}

std::string savedFile(const std::string &path)
{
    return weaklyCanonical(absolutePath(path));
}

FileRevision fileRevision(const std::string &path) { return revisionOf(path, path); }

std::vector<std::uint8_t> readFile(const std::string &path, FileRevision &revision)
{
    const Descriptor file(openFile(path, O_RDONLY), "Open " + path);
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
    const std::string target = savedFile(path);
    const std::string name = target;
    if (!isDirectory(savedFileParent(target)))
        throw std::runtime_error("Cannot save " + name + ": the folder " + savedFileParent(target) + " does not exist");

    WriterLock lock(target, lockTimeout);
#ifdef _WIN32
    if (const std::string backup = backupOf(target); pathExists(backup)) refuseLeftoverBackup(target, backup);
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
    flushFile(tmp.fd, tmp.path);
    tmp.close();
    original.reset();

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
