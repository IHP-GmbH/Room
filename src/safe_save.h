#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace kj {
class OutputStream;
}

namespace room {

/*!
 * One version of a file: which file it is (device and inode; on Windows volume and file
 * index), its size and its modification time at full precision. Every safeSave() publishes
 * a new file, so any later safeSave() of the same path changes the revision.
 */
struct FileRevision {
    std::uint64_t device = 0;
    std::uint64_t file = 0;
    std::uint64_t size = 0;
    std::int64_t  modified = 0; ///< ns since the epoch (POSIX), 100 ns ticks (Windows)

    bool operator==(const FileRevision &other) const
    {
        return device == other.device && file == other.file && size == other.size && modified == other.modified;
    }
    bool operator!=(const FileRevision &other) const { return !(*this == other); }
};

/// The file safeSave() writes for `path`: absolute, with symlinks resolved (UTF-8).
std::string savedFile(const std::string &path);

/// Parent directory of an absolute UTF-8 path from savedFile().
std::string savedFileParent(const std::string &absolutePath);

/// Revision of the file at `path`. Throws if it cannot be opened.
FileRevision fileRevision(const std::string &path);

/// All bytes of the file at `path` and, in `revision`, the revision of exactly those
/// bytes: both come from the same open file, taken before reading.
std::vector<std::uint8_t> readFile(const std::string &path, FileRevision &revision);

/*!
 * Thrown by safeSave() when the new file was published but a later step failed (reading its
 * revision back, or on Windows removing the backup). `revision` is the published file's
 * revision, or empty if it could not be read.
 */
struct SavedWithError : std::runtime_error {
    std::optional<FileRevision> revision;
    SavedWithError(const std::string &what, std::optional<FileRevision> published)
        : std::runtime_error(what), revision(published)
    {
    }
};

/*!
 * Replace the file at `path` with what `write` writes to the stream it gets, so that the
 * file never holds half-written content. If `write` throws, the save is cancelled.
 *
 * Holds an exclusive lock on the hidden sibling `.<name>.room-lock` (flock, LockFileEx on
 * Windows) throughout and gives up with an error after `lockTimeout`. Refuses with
 * "Save conflict" if `expected` is given and the file was changed or removed since. Refuses
 * read-only targets and targets with other hard links. Writes and flushes a hidden sibling
 * `.<name>.room-safe-save-<pid>-<n>`, then renames it over the target (POSIX, then flushes the
 * folder) or calls ReplaceFileW (Windows) with `.<name>.room-backup` as its backup, removed after
 * success and refused while left over. If Windows cannot give the new file the target's name
 * after moving the old one away, the old file is moved back and the save fails; if that also
 * fails, both files are kept and the error says which to rename. The replacement keeps group,
 * mode bits and, on Linux, the access ACL; its owner is the saver (root keeps the old owner). Windows keeps owner, ACL
 * and attributes. Temporaries of crashed writers are removed. Any failure before the rename
 * throws and leaves the target untouched. Returns the revision of the published file, read
 * back after the rename. Failures after the rename throw SavedWithError.
 */
FileRevision safeSave(const std::string &path, const std::function<void(kj::OutputStream &)> &write,
                      const std::optional<FileRevision> &expected = {},
                      std::chrono::milliseconds lockTimeout = std::chrono::seconds(10));

} // namespace room
