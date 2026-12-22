#include "../src/archive_zip.hpp"

#include <fcntl.h>
#include <lzma.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void append_le(std::vector<uint8_t>& out, uint64_t val, size_t width) {
    for (size_t i = 0; i < width; ++i)
        out.push_back(static_cast<uint8_t>((val >> (8U * i)) & 0xffU));
}

struct TestMember {
    std::string name;
    std::string payload;
    uint16_t method = 0;
    uint16_t flags = 0;
    uint8_t host_os = 3;
    uint32_t mode = 0100644;
    bool zip64_entry = false;
    bool corrupt_crc = false;
    bool lzma_eos = false;
    bool trailing_garbage = false;
    uint64_t declared_uncomp_override = 0;
};

std::vector<uint8_t> compress_deflate_raw(const std::string& data) {
    z_stream strm{};
    assert(deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8,
                        Z_DEFAULT_STRATEGY) == Z_OK);
    std::vector<uint8_t> out(deflateBound(&strm, data.size()) + 32);
    strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    strm.avail_in = static_cast<uInt>(data.size());
    strm.next_out = out.data();
    strm.avail_out = static_cast<uInt>(out.size());
    assert(deflate(&strm, Z_FINISH) == Z_STREAM_END);
    out.resize(out.size() - strm.avail_out);
    assert(deflateEnd(&strm) == Z_OK);
    return out;
}

std::vector<uint8_t> compress_xz_stream(const std::string& data) {
    std::vector<uint8_t> out(lzma_stream_buffer_bound(data.size()) + 64);
    size_t pos = 0;
    assert(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC32, nullptr,
                                   reinterpret_cast<const uint8_t*>(data.data()), data.size(),
                                   out.data(), &pos, out.size()) == LZMA_OK);
    out.resize(pos);
    return out;
}

std::vector<uint8_t> compress_zip_lzma(const std::string& data) {
    lzma_options_lzma opt{};
    assert(!lzma_lzma_preset(&opt, LZMA_PRESET_DEFAULT));
    lzma_filter filters[2] = {
        {LZMA_FILTER_LZMA1, &opt},
        {LZMA_VLI_UNKNOWN, nullptr},
    };
    uint32_t props_size = 0;
    assert(lzma_properties_size(&props_size, &filters[0]) == LZMA_OK && props_size == 5);
    std::vector<uint8_t> out(4 + 5);
    out[0] = 9;
    out[1] = 20;
    out[2] = 5;
    out[3] = 0;
    assert(lzma_properties_encode(&filters[0], out.data() + 4) == LZMA_OK);

    lzma_stream strm = LZMA_STREAM_INIT;
    assert(lzma_raw_encoder(&strm, filters) == LZMA_OK);
    std::vector<uint8_t> raw_buf(data.size() + 1024);
    strm.next_in = reinterpret_cast<const uint8_t*>(data.data());
    strm.avail_in = data.size();
    strm.next_out = raw_buf.data();
    strm.avail_out = raw_buf.size();
    assert(lzma_code(&strm, LZMA_FINISH) == LZMA_STREAM_END);
    const size_t produced = raw_buf.size() - strm.avail_out;
    lzma_end(&strm);
    out.insert(out.end(), raw_buf.begin(), raw_buf.begin() + static_cast<ptrdiff_t>(produced));
    return out;
}

std::vector<uint8_t> compress_zip_lzma_eos(const std::string& data) {
    lzma_options_lzma opt{};
    assert(!lzma_lzma_preset(&opt, LZMA_PRESET_DEFAULT));
    lzma_stream strm = LZMA_STREAM_INIT;
    assert(lzma_alone_encoder(&strm, &opt) == LZMA_OK);
    std::vector<uint8_t> alone_buf(data.size() + 1024);
    strm.next_in = reinterpret_cast<const uint8_t*>(data.data());
    strm.avail_in = data.size();
    strm.next_out = alone_buf.data();
    strm.avail_out = alone_buf.size();
    assert(lzma_code(&strm, LZMA_FINISH) == LZMA_STREAM_END);
    const size_t produced = alone_buf.size() - strm.avail_out;
    lzma_end(&strm);
    assert(produced >= 13);

    std::vector<uint8_t> out(9);
    out[0] = 9;
    out[1] = 20;
    out[2] = 5;
    out[3] = 0;
    std::memcpy(out.data() + 4, alone_buf.data(), 5);
    out.insert(out.end(), alone_buf.begin() + 13,
               alone_buf.begin() + static_cast<ptrdiff_t>(produced));
    return out;
}

void write_zip(const fs::path& path, const std::vector<TestMember>& members,
               bool zip64_eocd = false) {
    std::vector<uint8_t> file_bytes;
    std::vector<uint8_t> cd_bytes;

    for (const auto& m : members) {
        std::vector<uint8_t> comp;
        if (m.method == 0) {
            comp.assign(m.payload.begin(), m.payload.end());
        } else if (m.method == 8) {
            comp = compress_deflate_raw(m.payload);
        } else if (m.method == 95) {
            comp = compress_xz_stream(m.payload);
        } else if (m.method == 14) {
            comp = m.lzma_eos ? compress_zip_lzma_eos(m.payload) : compress_zip_lzma(m.payload);
        } else {
            comp.assign(m.payload.begin(), m.payload.end());
        }
        if (m.trailing_garbage)
            comp.push_back(0x42U);

        uint32_t crc = static_cast<uint32_t>(crc32(crc32(0L, Z_NULL, 0),
                                                   reinterpret_cast<const Bytef*>(m.payload.data()),
                                                   static_cast<uInt>(m.payload.size())));
        if (m.corrupt_crc)
            crc ^= 0x1U;

        const uint64_t declared_uncomp =
            m.declared_uncomp_override != 0 ? m.declared_uncomp_override : m.payload.size();

        const uint64_t local_offset = file_bytes.size();
        // Local file header (simulate data-descriptor zeros when bit 3 is set)
        const bool data_desc = (m.flags & 0x0008U) != 0;
        append_le(file_bytes, 0x04034b50U, 4);
        append_le(file_bytes, 20, 2);
        append_le(file_bytes, m.flags, 2);
        append_le(file_bytes, m.method, 2);
        append_le(file_bytes, 0, 4);
        append_le(file_bytes, data_desc ? 0 : crc, 4);
        append_le(file_bytes, data_desc ? 0 : comp.size(), 4);
        append_le(file_bytes, data_desc ? 0 : declared_uncomp, 4);
        append_le(file_bytes, m.name.size(), 2);
        append_le(file_bytes, 0, 2);
        file_bytes.insert(file_bytes.end(), m.name.begin(), m.name.end());
        file_bytes.insert(file_bytes.end(), comp.begin(), comp.end());

        std::vector<uint8_t> extra;
        if (m.zip64_entry) {
            append_le(extra, 0x0001U, 2);
            append_le(extra, 24, 2);
            append_le(extra, declared_uncomp, 8);
            append_le(extra, comp.size(), 8);
            append_le(extra, local_offset, 8);
        }

        append_le(cd_bytes, 0x02014b50U, 4);
        append_le(cd_bytes, (uint16_t{m.host_os} << 8U) | 20U, 2);
        append_le(cd_bytes, m.zip64_entry ? 45 : 20, 2);
        append_le(cd_bytes, m.flags, 2);
        append_le(cd_bytes, m.method, 2);
        append_le(cd_bytes, 0, 4);
        append_le(cd_bytes, crc, 4);
        append_le(cd_bytes, m.zip64_entry ? 0xffffffffULL : comp.size(), 4);
        append_le(cd_bytes, m.zip64_entry ? 0xffffffffULL : declared_uncomp, 4);
        append_le(cd_bytes, m.name.size(), 2);
        append_le(cd_bytes, extra.size(), 2);
        append_le(cd_bytes, 0, 2);
        append_le(cd_bytes, 0, 2);
        append_le(cd_bytes, 0, 2);
        append_le(cd_bytes, uint64_t{m.mode} << 16U, 4);
        append_le(cd_bytes, m.zip64_entry ? 0xffffffffULL : local_offset, 4);
        cd_bytes.insert(cd_bytes.end(), m.name.begin(), m.name.end());
        cd_bytes.insert(cd_bytes.end(), extra.begin(), extra.end());
    }

    const uint64_t cd_offset = file_bytes.size();
    file_bytes.insert(file_bytes.end(), cd_bytes.begin(), cd_bytes.end());

    if (zip64_eocd) {
        const uint64_t z64_offset = file_bytes.size();
        append_le(file_bytes, 0x06064b50U, 4);
        append_le(file_bytes, 44, 8);
        append_le(file_bytes, 45, 2);
        append_le(file_bytes, 45, 2);
        append_le(file_bytes, 0, 4);
        append_le(file_bytes, 0, 4);
        append_le(file_bytes, members.size(), 8);
        append_le(file_bytes, members.size(), 8);
        append_le(file_bytes, cd_bytes.size(), 8);
        append_le(file_bytes, cd_offset, 8);

        append_le(file_bytes, 0x07064b50U, 4);
        append_le(file_bytes, 0, 4);
        append_le(file_bytes, z64_offset, 8);
        append_le(file_bytes, 1, 4);
    }

    append_le(file_bytes, 0x06054b50U, 4);
    append_le(file_bytes, 0, 2);
    append_le(file_bytes, 0, 2);
    append_le(file_bytes, zip64_eocd ? 0xffffU : members.size(), 2);
    append_le(file_bytes, zip64_eocd ? 0xffffU : members.size(), 2);
    append_le(file_bytes, zip64_eocd ? 0xffffffffULL : cd_bytes.size(), 4);
    append_le(file_bytes, zip64_eocd ? 0xffffffffULL : cd_offset, 4);
    append_le(file_bytes, 0, 2);

    std::ofstream out(path, std::ios::binary);
    assert(out);
    out.write(reinterpret_cast<const char*>(file_bytes.data()),
              static_cast<std::streamsize>(file_bytes.size()));
    assert(out.good());
}

}  // namespace

int main() {
    char tmp_tmpl[] = "/tmp/ksud-zipreader-test-XXXXXX";
    const char* raw_dir = mkdtemp(tmp_tmpl);
    assert(raw_dir != nullptr);
    const fs::path root(raw_dir);

    const std::string big_text = std::string(100000, 'Y') + "ukiSU-native-ZipReader!";
    const fs::path ok_zip = root / "all_methods.zip";
    write_zip(ok_zip,
              {
                  {"dir/", "", 0, 0, 3, 0040755},
                  {"dir/stored.txt", "hello store", 0, 0, 3, 0100644},
                  {"dir/deflated.txt", big_text, 8, 0x0008U, 3, 0100755},
                  {"dir/xz_entry.txt", big_text, 95, 0, 3, 0100600},
                  {"dir/lzma_entry.txt", big_text, 14, 0, 3, 0100644, true},
                  {"dir/link.txt", "stored.txt", 0, 0, 3, 0120777},
                  {"skip/ignored.txt", "excluded", 0, 0, 3, 0100644},
              },
              true);

    {
        ksud::ZipReader reader(ok_zip);
        assert(reader.valid());
        assert(reader.entry_count() == 7);
        assert(reader.read_text(1, 1024) == "hello store");
        assert(reader.read_text(2, 200000) == big_text);
        assert(reader.read_text(3, 200000) == big_text);
        assert(reader.read_text(4, 200000) == big_text);
        assert(!reader.read_text(2, 16).has_value());

        const fs::path out_dir = root / "extracted";
        fs::create_directories(out_dir);
        assert(reader.extract_to_directory(out_dir, "skip"));
        assert(!fs::exists(out_dir / "skip"));
        assert(fs::is_symlink(out_dir / "dir/link.txt"));
        assert(fs::read_symlink(out_dir / "dir/link.txt") == "stored.txt");

        struct stat st{};
        assert(lstat((out_dir / "dir/deflated.txt").c_str(), &st) == 0);
        assert((st.st_mode & 0777) == 0755);
    }

    // CRC corruption must be rejected
    const fs::path bad_crc_zip = root / "bad_crc.zip";
    write_zip(bad_crc_zip, {{"a.txt", "payload", 8, 0, 3, 0100644, false, true}});
    {
        ksud::ZipReader reader(bad_crc_zip);
        assert(reader.valid());
        assert(!reader.read_text(0, 1024).has_value());
    }

    // Encrypted entry must be flagged and rejected
    const fs::path enc_zip = root / "enc.zip";
    write_zip(enc_zip, {{"secret.txt", "payload", 8, 0x0001U}});
    {
        ksud::ZipReader reader(enc_zip);
        assert(reader.valid());
        ksud::ZipEntry entry{};
        assert(reader.entry(0, entry) && entry.encrypted && !entry.supported);
        assert(!reader.read_text(0, 1024).has_value());
    }

    // Path traversal must be rejected
    const fs::path trav_zip = root / "traversal.zip";
    write_zip(trav_zip, {{"../escape.txt", "bad", 0}});
    {
        ksud::ZipReader reader(trav_zip);
        assert(reader.valid());
        const fs::path out_dir = root / "trav_out";
        fs::create_directories(out_dir);
        assert(!reader.extract_to_directory(out_dir));
        assert(!fs::exists(root / "escape.txt"));
    }

    // Entry count limit enforcement
    {
        ksud::ZipLimits strict{};
        strict.entries = 2;
        ksud::ZipReader limited(ok_zip, strict);
        assert(!limited.valid());
    }

    // Method 14 with EOS marker, empty DEFLATE, and exact 64 KiB boundary payloads
    std::string exact_64k;
    exact_64k.resize(65536U);
    for (size_t i = 0; i < exact_64k.size(); ++i)
        exact_64k[i] = static_cast<char>('A' + (i % 26U));

    TestMember lzma_eos_member{"lzma_eos.txt", big_text, 14, 0x0002U, 3, 0100644};
    lzma_eos_member.lzma_eos = true;
    TestMember lzma_64k_eos{"exact64k_lzma_eos.bin", exact_64k, 14, 0x0002U, 3, 0100644};
    lzma_64k_eos.lzma_eos = true;
    const fs::path edge_zip = root / "edge_cases.zip";
    write_zip(edge_zip, {
                            lzma_eos_member,
                            {"empty_deflate.txt", "", 8, 0, 3, 0100644},
                            {"exact64k_deflate.bin", exact_64k, 8, 0, 3, 0100644},
                            {"exact64k_xz.bin", exact_64k, 95, 0, 3, 0100644},
                            {"exact64k_lzma.bin", exact_64k, 14, 0, 3, 0100644},
                            lzma_64k_eos,
                        });
    {
        ksud::ZipReader reader(edge_zip);
        assert(reader.valid());
        assert(reader.entry_count() == 6);
        assert(reader.read_text(0, 200000) == big_text);
        assert(reader.read_text(1, 1024) == "");
        assert(reader.read_text(2, 100000) == exact_64k);
        assert(reader.read_text(3, 100000) == exact_64k);
        assert(reader.read_text(4, 100000) == exact_64k);
        assert(reader.read_text(5, 100000) == exact_64k);
    }

    // Trailing garbage after valid DEFLATE or XZ streams must be rejected
    TestMember deflate_trail{"trail_deflate.txt", "clean payload", 8, 0, 3, 0100644};
    deflate_trail.trailing_garbage = true;
    TestMember xz_trail{"trail_xz.txt", "clean payload", 95, 0, 3, 0100644};
    xz_trail.trailing_garbage = true;
    const fs::path trail_zip = root / "trailing.zip";
    write_zip(trail_zip, {deflate_trail, xz_trail});
    {
        ksud::ZipReader reader(trail_zip);
        assert(reader.valid());
        assert(!reader.read_text(0, 1024).has_value());
        assert(!reader.read_text(1, 1024).has_value());
    }

    // Huge declared uncompressed size with tiny corrupt DEFLATE stream must fail cleanly
    TestMember inflated_header{"huge_declared.bin", "tiny", 8, 0, 3, 0100644};
    inflated_header.declared_uncomp_override = 64ULL * 1024ULL * 1024ULL;
    inflated_header.trailing_garbage = true;
    const fs::path huge_zip = root / "huge_declared.zip";
    write_zip(huge_zip, {inflated_header});
    {
        ksud::ZipReader reader(huge_zip);
        assert(reader.valid());
        assert(!reader.read_text(0, 128ULL * 1024ULL * 1024ULL).has_value());
    }

    fs::remove_all(root);
    return 0;
}
