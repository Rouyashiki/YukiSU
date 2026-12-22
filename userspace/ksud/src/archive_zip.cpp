#include "archive_zip.hpp"

#include <fcntl.h>
#include <lzma.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstring>
#include <memory>
#include <vector>

namespace ksud {
namespace {

constexpr uint32_t kSigLocalFileHeader = 0x04034b50U;
constexpr uint32_t kSigCentralDirHeader = 0x02014b50U;
constexpr uint32_t kSigEocd = 0x06054b50U;
constexpr uint32_t kSigZip64Eocd = 0x06064b50U;
constexpr uint32_t kSigZip64Locator = 0x07064b50U;

constexpr uint16_t kExtraZip64 = 0x0001U;
constexpr uint16_t kExtraWinZipAes = 0x9901U;

constexpr uint16_t kFlagEncryptedMask = (1U << 0U) | (1U << 6U) | (1U << 13U);
constexpr uint16_t kFlagLzmaEos = (1U << 1U);

constexpr uint16_t kMethodStore = 0U;
constexpr uint16_t kMethodDeflate = 8U;
constexpr uint16_t kMethodLzma = 14U;
constexpr uint16_t kMethodXz = 95U;
constexpr uint16_t kMethodWinZipAes = 99U;

constexpr uint8_t kOpsysUnix = 3U;
constexpr uint64_t kLzmaMemLimit = 128ULL * 1024ULL * 1024ULL;
constexpr size_t kIoChunkSize = 65536U;

struct CentralRecord {
    std::string name;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint64_t local_offset = 0;
    uint32_t crc = 0;
    uint32_t attributes = 0;
    uint16_t flags = 0;
    uint16_t method = 0;
    uint8_t host_os = 0;
    bool encrypted = false;
};

struct DirectoryBounds {
    uint64_t count = 0;
    uint64_t bytes = 0;
    uint64_t offset = 0;
};

uint64_t little_endian(const unsigned char* data, size_t size) {
    uint64_t result = 0;
    for (size_t i = 0; i < size; ++i)
        result |= uint64_t{data[i]} << (8U * i);
    return result;
}

bool read_at(int fd, unsigned char* data, size_t size, uint64_t offset) {
    const auto max_off = static_cast<uint64_t>(std::numeric_limits<off_t>::max());
    if (offset > max_off || size > max_off - offset)
        return false;
    size_t done = 0;
    while (done < size) {
        const ssize_t count =
            pread(fd, data + done, size - done, static_cast<off_t>(offset + done));
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return false;
        done += static_cast<size_t>(count);
    }
    return true;
}

bool find_directory(int fd, uint64_t file_size, const ZipLimits& limits, DirectoryBounds& out) {
    if (file_size < 22)
        return false;
    std::vector<unsigned char> tail(static_cast<size_t>(std::min<uint64_t>(file_size, 65557)));
    const uint64_t tail_offset = file_size - tail.size();
    if (!read_at(fd, tail.data(), tail.size(), tail_offset))
        return false;
    for (size_t pos = tail.size() - 22;; --pos) {
        const auto* end = tail.data() + pos;
        if (little_endian(end, 4) == kSigEocd &&
            little_endian(end + 20, 2) == tail.size() - pos - 22) {
            if (little_endian(end + 4, 2) != 0 || little_endian(end + 6, 2) != 0)
                return false;
            uint64_t count = little_endian(end + 10, 2);
            uint64_t bytes = little_endian(end + 12, 4);
            uint64_t offset = little_endian(end + 16, 4);
            uint64_t directory_end = tail_offset + pos;
            if (count == 0xffffU || bytes == 0xffffffffULL || offset == 0xffffffffULL) {
                std::array<unsigned char, 20> locator{};
                std::array<unsigned char, 56> zip64{};
                if (directory_end < locator.size() ||
                    !read_at(fd, locator.data(), locator.size(), directory_end - locator.size()) ||
                    little_endian(locator.data(), 4) != kSigZip64Locator ||
                    little_endian(locator.data() + 4, 4) != 0 ||
                    little_endian(locator.data() + 16, 4) != 1)
                    return false;
                const uint64_t zip64_offset = little_endian(locator.data() + 8, 8);
                if (zip64_offset > directory_end - locator.size() ||
                    directory_end - locator.size() - zip64_offset < zip64.size() ||
                    !read_at(fd, zip64.data(), zip64.size(), zip64_offset) ||
                    little_endian(zip64.data(), 4) != kSigZip64Eocd ||
                    little_endian(zip64.data() + 4, 8) < 44 ||
                    little_endian(zip64.data() + 16, 4) != 0 ||
                    little_endian(zip64.data() + 20, 4) != 0)
                    return false;
                count = little_endian(zip64.data() + 32, 8);
                if (little_endian(zip64.data() + 24, 8) != count)
                    return false;
                bytes = little_endian(zip64.data() + 40, 8);
                offset = little_endian(zip64.data() + 48, 8);
                directory_end = zip64_offset;
            } else if (little_endian(end + 8, 2) != count) {
                return false;
            }
            if (count > limits.entries || bytes > limits.directory_size || offset > directory_end ||
                bytes > directory_end - offset)
                return false;
            out.count = count;
            out.bytes = bytes;
            out.offset = offset;
            return true;
        }
        if (pos == 0)
            break;
    }
    return false;
}

bool supported_method(uint16_t method) {
    switch (method) {
    case kMethodStore:
    case kMethodDeflate:
    case kMethodLzma:
    case kMethodXz:
        return true;
    default:
        return false;
    }
}

bool parse_central_extra(const unsigned char* extra, size_t extra_len, bool need_uncomp,
                         bool need_comp, bool need_offset, bool need_disk, CentralRecord& record,
                         uint32_t& disk_number) {
    bool resolved_zip64 = !(need_uncomp || need_comp || need_offset || need_disk);
    size_t cursor = 0;
    while (cursor + 4 <= extra_len) {
        const auto header_id = static_cast<uint16_t>(little_endian(extra + cursor, 2));
        const auto field_len = static_cast<size_t>(little_endian(extra + cursor + 2, 2));
        cursor += 4;
        if (field_len > extra_len - cursor)
            return false;
        const auto* payload = extra + cursor;
        if (header_id == kExtraWinZipAes) {
            record.encrypted = true;
        } else if (header_id == kExtraZip64 && !resolved_zip64) {
            size_t pos = 0;
            if (need_uncomp) {
                if (field_len - pos < 8)
                    return false;
                record.uncomp_size = little_endian(payload + pos, 8);
                pos += 8;
            }
            if (need_comp) {
                if (field_len - pos < 8)
                    return false;
                record.comp_size = little_endian(payload + pos, 8);
                pos += 8;
            }
            if (need_offset) {
                if (field_len - pos < 8)
                    return false;
                record.local_offset = little_endian(payload + pos, 8);
                pos += 8;
            }
            if (need_disk) {
                if (field_len - pos < 4)
                    return false;
                disk_number = static_cast<uint32_t>(little_endian(payload + pos, 4));
            }
            resolved_zip64 = true;
        }
        cursor += field_len;
    }
    return resolved_zip64 && disk_number == 0;
}

bool parse_central_directory(int fd, const DirectoryBounds& bounds,
                             std::vector<CentralRecord>& records, std::string& error) {
    std::vector<unsigned char> buf(static_cast<size_t>(bounds.bytes));
    if (bounds.bytes != 0 && !read_at(fd, buf.data(), buf.size(), bounds.offset)) {
        error = "Cannot read ZIP central directory";
        return false;
    }
    records.clear();
    records.reserve(static_cast<size_t>(bounds.count));

    size_t cursor = 0;
    for (uint64_t idx = 0; idx < bounds.count; ++idx) {
        if (buf.size() - cursor < 46 ||
            little_endian(buf.data() + cursor, 4) != kSigCentralDirHeader) {
            error = "Corrupt ZIP central directory header";
            return false;
        }
        const auto* hdr = buf.data() + cursor;
        const auto version_made = static_cast<uint16_t>(little_endian(hdr + 4, 2));
        const auto flags = static_cast<uint16_t>(little_endian(hdr + 8, 2));
        const auto method = static_cast<uint16_t>(little_endian(hdr + 10, 2));
        const auto crc = static_cast<uint32_t>(little_endian(hdr + 16, 4));
        const uint64_t comp32 = little_endian(hdr + 20, 4);
        const uint64_t uncomp32 = little_endian(hdr + 24, 4);
        const auto name_len = static_cast<size_t>(little_endian(hdr + 28, 2));
        const auto extra_len = static_cast<size_t>(little_endian(hdr + 30, 2));
        const auto comment_len = static_cast<size_t>(little_endian(hdr + 32, 2));
        const auto disk16 = static_cast<uint16_t>(little_endian(hdr + 34, 2));
        const auto ext_attr = static_cast<uint32_t>(little_endian(hdr + 38, 4));
        const uint64_t offset32 = little_endian(hdr + 42, 4);

        const size_t total_header = 46 + name_len + extra_len + comment_len;
        if (total_header > buf.size() - cursor) {
            error = "Truncated ZIP central directory entry";
            return false;
        }
        const auto* name_ptr = reinterpret_cast<const char*>(hdr + 46);
        if (name_len == 0 || std::memchr(name_ptr, '\0', name_len) != nullptr) {
            error = "ZIP entry has incomplete metadata";
            return false;
        }

        CentralRecord record;
        record.name.assign(name_ptr, name_len);
        record.comp_size = comp32;
        record.uncomp_size = uncomp32;
        record.local_offset = offset32;
        record.crc = crc;
        record.attributes = ext_attr;
        record.flags = flags;
        record.method = method;
        record.host_os = static_cast<uint8_t>(version_made >> 8U);
        record.encrypted = (flags & kFlagEncryptedMask) != 0 || method == kMethodWinZipAes;

        uint32_t disk_number = disk16;
        if (!parse_central_extra(hdr + 46 + name_len, extra_len, uncomp32 == 0xffffffffULL,
                                 comp32 == 0xffffffffULL, offset32 == 0xffffffffULL,
                                 disk16 == 0xffffU, record, disk_number)) {
            error = "Invalid ZIP64 extra field";
            return false;
        }
        if (record.local_offset >= bounds.offset || bounds.offset - record.local_offset < 30 ||
            record.comp_size > bounds.offset - record.local_offset - 30) {
            error = "ZIP entry offset out of bounds";
            return false;
        }

        records.push_back(std::move(record));
        cursor += total_header;
    }

    if (cursor != buf.size()) {
        error = "ZIP central directory size mismatch";
        return false;
    }
    return true;
}

class ScopedFd {
public:
    explicit ScopedFd(int fd) : fd_(fd) {}
    ~ScopedFd() { reset(-1); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&&) = delete;
    ScopedFd& operator=(ScopedFd&&) = delete;
    [[nodiscard]] int get() const { return fd_; }
    int release() {
        const int current = fd_;
        fd_ = -1;
        return current;
    }
    void reset(int fd) {
        if (fd_ >= 0)
            close(fd_);
        fd_ = fd;
    }

private:
    int fd_;
};

class ZlibGuard {
public:
    explicit ZlibGuard(z_stream* stream) : stream_(stream) {}
    ~ZlibGuard() {
        if (stream_ != nullptr)
            inflateEnd(stream_);
    }
    ZlibGuard(const ZlibGuard&) = delete;
    ZlibGuard& operator=(const ZlibGuard&) = delete;
    ZlibGuard(ZlibGuard&&) = delete;
    ZlibGuard& operator=(ZlibGuard&&) = delete;

private:
    z_stream* stream_;
};

class LzmaGuard {
public:
    explicit LzmaGuard(lzma_stream* stream) : stream_(stream) {}
    ~LzmaGuard() {
        if (stream_ != nullptr)
            lzma_end(stream_);
    }
    LzmaGuard(const LzmaGuard&) = delete;
    LzmaGuard& operator=(const LzmaGuard&) = delete;
    LzmaGuard(LzmaGuard&&) = delete;
    LzmaGuard& operator=(LzmaGuard&&) = delete;

private:
    lzma_stream* stream_;
};

bool emit_output(const unsigned char* data, size_t size, uint64_t expected_total, uint64_t& total,
                 uLong& running_crc, std::string* text, int fd, std::string& error) {
    if (size == 0)
        return true;
    if (total > expected_total || size > expected_total - total) {
        error = "ZIP entry exceeds its declared size";
        return false;
    }
    running_crc = crc32(running_crc, data, static_cast<uInt>(size));
    if (text != nullptr) {
        text->append(reinterpret_cast<const char*>(data), size);
    } else {
        size_t written = 0;
        while (written < size) {
            const ssize_t bytes =
                write(fd, reinterpret_cast<const char*>(data + written), size - written);
            if (bytes < 0 && errno == EINTR)
                continue;
            if (bytes <= 0) {
                error = "Cannot write archive entry: " + std::string(strerror(errno));
                return false;
            }
            written += static_cast<size_t>(bytes);
        }
    }
    total += size;
    return true;
}

bool decode_store(int archive_fd, uint64_t data_offset, const CentralRecord& record,
                  std::string* text, int out_fd, uint64_t& total_out, uLong& running_crc,
                  std::string& error) {
    if (record.comp_size != record.uncomp_size) {
        error = "Stored ZIP entry size mismatch";
        return false;
    }
    std::array<unsigned char, kIoChunkSize> buf{};
    uint64_t remaining = record.comp_size;
    uint64_t offset = data_offset;
    while (remaining > 0) {
        const auto chunk = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
        if (!read_at(archive_fd, buf.data(), chunk, offset)) {
            error = "Cannot read ZIP entry payload";
            return false;
        }
        if (!emit_output(buf.data(), chunk, record.uncomp_size, total_out, running_crc, text,
                         out_fd, error))
            return false;
        offset += chunk;
        remaining -= chunk;
    }
    return true;
}

bool decode_deflate(int archive_fd, uint64_t data_offset, const CentralRecord& record,
                    std::string* text, int out_fd, uint64_t& total_out, uLong& running_crc,
                    std::string& error) {
    z_stream strm{};
    if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        error = "Cannot initialize DEFLATE decoder";
        return false;
    }
    const ZlibGuard guard(&strm);
    std::array<unsigned char, kIoChunkSize> in_buf{};
    std::array<unsigned char, kIoChunkSize> out_buf{};
    uint64_t remaining = record.comp_size;
    uint64_t offset = data_offset;
    int status = Z_OK;

    while (status != Z_STREAM_END) {
        if (strm.avail_in == 0 && remaining > 0) {
            const auto chunk = static_cast<size_t>(std::min<uint64_t>(remaining, in_buf.size()));
            if (!read_at(archive_fd, in_buf.data(), chunk, offset)) {
                error = "Cannot read DEFLATE entry payload";
                return false;
            }
            offset += chunk;
            remaining -= chunk;
            strm.next_in = in_buf.data();
            strm.avail_in = static_cast<uInt>(chunk);
        }
        strm.next_out = out_buf.data();
        strm.avail_out = static_cast<uInt>(out_buf.size());
        const uInt prev_in = strm.avail_in;
        status = inflate(&strm, Z_NO_FLUSH);
        if (status != Z_OK && status != Z_STREAM_END && status != Z_BUF_ERROR) {
            error = "Corrupt DEFLATE stream in ZIP entry";
            return false;
        }
        const size_t produced = out_buf.size() - strm.avail_out;
        if (!emit_output(out_buf.data(), produced, record.uncomp_size, total_out, running_crc, text,
                         out_fd, error))
            return false;
        if (status != Z_STREAM_END && produced == 0 && strm.avail_in == prev_in && remaining == 0) {
            error = "Truncated DEFLATE stream in ZIP entry";
            return false;
        }
    }
    if (remaining != 0 || strm.avail_in != 0) {
        error = "Trailing bytes after DEFLATE stream in ZIP entry";
        return false;
    }
    return true;
}

bool decode_lzma_or_xz(int archive_fd, uint64_t data_offset, const CentralRecord& record,
                       std::string* text, int out_fd, uint64_t& total_out, uLong& running_crc,
                       std::string& error) {
    lzma_stream strm = LZMA_STREAM_INIT;
    uint64_t remaining = record.comp_size;
    uint64_t offset = data_offset;
    std::array<unsigned char, 13> synthetic_header{};
    bool feed_synthetic = false;

    if (record.method == kMethodXz) {
        if (lzma_stream_decoder(&strm, kLzmaMemLimit, 0) != LZMA_OK) {
            error = "Cannot initialize XZ decoder";
            return false;
        }
    } else {
        std::array<unsigned char, 9> zip_lzma_hdr{};
        if (remaining < zip_lzma_hdr.size() ||
            !read_at(archive_fd, zip_lzma_hdr.data(), zip_lzma_hdr.size(), offset) ||
            little_endian(zip_lzma_hdr.data() + 2, 2) != 5) {
            error = "Invalid ZIP LZMA header";
            return false;
        }
        offset += zip_lzma_hdr.size();
        remaining -= zip_lzma_hdr.size();
        std::memcpy(synthetic_header.data(), zip_lzma_hdr.data() + 4, 5);
        const uint64_t header_size =
            (record.flags & kFlagLzmaEos) != 0 ? UINT64_MAX : record.uncomp_size;
        for (size_t i = 0; i < 8; ++i)
            synthetic_header[5 + i] = static_cast<unsigned char>((header_size >> (8U * i)) & 0xffU);
        if (lzma_alone_decoder(&strm, kLzmaMemLimit) != LZMA_OK) {
            error = "Cannot initialize LZMA decoder";
            return false;
        }
        feed_synthetic = true;
    }

    const LzmaGuard guard(&strm);
    std::array<unsigned char, kIoChunkSize> in_buf{};
    std::array<unsigned char, kIoChunkSize> out_buf{};
    if (feed_synthetic) {
        strm.next_in = synthetic_header.data();
        strm.avail_in = synthetic_header.size();
    }

    lzma_ret status = LZMA_OK;
    while (status != LZMA_STREAM_END) {
        if (strm.avail_in == 0 && remaining > 0) {
            const auto chunk = static_cast<size_t>(std::min<uint64_t>(remaining, in_buf.size()));
            if (!read_at(archive_fd, in_buf.data(), chunk, offset)) {
                error = "Cannot read LZMA/XZ entry payload";
                return false;
            }
            offset += chunk;
            remaining -= chunk;
            strm.next_in = in_buf.data();
            strm.avail_in = chunk;
        }
        strm.next_out = out_buf.data();
        strm.avail_out = out_buf.size();
        const size_t prev_in = strm.avail_in;
        const lzma_action action = (remaining == 0) ? LZMA_FINISH : LZMA_RUN;
        status = lzma_code(&strm, action);
        if (status != LZMA_OK && status != LZMA_STREAM_END) {
            error = "Corrupt LZMA/XZ stream in ZIP entry";
            return false;
        }
        const size_t produced = out_buf.size() - strm.avail_out;
        if (!emit_output(out_buf.data(), produced, record.uncomp_size, total_out, running_crc, text,
                         out_fd, error))
            return false;
        if (status != LZMA_STREAM_END && produced == 0 && strm.avail_in == prev_in &&
            remaining == 0) {
            error = "Truncated LZMA/XZ stream in ZIP entry";
            return false;
        }
    }
    if (remaining != 0 || strm.avail_in != 0) {
        error = "Trailing bytes after LZMA/XZ stream in ZIP entry";
        return false;
    }
    return true;
}

}  // namespace

struct ZipReader::Archive {
    ScopedFd fd{-1};
    uint64_t cd_offset = 0;
    std::vector<CentralRecord> entries;
};

ZipReader::ZipReader(const std::filesystem::path& path, ZipLimits limits) {
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        error_ = "Cannot open archive: " + std::string(strerror(errno));
        return;
    }
    ScopedFd owned_fd(fd);
    struct stat status{};
    DirectoryBounds bounds{};
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        static_cast<uint64_t>(status.st_size) > limits.package_size ||
        !find_directory(fd, static_cast<uint64_t>(status.st_size), limits, bounds)) {
        error_ = "Invalid archive or ZIP directory exceeds limits";
        return;
    }

    auto parsed = std::make_unique<Archive>();
    parsed->cd_offset = bounds.offset;
    if (!parse_central_directory(fd, bounds, parsed->entries, error_))
        return;

    parsed->fd.reset(owned_fd.release());
    archive_ = parsed.release();
}

ZipReader::~ZipReader() {
    delete archive_;
}

uint64_t ZipReader::entry_count() const {
    return archive_ == nullptr ? 0 : static_cast<uint64_t>(archive_->entries.size());
}

bool ZipReader::entry(uint64_t index, ZipEntry& result) {
    if (archive_ == nullptr || index >= archive_->entries.size()) {
        error_ = "ZIP entry index out of range";
        return false;
    }
    const auto& record = archive_->entries[static_cast<size_t>(index)];
    result.name = record.name;
    result.size = record.uncomp_size;
    result.attributes = record.attributes;
    result.method = record.method;
    result.directory = result.name.back() == '/';
    result.symlink =
        record.host_os == kOpsysUnix && ((record.attributes >> 16U) & S_IFMT) == S_IFLNK;
    result.encrypted = record.encrypted;
    result.supported = !record.encrypted && supported_method(record.method);
    return true;
}

bool ZipReader::read_entry(uint64_t index, uint64_t limit, std::string* text, int fd,
                           bool symlink) {
    ZipEntry metadata;
    if (!entry(index, metadata))
        return false;
    if (metadata.directory || metadata.symlink != symlink || metadata.encrypted ||
        !metadata.supported || metadata.size > limit) {
        error_ = "ZIP entry is unsupported or exceeds the size limit";
        return false;
    }

    const auto& record = archive_->entries[static_cast<size_t>(index)];
    std::array<unsigned char, 30> local_hdr{};
    if (!read_at(archive_->fd.get(), local_hdr.data(), local_hdr.size(), record.local_offset) ||
        little_endian(local_hdr.data(), 4) != kSigLocalFileHeader) {
        error_ = "Corrupt ZIP local file header";
        return false;
    }
    const auto local_flags = static_cast<uint16_t>(little_endian(local_hdr.data() + 6, 2));
    const auto local_method = static_cast<uint16_t>(little_endian(local_hdr.data() + 8, 2));
    const uint64_t local_name_len = little_endian(local_hdr.data() + 26, 2);
    const uint64_t local_extra_len = little_endian(local_hdr.data() + 28, 2);
    const uint64_t header_bytes = 30 + local_name_len + local_extra_len;
    if ((local_flags & kFlagEncryptedMask) != 0 || local_method != record.method ||
        header_bytes > archive_->cd_offset - record.local_offset ||
        record.comp_size > archive_->cd_offset - record.local_offset - header_bytes) {
        error_ = "Inconsistent ZIP local file header";
        return false;
    }

    const uint64_t data_offset = record.local_offset + header_bytes;
    if (text != nullptr)
        text->reserve(static_cast<size_t>(std::min<uint64_t>(record.uncomp_size, kIoChunkSize)));

    uint64_t total_out = 0;
    uLong running_crc = crc32(0L, Z_NULL, 0);
    bool decoded = false;
    switch (record.method) {
    case kMethodStore:
        decoded = decode_store(archive_->fd.get(), data_offset, record, text, fd, total_out,
                               running_crc, error_);
        break;
    case kMethodDeflate:
        decoded = decode_deflate(archive_->fd.get(), data_offset, record, text, fd, total_out,
                                 running_crc, error_);
        break;
    case kMethodLzma:
    case kMethodXz:
        decoded = decode_lzma_or_xz(archive_->fd.get(), data_offset, record, text, fd, total_out,
                                    running_crc, error_);
        break;
    default:
        error_ = "Unsupported ZIP compression method";
        return false;
    }
    if (!decoded)
        return false;
    if (total_out != record.uncomp_size) {
        error_ = "ZIP entry length mismatch";
        return false;
    }
    if (static_cast<uint32_t>(running_crc) != record.crc) {
        error_ = "ZIP entry CRC mismatch";
        return false;
    }
    return true;
}

std::optional<std::string> ZipReader::read_text(uint64_t index, uint64_t limit) {
    std::string text;
    if (!read_entry(index, limit, &text, -1))
        return std::nullopt;
    return text;
}

bool ZipReader::extract_to_fd(uint64_t index, int fd, uint64_t limit) {
    return read_entry(index, limit, nullptr, fd);
}

bool ZipReader::extract_to_directory(const std::filesystem::path& destination,
                                     std::string_view excluded) {
    const ScopedFd root(open(destination.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (!valid() || root.get() < 0) {
        error_ = "Cannot open extraction directory";
        return false;
    }
    for (uint64_t index = 0; index < entry_count(); ++index) {
        ZipEntry metadata;
        if (!entry(index, metadata))
            return false;
        std::replace(metadata.name.begin(), metadata.name.end(), '\\', '/');
        if (metadata.name.front() == '/' ||
            (metadata.name.size() >= 2 && metadata.name[1] == ':')) {
            error_ = "Absolute ZIP entry path";
            return false;
        }
        std::vector<std::string> parts;
        for (const auto& part : std::filesystem::path(metadata.name)) {
            if (part == "..") {
                error_ = "Parent traversal in ZIP entry path";
                return false;
            }
            if (!part.empty() && part != ".")
                parts.push_back(part.string());
        }
        if (parts.empty()) {
            if (metadata.directory)
                continue;
            error_ = "Empty ZIP entry path";
            return false;
        }
        if (!excluded.empty() && parts.front() == excluded)
            continue;
        if (metadata.encrypted || !metadata.supported) {
            error_ = "Unsupported ZIP entry";
            return false;
        }
        ScopedFd directory(fcntl(root.get(), F_DUPFD_CLOEXEC, 0));
        if (directory.get() < 0) {
            error_ = "Cannot duplicate extraction directory: " + std::string(strerror(errno));
            return false;
        }
        const size_t directories = parts.size() - (metadata.directory ? 0U : 1U);
        for (size_t part = 0; part < directories; ++part) {
            if (mkdirat(directory.get(), parts[part].c_str(), 0755) != 0 && errno != EEXIST) {
                error_ = "Cannot create ZIP directory: " + std::string(strerror(errno));
                return false;
            }
            // Never follow a previously extracted symlink while writing later entries.
            directory.reset(openat(directory.get(), parts[part].c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (directory.get() < 0) {
                error_ = "Unsafe ZIP directory: " + std::string(strerror(errno));
                return false;
            }
        }
        if (metadata.directory)
            continue;
        if (metadata.symlink) {
            std::string target;
            if (!read_entry(index, PATH_MAX - 1, &target, -1, true))
                return false;
            if (target.empty() || target.find('\0') != std::string::npos ||
                symlinkat(target.c_str(), directory.get(), parts.back().c_str()) != 0) {
                error_ = "Cannot create ZIP symlink";
                return false;
            }
            continue;
        }
        const ScopedFd output(openat(directory.get(), parts.back().c_str(),
                                     O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (output.get() < 0) {
            error_ = "Cannot create ZIP file: " + std::string(strerror(errno));
            return false;
        }
        if (!extract_to_fd(index, output.get(), metadata.size))
            return false;
        mode_t mode = static_cast<mode_t>(metadata.attributes >> 16U) & 0777;
        if (mode == 0)
            mode = 0644;
        if (fchmod(output.get(), mode) != 0) {
            error_ = "Cannot set ZIP file permissions: " + std::string(strerror(errno));
            return false;
        }
    }
    return true;
}

}  // namespace ksud
