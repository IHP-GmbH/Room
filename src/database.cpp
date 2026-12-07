#include "database.h"
#include "room_file_io.h"
#include "serialization.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/io.h>

#include <algorithm>
#include <stdexcept>
#include <vector>

namespace room {

Database::Database() = default;

void Database::recomputeFileSummary(ViewType fileView)
{
    m_fileView = fileView;
    m_fileSummary = FileSummary::fromLib(m_lib, fileView);
}

void Database::setFileSummary(FileSummary summary)
{
    m_fileSummary = std::move(summary);
    m_fileView = m_fileSummary.view;
}

void Database::saveToFile(const std::string &path, ViewType fileView, SaveOptions options)
{
    m_lib.recomputeAllBBoxes();
    m_lib.refreshIndex(fileView);
    recomputeFileSummary(fileView);

    capnp::MallocMessageBuilder message;
    writeDatabase(message.initRoot<schema::Database>(), *this, options);

    const auto write = [&](kj::OutputStream &out) {
        if (options.compressFile) {
            const std::vector<std::uint8_t> framed = compressRoomMessage(message, options.compressLevel);
            out.write(framed.data(), framed.size());
        } else {
            capnp::writeMessage(out, message);
        }
    };
    saveTrackedFile(path, write);
}

void Database::saveTrackedFile(const std::string &path, const std::function<void(kj::OutputStream &)> &write)
{
    const std::filesystem::path file = savedFile(path);
    // Compare native strings: MinGW GCC 8.1's path::operator== is broken with <string_view>.
    const bool sameFile = m_origin && m_origin->file.native() == file.native();
    try {
        m_origin = Origin{file, safeSave(path, write, sameFile ? std::optional(m_origin->revision) : std::nullopt)};
    } catch (const SavedWithError &e) {
        // The file holds this Database's content. Without its revision the next save cannot be checked.
        m_origin = e.revision ? std::optional(Origin{file, *e.revision}) : std::nullopt;
        throw;
    }
}

std::vector<std::uint8_t> Database::readTrackedFile(const std::string &path)
{
    FileRevision revision;
    std::vector<std::uint8_t> bytes = readFile(path, revision);
    m_origin = Origin{savedFile(path), revision};
    return bytes;
}

Database Database::loadFromFile(const std::string &path)
{
    FileRevision revision;
    std::vector<std::uint8_t> buffer = readFile(path, revision);
    if (isRoomZPayload(buffer.data(), buffer.size()) || isRoomZstdPayload(buffer.data(), buffer.size())) {
        buffer = decodeRoomFileBytes(buffer.data(), buffer.size());
    }
    if (buffer.size() < sizeof(capnp::word) || buffer.size() % sizeof(capnp::word) != 0) {
        throw std::runtime_error("ROOM file too small: " + path);
    }

    // Cap'n Proto default traversalLimitInWords is 8 Mi words (~64 MiB). Wafer-scale
    // .layout.room files need a limit proportional to the message size.
    capnp::ReaderOptions readerOptions;
    readerOptions.traversalLimitInWords =
        (buffer.size() / sizeof(capnp::word)) * 2 + (1024 * 1024);
    capnp::FlatArrayMessageReader reader(
        kj::arrayPtr(reinterpret_cast<const capnp::word *>(buffer.data()),
                     buffer.size() / sizeof(capnp::word)),
        readerOptions);
    Database db = readDatabase(reader.getRoot<schema::Database>());
    db.m_origin = Origin{savedFile(path), revision};
    return db;
}

} // namespace room
