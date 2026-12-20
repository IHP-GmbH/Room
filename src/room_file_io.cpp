#include "room_file_io.h"

#include "mapped_file.h"

#include <capnp/message.h>
#include <capnp/serialize.h>
#include <kj/io.h>
#include <zlib.h>
#include <zstd.h>
#include <libdeflate.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>

namespace room {
namespace {

std::uint64_t readLe64(const std::uint8_t *p)
{
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    }
    return v;
}

void writeLe64(std::uint8_t *p, std::uint64_t v)
{
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<std::uint8_t>(v & 0xffu);
        v >>= 8;
    }
}

constexpr std::size_t kRoomZHeaderSize = sizeof(kRoomZMagic) + 8;

std::vector<std::uint8_t> readFileBytes(const std::string &path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("Cannot open file for reading: " + path);
    }
    const std::streamsize fileSize = in.tellg();
    if (fileSize <= 0) {
        throw std::runtime_error("Cannot read file size: " + path);
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(fileSize));
    if (!in.read(reinterpret_cast<char *>(raw.data()), fileSize)) {
        throw std::runtime_error("Failed to read file: " + path);
    }
    return raw;
}

constexpr std::size_t kDeflateChunk = 1u << 20;

int clampLevel(int level)
{
    if (level < 0) {
        return 0;
    }
    if (level > 9) {
        return 9;
    }
    return level;
}

class DeflateOutputStream : public kj::OutputStream {
public:
    explicit DeflateOutputStream(int level)
    {
        std::memset(&m_stream, 0, sizeof(m_stream));
        if (deflateInit(&m_stream, clampLevel(level)) != Z_OK) {
            throw std::runtime_error("deflateInit failed for ROOM payload");
        }
        m_out.resize(kRoomZHeaderSize);
        m_used = kRoomZHeaderSize;
    }

    ~DeflateOutputStream() override
    {
        if (!m_finished) {
            deflateEnd(&m_stream);
        }
    }

    void write(const void *buffer, size_t size) override
    {
        const auto *bytes = static_cast<const Bytef *>(buffer);
        while (size > 0) {
            const uInt chunk = static_cast<uInt>(std::min(size, kDeflateChunk));
            m_stream.next_in = const_cast<Bytef *>(bytes);
            m_stream.avail_in = chunk;
            m_uncompressed += chunk;
            while (m_stream.avail_in > 0) {
                pump(Z_NO_FLUSH);
            }
            bytes += chunk;
            size -= chunk;
        }
    }

    void finish()
    {
        if (m_finished) {
            return;
        }
        m_stream.next_in = nullptr;
        m_stream.avail_in = 0;
        int rc = Z_OK;
        while (rc != Z_STREAM_END) {
            rc = pump(Z_FINISH);
        }
        deflateEnd(&m_stream);
        m_finished = true;
        m_out.resize(m_used);
        std::memcpy(m_out.data(), kRoomZMagic, sizeof(kRoomZMagic));
        writeLe64(m_out.data() + sizeof(kRoomZMagic), m_uncompressed);
    }

    std::vector<std::uint8_t> take()
    {
        return std::move(m_out);
    }

private:
    int pump(int flush)
    {
        if (m_out.size() - m_used < kDeflateChunk) {
            m_out.resize(m_used + kDeflateChunk);
        }
        m_stream.next_out = m_out.data() + m_used;
        m_stream.avail_out = static_cast<uInt>(m_out.size() - m_used);
        const int rc = deflate(&m_stream, flush);
        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
            throw std::runtime_error("deflate failed for ROOM payload");
        }
        m_used = m_out.size() - m_stream.avail_out;
        return rc;
    }

    z_stream m_stream{};
    std::vector<std::uint8_t> m_out;
    std::size_t m_used = 0;
    std::uint64_t m_uncompressed = 0;
    bool m_finished = false;
};

class ZstdOutputStream : public kj::OutputStream {
public:
    explicit ZstdOutputStream(int level)
    {
        m_cctx = ZSTD_createCCtx();
        if (m_cctx == nullptr) {
            throw std::runtime_error("ZSTD_createCCtx failed");
        }
        int zlevel = level;
        if (zlevel < 1) {
            zlevel = 1;
        }
        if (zlevel > ZSTD_maxCLevel()) {
            zlevel = ZSTD_maxCLevel();
        }
        const size_t rc = ZSTD_CCtx_setParameter(m_cctx, ZSTD_c_compressionLevel, zlevel);
        if (ZSTD_isError(rc)) {
            ZSTD_freeCCtx(m_cctx);
            m_cctx = nullptr;
            throw std::runtime_error(ZSTD_getErrorName(rc));
        }
        m_out.resize(kRoomZHeaderSize);
        m_used = kRoomZHeaderSize;
    }

    ~ZstdOutputStream() override
    {
        if (m_cctx != nullptr) {
            ZSTD_freeCCtx(m_cctx);
        }
    }

    void write(const void *buffer, size_t size) override
    {
        ZSTD_inBuffer in{buffer, size, 0};
        m_uncompressed += size;
        while (in.pos < in.size) {
            pump(in, ZSTD_e_continue);
        }
    }

    void finish()
    {
        if (m_finished) {
            return;
        }
        ZSTD_inBuffer in{nullptr, 0, 0};
        size_t rc = 1;
        while (rc != 0) {
            rc = pump(in, ZSTD_e_end);
        }
        ZSTD_freeCCtx(m_cctx);
        m_cctx = nullptr;
        m_finished = true;
        m_out.resize(m_used);
        std::memcpy(m_out.data(), kRoomZstdMagic, sizeof(kRoomZstdMagic));
        writeLe64(m_out.data() + sizeof(kRoomZstdMagic), m_uncompressed);
    }

    std::vector<std::uint8_t> take()
    {
        return std::move(m_out);
    }

private:
    size_t pump(ZSTD_inBuffer &in, ZSTD_EndDirective mode)
    {
        if (m_out.size() - m_used < kDeflateChunk) {
            m_out.resize(m_used + kDeflateChunk);
        }
        ZSTD_outBuffer out{m_out.data() + m_used, m_out.size() - m_used, 0};
        const size_t rc = ZSTD_compressStream2(m_cctx, &out, &in, mode);
        if (ZSTD_isError(rc)) {
            throw std::runtime_error(ZSTD_getErrorName(rc));
        }
        m_used += out.pos;
        return rc;
    }

    ZSTD_CCtx *m_cctx = nullptr;
    std::vector<std::uint8_t> m_out;
    std::size_t m_used = 0;
    std::uint64_t m_uncompressed = 0;
    bool m_finished = false;
};

std::vector<std::uint8_t> inflateRoomZstd(const std::uint8_t *bytes, std::size_t size)
{
    const std::uint64_t uncompressed = readLe64(bytes + sizeof(kRoomZstdMagic));
    if (uncompressed == 0 || uncompressed > (16ull << 30)) {
        throw std::runtime_error("Invalid ROOMZ uncompressed size");
    }
    const std::uint8_t *payload = bytes + kRoomZHeaderSize;
    const std::size_t payloadSize = size - kRoomZHeaderSize;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(uncompressed));
    const size_t got = ZSTD_decompress(out.data(), out.size(), payload, payloadSize);
    if (ZSTD_isError(got) || got != uncompressed) {
        throw std::runtime_error("zstd decompress failed for ROOM payload");
    }
    return out;
}

std::vector<std::uint8_t> inflateRoomZ(const std::uint8_t *bytes, std::size_t size)
{
    const std::uint64_t uncompressed = readLe64(bytes + sizeof(kRoomZMagic));
    if (uncompressed == 0 || uncompressed > (16ull << 30)) {
        throw std::runtime_error("Invalid ROOMZ uncompressed size");
    }
    const std::uint8_t *payload = bytes + kRoomZHeaderSize;
    const std::size_t payloadSize = size - kRoomZHeaderSize;

    std::vector<std::uint8_t> out(static_cast<std::size_t>(uncompressed));
    if (libdeflate_decompressor *decompressor = libdeflate_alloc_decompressor()) {
        std::size_t actual = 0;
        const libdeflate_result rc = libdeflate_zlib_decompress(
            decompressor, payload, payloadSize, out.data(), out.size(), &actual);
        libdeflate_free_decompressor(decompressor);
        if (rc == LIBDEFLATE_SUCCESS && actual == uncompressed) {
            return out;
        }
    }
    uLongf outLen = static_cast<uLongf>(out.size());
    const int rc = uncompress(out.data(), &outLen, payload, static_cast<uLong>(payloadSize));
    if (rc != Z_OK || outLen != uncompressed) {
        throw std::runtime_error("zlib uncompress failed for ROOMZ payload");
    }
    return out;
}

} // namespace

bool isRoomZPayload(const void *data, std::size_t size)
{
    if (data == nullptr || size < kRoomZHeaderSize) {
        return false;
    }
    return std::memcmp(data, kRoomZMagic, sizeof(kRoomZMagic)) == 0;
}

bool isRoomZstdPayload(const void *data, std::size_t size)
{
    if (data == nullptr || size < kRoomZHeaderSize) {
        return false;
    }
    return std::memcmp(data, kRoomZstdMagic, sizeof(kRoomZstdMagic)) == 0;
}

std::vector<std::uint8_t> compressRoomPayload(const void *data, std::size_t size, int level)
{
    if (data == nullptr || size == 0) {
        throw std::runtime_error("Cannot compress empty ROOM payload");
    }
    DeflateOutputStream stream(level);
    stream.write(data, size);
    stream.finish();
    return stream.take();
}

std::vector<std::uint8_t> compressRoomMessage(capnp::MessageBuilder &message, int level)
{
    DeflateOutputStream stream(level);
    capnp::writeMessage(stream, message);
    stream.finish();
    return stream.take();
}

std::vector<std::uint8_t> compressRoomMessageZstd(capnp::MessageBuilder &message, int level)
{
    ZstdOutputStream stream(level);
    capnp::writeMessage(stream, message);
    stream.finish();
    return stream.take();
}

std::vector<std::uint8_t> decodeRoomFileBytes(const void *data, std::size_t size)
{
    if (data == nullptr || size == 0) {
        throw std::runtime_error("Empty ROOM file");
    }
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    if (isRoomZstdPayload(bytes, size)) {
        return inflateRoomZstd(bytes, size);
    }
    if (!isRoomZPayload(bytes, size)) {
        return std::vector<std::uint8_t>(bytes, bytes + size);
    }
    return inflateRoomZ(bytes, size);
}

namespace {
thread_local RoomFileReadTiming g_lastReadTiming;
}

RoomFileReadTiming lastRoomFileReadTiming()
{
    return g_lastReadTiming;
}

namespace {

struct RoomFileStamp {
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    bool ok = false;
};

RoomFileStamp roomFileStamp(const std::string &path)
{
    RoomFileStamp stamp;
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path.c_str(), &st) != 0) {
        return stamp;
    }
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
        return stamp;
    }
#endif
    stamp.size = static_cast<std::uint64_t>(st.st_size);
    stamp.mtime = static_cast<std::int64_t>(st.st_mtime);
    stamp.ok = true;
    return stamp;
}

struct InflatedRoomCache {
    std::mutex mutex;
    std::string path;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
};

InflatedRoomCache &inflatedRoomCache()
{
    static InflatedRoomCache cache;
    return cache;
}

} // namespace

std::shared_ptr<const std::vector<std::uint8_t>> readRoomFileBytesShared(const std::string &path)
{
    const RoomFileStamp stamp = roomFileStamp(path);
    InflatedRoomCache &cache = inflatedRoomCache();
    // Hold the lock across the inflate so hierarchy sniff and snapshot share one decompress.
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (stamp.ok && cache.bytes && cache.path == path && cache.size == stamp.size
        && cache.mtime == stamp.mtime) {
        g_lastReadTiming.disk_s = 0;
        g_lastReadTiming.inflate_s = 0;
        return cache.bytes;
    }

    const auto diskStarted = std::chrono::steady_clock::now();
    std::vector<std::uint8_t> raw = readFileBytes(path);
    const double disk_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - diskStarted).count();
    const bool zstd = isRoomZstdPayload(raw.data(), raw.size());
    std::shared_ptr<const std::vector<std::uint8_t>> bytes;
    if (!zstd && !isRoomZPayload(raw.data(), raw.size())) {
        g_lastReadTiming.disk_s = disk_s;
        g_lastReadTiming.inflate_s = 0;
        bytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(raw));
    } else {
        const auto inflateStarted = std::chrono::steady_clock::now();
        std::vector<std::uint8_t> inflated = zstd ? inflateRoomZstd(raw.data(), raw.size())
                                                 : inflateRoomZ(raw.data(), raw.size());
        const double inflate_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - inflateStarted).count();
        g_lastReadTiming.disk_s = disk_s;
        g_lastReadTiming.inflate_s = inflate_s;
        bytes = std::make_shared<const std::vector<std::uint8_t>>(std::move(inflated));
    }

    // One cached payload: hierarchy sniff and the snapshot overview share the inflate.
    // Skip huge messages so a multi-GB file does not stay resident.
    constexpr std::size_t kMaxCachedBytes = 1536ull * 1024ull * 1024ull;
    if (stamp.ok && bytes && bytes->size() <= kMaxCachedBytes) {
        cache.path = path;
        cache.size = stamp.size;
        cache.mtime = stamp.mtime;
        cache.bytes = bytes;
    }
    return bytes;
}

std::vector<std::uint8_t> readRoomFileBytes(const std::string &path)
{
    const std::shared_ptr<const std::vector<std::uint8_t>> bytes = readRoomFileBytesShared(path);
    if (!bytes) {
        return {};
    }
    return *bytes;
}

namespace {

bool readRoomHeader(const std::string &path, std::uint8_t *header, std::size_t headerSize)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    in.read(reinterpret_cast<char *>(header), static_cast<std::streamsize>(headerSize));
    return in.good() || in.gcount() == static_cast<std::streamsize>(headerSize);
}

} // namespace

RoomMessageSource openRoomMessageSource(const std::string &path)
{
    std::uint8_t header[kRoomZHeaderSize] = {};
    const bool haveHeader = readRoomHeader(path, header, sizeof(header));
    const bool compressed = haveHeader
        && (isRoomZPayload(header, sizeof(header)) || isRoomZstdPayload(header, sizeof(header)));
    if (!compressed) {
        try {
            auto mapped = std::make_shared<MappedFile>(path);
            if (mapped->data() != nullptr && mapped->size() > 0) {
                RoomMessageSource source;
                source.bytes = static_cast<const std::uint8_t *>(mapped->data());
                source.size = static_cast<std::size_t>(mapped->size());
                source.hold = std::shared_ptr<const void>(std::move(mapped));
                g_lastReadTiming.disk_s = 0;
                g_lastReadTiming.inflate_s = 0;
                return source;
            }
        } catch (const std::exception &) {
            // Fall back to a copied read when the mapping cannot be created.
        }
    }

    const std::shared_ptr<const std::vector<std::uint8_t>> bytes = readRoomFileBytesShared(path);
    RoomMessageSource source;
    if (bytes) {
        source.bytes = bytes->data();
        source.size = bytes->size();
        source.hold = std::shared_ptr<const void>(bytes);
    }
    return source;
}

} // namespace room
