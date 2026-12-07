// Focused checks for room::safeSave and the writers that go through it: Database::saveToFile,
// the GDS stream importer and the ROOM JSON writer. KLayout's roomWriter is not covered.
#include "database.h"
#include "gds_stream_import.h"
#include "room_file_io.h"
#include "room_json_io.h"
#include "serialization.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/io.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <endian.h>
#include <sys/xattr.h>
#endif

namespace fs = std::filesystem;

namespace {

fs::path scratch;

void require(bool condition, const std::string &message)
{
    if (!condition) throw std::runtime_error(message);
}

// An empty folder of its own for one check, so that leftovers can be listed exactly.
std::string targetIn(const std::string &folder, const std::string &name = "target.layout.room")
{
    fs::create_directories(scratch / folder);
    return (scratch / folder / name).string();
}

room::Database database(const std::string &generator)
{
    room::Database db;
    db.setGenerator(generator);
    return db;
}

void save(const std::string &target, const std::string &generator)
{
    database(generator).saveToFile(target, room::ViewType::Layout);
}

std::string generatorOf(const std::string &target) { return room::Database::loadFromFile(target).generator(); }

// A writer for safeSave(): the plain bytes Database::saveToFile writes without compression.
std::function<void(kj::OutputStream &)> plain(const std::string &generator)
{
    return [generator](kj::OutputStream &out) {
        capnp::MallocMessageBuilder message;
        room::writeDatabase(message.initRoot<room::schema::Database>(), database(generator), {});
        capnp::writeMessage(out, message);
    };
}

// Everything in the target's folder.
std::set<std::string> folderOf(const std::string &target)
{
    std::set<std::string> names;
    for (const auto &entry : fs::directory_iterator(fs::path(target).parent_path()))
        names.insert(entry.path().filename().string());
    return names;
}

// What a finished save leaves in an otherwise empty folder: the target and its hidden lock.
std::set<std::string> savedOnly(const std::string &target)
{
    const std::string name = fs::path(target).filename().string();
    return {name, "." + name + ".room-lock"};
}

bool refused(const std::function<void()> &action, const std::string &needle)
{
    try { action(); } catch (const std::exception &e) { return std::string(e.what()).find(needle) != std::string::npos; }
    return false;
}

// Every framing publishes what it says and loads back.
void framingFollowsOptions()
{
    const auto target = targetIn("framing");
    for (const bool compress : {false, true}) {
        room::SaveOptions options;
        options.compressFile = compress;
        database("framed").saveToFile(target, room::ViewType::Layout, options);
        std::ifstream in(target, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(in)), {});
        require(room::isRoomZPayload(bytes.data(), bytes.size()) == compress, "framing differs from options");
        require(generatorOf(target) == "framed", "saved database does not load");
    }
    room::safeSave(target, [](kj::OutputStream &out) {
        capnp::MallocMessageBuilder message;
        room::writeDatabase(message.initRoot<room::schema::Database>(), database("zstd"), {});
        const auto zstd = room::compressRoomMessageZstd(message);
        out.write(zstd.data(), zstd.size());
    });
    require(generatorOf(target) == "zstd", "zstd frame does not load");
    require(folderOf(target) == savedOnly(target), "save left more than the file and its hidden lock");
    std::cout << "PASS plain, ROOMZ zlib and ROOMZ zstd saves load back; only a hidden lock file is added\n";
}

// The revision follows the file: equal while untouched, different after any change, including
// a replacement with identical bytes. readFile() reports the revision of the bytes it read.
void revisionFollowsFile()
{
    const auto target = targetIn("revision");
    save(target, "first");
    const auto before = room::fileRevision(target);
    room::FileRevision read;
    room::readFile(target, read);
    require(read == before && room::fileRevision(target) == before, "untouched file changed revision");
    std::ofstream(target, std::ios::binary | std::ios::app) << "appended in place";
    require(room::fileRevision(target) != before, "in-place append kept the revision");
    save(target, "same");
    const auto replaced = room::fileRevision(target);
    save(target, "same");
    require(room::fileRevision(target) != replaced, "replacement with identical bytes kept the revision");
    std::cout << "PASS revision changes with in-place writes and replacements, not otherwise\n";
}

// A Database saved back to the file it was loaded from refuses to overwrite a change made in
// between, through the default API. Its own saves never conflict.
void conflictRefusedByDefault()
{
    const auto target = targetIn("conflict");
    save(target, "original");
    room::Database mine = room::Database::loadFromFile(target);
    room::Database theirs = room::Database::loadFromFile(target);
    theirs.setGenerator("theirs");
    theirs.saveToFile(target, room::ViewType::Layout);
    theirs.saveToFile(target, room::ViewType::Layout);
    mine.setGenerator("mine");
    require(refused([&] { mine.saveToFile(target, room::ViewType::Layout); }, "Save conflict: " + room::savedFile(target).string()),
            "save over a concurrent change was not refused");
    require(generatorOf(target) == "theirs", "refused save changed the file");

    room::Database gone = room::Database::loadFromFile(target);
    fs::remove(target);
    require(refused([&] { gone.saveToFile(target, room::ViewType::Layout); }, "was removed"),
            "save over a removed file was not refused");
    require(!fs::exists(target), "refused save recreated the removed file");
    std::cout << "PASS loaded database refuses to save over a changed or removed file; its own saves pass\n";
}

#ifndef _WIN32
// Mode, owner and group survive replacement on every POSIX system; on Linux a named user ACL too.
void accessKept()
{
    const auto target = targetIn("access");
    save(target, "before");
    chmod(target.c_str(), 0640);
#ifdef __linux__
    struct Entry { uint16_t tag, permissions; uint32_t id; };
    struct Acl { uint32_t version; Entry entries[5]; };
    const auto entry = [](uint16_t tag, uint16_t permissions, uint32_t id = UINT32_MAX) {
        return Entry{htole16(tag), htole16(permissions), htole32(id)};
    };
    const Acl acl{htole32(2), {entry(1, 6), entry(2, 4, getuid() + 1), entry(4, 0), entry(16, 4), entry(32, 0)}};
    const char *attribute = "system.posix_acl_access";
    require(setxattr(target.c_str(), attribute, &acl, sizeof(acl), 0) == 0, "set named access ACL");
#endif
    struct stat before, after;
    require(stat(target.c_str(), &before) == 0, "stat original");
    save(target, "after");
    require(stat(target.c_str(), &after) == 0 && before.st_uid == after.st_uid && before.st_gid == after.st_gid &&
                before.st_mode == after.st_mode,
            "owner, group or mode changed");
#ifdef __linux__
    Acl saved{};
    require(getxattr(target.c_str(), attribute, &saved, sizeof(saved)) == sizeof(saved) &&
                std::memcmp(&acl, &saved, sizeof(acl)) == 0,
            "named access ACL changed");
#endif
    std::cout << "PASS owner, group, mode (and on Linux the access ACL) kept\n";
}
#endif

// A writer that fails or dies mid-save leaves the original and, once gone, no temporary.
// Files that only look like temporaries are never removed.
void failedWriterKeepsOriginal()
{
    const auto target = targetIn("crash");
    save(target, "original");
    require(refused([&] { room::safeSave(target, [](kj::OutputStream &) { throw std::runtime_error("injected"); }); },
                    "injected"),
            "writer failure did not propagate");
    require(generatorOf(target) == "original", "failed writer changed the file");
    require(folderOf(target) == savedOnly(target), "failed save left a temporary");

    const fs::path dir = fs::path(target).parent_path();
    const std::string name = fs::path(target).filename().string(), ours = "." + name + ".room-safe-save-";
    const std::vector<fs::path> lookalikes{dir / (name + ".tmp-999999-0"), dir / (ours + "77777777777777777777-1"),
                                           dir / (ours + "12-x"), dir / (ours + "-1-1"), dir / (ours + "+5-1")};
    for (const auto &f : lookalikes) std::ofstream(f) << "user data";
#ifdef _WIN32
    // Windows process ids are multiples of four, so this writer cannot be running.
    std::ofstream(dir / (ours + "4000001-0")) << "crashed writer";
#else
    const pid_t child = fork();
    require(child >= 0, "fork");
    if (!child) {
        room::safeSave(target, [](kj::OutputStream &out) { out.write("partial", 7); kill(getpid(), SIGKILL); });
        _exit(1);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFSIGNALED(status), "writer was not killed mid-save");
#endif
    require(generatorOf(target) == "original", "killed writer changed the file");
    save(target, "next");
    for (const auto &f : lookalikes) {
        require(fs::exists(f), "save removed " + f.string());
        fs::remove(f);
    }
    require(folderOf(target) == savedOnly(target), "next save did not remove the dead writer's temporary");
    std::cout << "PASS failed or killed writer keeps the original; next save removes only its temporary\n";
}

// A read-only target or one with other hard links is refused; the file is unchanged.
void unsafeTargetsRefused()
{
    const auto target = targetIn("refused");
    save(target, "original");
    fs::permissions(target, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    const bool readOnly = refused([&] { save(target, "over read-only"); }, "read-only");
    fs::permissions(target, fs::perms::owner_write, fs::perm_options::add);
    require(readOnly, "save over a read-only file was not refused");

    const auto link = target + ".link";
    fs::create_hard_link(target, link);
    const bool linked = refused([&] { save(target, "linked"); }, "hard links");
    fs::remove(link);
    require(linked, "save over a hard-linked file was not refused");
    require(generatorOf(target) == "original" && folderOf(target) == savedOnly(target), "refused save changed the folder");
    std::cout << "PASS read-only and hard-linked targets refused; file unchanged\n";
}

// A missing folder is reported for the target, and no lock file is created anywhere.
void missingFolderRefused()
{
    const auto parent = targetIn("missing");
    const auto target = (fs::path(parent).parent_path() / "absent" / "target.layout.room").string();
    require(refused([&] { save(target, "nowhere"); }, "Cannot save " + room::savedFile(target).string() + ": the folder"),
            "missing folder was not reported for the target");
    require(folderOf(parent).empty() && !fs::exists(fs::path(target).parent_path()), "a missing folder save created files");
    std::cout << "PASS missing folder reported for the target; nothing created\n";
}

// The GDS stream importer and the JSON in-place conversions replace the file instead of
// writing into it, and leave nothing but the hidden lock behind.
void writersReplaceFiles(const std::string &gds)
{
    const auto imported = targetIn("gds", "imported.layout.room");
    room::importGdsStreamToRoom(gds, imported);
    const auto first = room::fileRevision(imported).file;
    room::importGdsStreamToRoom(gds, imported);
    require(room::fileRevision(imported).file != first, "GDS import wrote into the existing file");
    require(folderOf(imported) == savedOnly(imported), "GDS import left files behind");

    const auto schematic = targetIn("json", "cell.schematic.room");
    room::Database db;
    db.lib().getOrCreateCell("cell").getOrCreateContent(room::ViewType::Schematic, 1000.0);
    db.saveToFile(schematic, room::ViewType::Schematic);
    const auto binary = room::fileRevision(schematic).file;
    require(room::RoomJsonIo::convertInPlaceToJson(schematic).ok && room::RoomJsonIo::isJsonRoom(schematic),
            "conversion to JSON failed");
    const auto json = room::fileRevision(schematic).file;
    require(json != binary, "JSON conversion wrote into the existing file");
    require(room::RoomJsonIo::convertInPlaceToBinary(schematic).ok && !room::RoomJsonIo::isJsonRoom(schematic),
            "conversion to binary failed");
    require(room::fileRevision(schematic).file != json, "binary conversion wrote into the existing file");
    require(folderOf(schematic) == savedOnly(schematic), "JSON conversions left files behind");
    std::cout << "PASS GDS import and JSON conversions replace the file and leave only the hidden lock\n";
}

#ifndef _WIN32
// Hold the target's writer lock like another process's save would.
struct HeldLock {
    int fd;
    explicit HeldLock(const std::string &target)
        : fd(open((fs::path(target).parent_path() / ("." + fs::path(target).filename().string() + ".room-lock")).c_str(), O_RDONLY))
    {
        require(fd >= 0 && flock(fd, LOCK_EX) == 0, "hold writer lock");
    }
    ~HeldLock() { close(fd); }
};

// Two editors opened the same file. With the lock held elsewhere, both wait; after release
// exactly one publishes and the other is refused, never overwriting it.
void concurrentEditorsSerialized()
{
    const auto target = targetIn("concurrent");
    save(target, "original");
    const room::Database opened = room::Database::loadFromFile(target);
    auto lock = std::make_unique<HeldLock>(target);
    pid_t writers[2];
    for (int i = 0; i < 2; ++i) {
        writers[i] = fork();
        require(writers[i] >= 0, "fork");
        if (!writers[i]) {
            close(lock->fd); // flock belongs to the open file, which fork shares
            try {
                room::Database edited = opened;
                edited.setGenerator("writer " + std::to_string(i));
                edited.saveToFile(target, room::ViewType::Layout);
                _exit(0);
            } catch (const std::exception &e) {
                _exit(std::string(e.what()).find("Save conflict") != std::string::npos ? 2 : 3);
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    for (pid_t writer : writers) require(waitpid(writer, nullptr, WNOHANG) == 0, "writer did not wait for the lock");
    require(generatorOf(target) == "original", "file changed while the lock was held");
    lock.reset();
    int published = 0, conflicts = 0;
    for (pid_t writer : writers) {
        int status;
        require(waitpid(writer, &status, 0) == writer && WIFEXITED(status), "writer crashed");
        published += WEXITSTATUS(status) == 0;
        conflicts += WEXITSTATUS(status) == 2;
    }
    require(published == 1 && conflicts == 1, "expected one publish and one conflict");
    require(generatorOf(target).rfind("writer ", 0) == 0, "published file is not a writer's");
    std::cout << "PASS concurrent editors waited for the lock; one published, one refused\n";
}

// A save that holds the lock too long makes a waiting save fail loudly instead of hanging.
void lockTimeout()
{
    const auto target = targetIn("timeout");
    save(target, "holder");
    HeldLock lock(target);
    const auto start = std::chrono::steady_clock::now();
    const bool ok = refused([&] { room::safeSave(target, plain("blocked"), {}, std::chrono::milliseconds(200)); },
                            "another save still holds its lock");
    require(ok && std::chrono::steady_clock::now() - start < std::chrono::seconds(2), "lock wait did not time out loudly");
    require(generatorOf(target) == "holder", "timed out save changed the file");
    std::cout << "PASS lock wait times out with an error\n";
}

// A writable file in a folder the saver cannot write is refused, and the error says why.
void readOnlyFolderExplained()
{
    const auto target = targetIn("folder");
    save(target, "original");
    const auto folder = fs::path(target).parent_path();
    chmod(folder.c_str(), 0555);
    const bool ok = refused([&] { save(target, "denied"); }, "saving needs write access to the folder " + room::savedFile(target).parent_path().string());
    chmod(folder.c_str(), 0755);
    require(ok && generatorOf(target) == "original", "read-only folder was not explained");
    std::cout << "PASS read-only folder refused with the reason\n";
}

// A colleague's save created the lock with their umask (0644): flock needs no write access, so
// a user who may write the target must still be able to save it.
void lockFileNotWritableByUs()
{
    const auto target = targetIn("lock-owner");
    save(target, "lock owner");
    const auto lockFile = fs::path(target).parent_path() / ("." + fs::path(target).filename().string() + ".room-lock");
    chmod(lockFile.c_str(), 0444);
    const bool ok = !refused([&] { save(target, "other user"); }, "");
    chmod(lockFile.c_str(), 0644);
    require(ok, "save refused because the writer lock file is not writable by this user");
    std::cout << "PASS save works with a lock file this user cannot write\n";
}
#endif


// Loading through another spelling of the same file (relative path, symlink) still protects it.
void conflictAcrossSpellings()
{
    const auto target = targetIn("spelling");
    save(target, "original");
    const auto link = (fs::path(target).parent_path() / "alias.layout.room").string();
    fs::create_symlink(fs::path(target).filename(), link);
    const auto cwd = fs::current_path();
    fs::current_path(fs::path(target).parent_path());
    room::Database relative = room::Database::loadFromFile("target.layout.room");
    fs::current_path(cwd);
    room::Database viaLink = room::Database::loadFromFile(link);
    save(target, "theirs");
    require(refused([&] { relative.saveToFile(target, room::ViewType::Layout); }, "Save conflict"),
            "relative-path load did not protect the absolute save");
    require(refused([&] { viaLink.saveToFile(target, room::ViewType::Layout); }, "Save conflict"),
            "symlink load did not protect the real-path save");
    fs::remove(link);
    std::cout << "PASS conflict detected across relative and symlinked spellings\n";
}

// Schematic/symbol files may hold room-json. Editors (Python/C API, Xschem bridge, Qucs) open them
// with loadRoomOrJson and save with saveViewWithJsonTwin; a concurrent change must be refused there too.
void jsonEncodedConflictRefused()
{
    const auto target = targetIn("json-conflict", "cell.schematic.room");
    room::Database db;
    db.lib().getOrCreateCell("cell").getOrCreateContent(room::ViewType::Schematic, 1000.0);
    db.saveToFile(target, room::ViewType::Schematic);
    require(room::RoomJsonIo::convertInPlaceToJson(target).ok, "conversion to JSON failed");
    room::Database mine;
    require(room::RoomJsonIo::loadRoomOrJson(target, mine).ok, "load JSON");
    room::Database theirs;
    require(room::RoomJsonIo::loadRoomOrJson(target, theirs).ok, "load JSON");
    theirs.lib().getOrCreateCell("theirs");
    require(room::RoomJsonIo::saveViewWithJsonTwin(theirs, room::ViewType::Schematic, target).ok, "their save");
    const auto result = room::RoomJsonIo::saveViewWithJsonTwin(mine, room::ViewType::Schematic, target);
    require(!result.ok && result.message.find("Save conflict") != std::string::npos,
            "save of a room-json file overwrote a concurrent change");
    std::cout << "PASS room-json files refuse to overwrite a concurrent change\n";
}

} // namespace

#ifdef _WIN32
// Windows: replacing keeps no backup after success; a leftover backup (from a replace that
// failed partway) blocks saving, names itself, and leaves both files untouched.
void leftoverBackupRefused()
{
    const auto target = targetIn("backup");
    save(target, "original");
    save(target, "replaced");
    require(folderOf(target) == savedOnly(target), "a successful replace left a backup");
    const fs::path backup = fs::path(target).parent_path() / ".target.layout.room.room-backup";
    std::ofstream(backup, std::ios::binary) << "old";
    require(refused([&] { save(target, "blocked"); }, backup.filename().string()), "leftover backup did not block the save");
    require(generatorOf(target) == "replaced" && fs::file_size(backup) == 3, "refused save changed a file");
    fs::remove(backup);
    save(target, "after");
    require(generatorOf(target) == "after" && folderOf(target) == savedOnly(target), "save after removing the backup failed");
    std::cout << "PASS leftover backup blocks saving and names itself; success leaves no backup\n";
}
#endif

int main(int argc, char **argv)
{
    try {
        require(argc == 3, "usage: safe_save_test <scratch directory> <sample.gds>");
        scratch = argv[1];
        fs::remove_all(scratch);
        framingFollowsOptions();
        revisionFollowsFile();
        conflictRefusedByDefault();
        failedWriterKeepsOriginal();
        unsafeTargetsRefused();
        missingFolderRefused();
        writersReplaceFiles(argv[2]);
#ifndef _WIN32
        conflictAcrossSpellings();
#endif
        jsonEncodedConflictRefused();
#ifdef _WIN32
        leftoverBackupRefused();
#endif
#ifndef _WIN32
        accessKept();
        concurrentEditorsSerialized();
        lockTimeout();
        lockFileNotWritableByUs();
        readOnlyFolderExplained();
#endif
        return 0;
    } catch (const std::exception &e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
