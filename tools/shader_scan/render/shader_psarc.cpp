// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: PSARC reader; see shader_psarc.h for the layout.
#include "render/shader_psarc.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <miniz.h>

namespace BbShaderScan {

namespace {

u32 Be32(const u8* p) {
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3]);
}

u64 Be40(const u8* p) {
    return u64(p[0]) << 32 | u64(p[1]) << 24 | u64(p[2]) << 16 | u64(p[3]) << 8 | u64(p[4]);
}

struct PsarcEntry {
    u32 first_block = 0;
    u64 size = 0;
    u64 offset = 0;
};

using ReadAt = std::function<bool(u64 offset, std::span<u8> data)>;

bool ParsePsarc(u64 archive_size, const ReadAt& read_at, const ArchiveFileCallback& on_file,
                PsarcStats& stats, std::string* error, size_t max_file_size) {
    const auto fail = [&](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    std::array<u8, 0x20> header{};
    if (!read_at(0, header)) {
        return fail("short PSARC header");
    }
    if (std::memcmp(header.data(), "PSAR", 4) != 0) {
        return fail("not a PSARC");
    }
    if (std::memcmp(header.data() + 8, "zlib", 4) != 0) {
        return fail("PSARC compression is not zlib");
    }
    const u32 toc_length = Be32(header.data() + 0x0c);
    const u32 entry_size = Be32(header.data() + 0x10);
    const u32 entry_count = Be32(header.data() + 0x14);
    const u32 block_size = Be32(header.data() + 0x18);
    if (toc_length < 0x20 || toc_length > archive_size || toc_length > (64u << 20)) {
        return fail("bad PSARC TOC length");
    }
    if (entry_size < 0x1e || entry_size > 0x1000 || entry_count > 1'000'000) {
        return fail("bad PSARC TOC entry size/count");
    }
    if (block_size < 0x400 || block_size > 0x10000) {
        return fail("bad PSARC block size");
    }
    const u64 entries_bytes = u64(entry_count) * entry_size;
    if (entries_bytes > toc_length - 0x20) {
        return fail("PSARC TOC entries exceed the TOC");
    }
    const u64 block_table_offset = 0x20 + entries_bytes;
    const u64 block_table_bytes = toc_length - block_table_offset;
    const size_t block_count = size_t(block_table_bytes / 2);
    std::vector<u8> toc(size_t(toc_length - 0x20));
    if (!toc.empty() && !read_at(0x20, toc)) {
        return fail("cannot read the PSARC TOC");
    }
    std::vector<PsarcEntry> entries;
    entries.reserve(entry_count);
    for (u32 i = 0; i < entry_count; ++i) {
        const u8* at = toc.data() + size_t(i) * entry_size;
        PsarcEntry entry;
        entry.first_block = Be32(at + 16);
        entry.size = Be40(at + 20);
        entry.offset = Be40(at + 25);
        if (entry.first_block > block_count) {
            return fail(fmt::format("PSARC entry {} starts past the block table", i));
        }
        entries.push_back(entry);
    }
    std::vector<u16> block_table(block_count);
    for (size_t i = 0; i < block_count; ++i) {
        const u8* at = toc.data() + size_t(block_table_offset - 0x20) + i * 2;
        block_table[i] = u16(u16(at[0]) << 8 | at[1]);
    }

    const auto read_entry = [&](const PsarcEntry& entry, std::vector<u8>& data) -> bool {
        data.clear();
        if (entry.size == 0) {
            return true;
        }
        if (entry.size > max_file_size) {
            ++stats.skipped_files;
            return false;
        }
        const u64 blocks = (entry.size + block_size - 1) / block_size;
        if (blocks > block_count || entry.first_block > block_count - blocks) {
            ++stats.bad_blocks;
            return false;
        }
        data.resize(size_t(entry.size));
        u64 offset = entry.offset;
        size_t done = 0;
        std::vector<u8> packed;
        for (u64 block = 0; block < blocks; ++block) {
            const u64 expected = std::min<u64>(block_size, entry.size - block * block_size);
            u32 stored = block_table[size_t(entry.first_block + block)];
            if (stored == 0) {
                stored = block_size;
            }
            const u64 advance = (stored == block_size && expected < block_size) ? expected : stored;
            if (stored == 0 || offset > archive_size || advance > archive_size - offset) {
                ++stats.bad_blocks;
                return false;
            }
            if (stored == expected || stored == block_size) {
                if (!read_at(offset, std::span<u8>(data).subspan(done, size_t(expected)))) {
                    ++stats.bad_blocks;
                    return false;
                }
                ++stats.raw_blocks;
            } else if (stored < expected) {
                packed.resize(stored);
                if (!read_at(offset, packed)) {
                    ++stats.bad_blocks;
                    return false;
                }
                mz_ulong out_size = mz_ulong(expected);
                if (mz_uncompress(data.data() + done, &out_size, packed.data(), stored) != MZ_OK ||
                    out_size != expected) {
                    ++stats.bad_blocks;
                    return false;
                }
                ++stats.zlib_blocks;
            } else {
                ++stats.bad_blocks;
                return false;
            }
            offset += advance;
            done += size_t(expected);
        }
        ++stats.files;
        stats.bytes_out += entry.size;
        return true;
    };

    // Entry 0 is the manifest: newline-separated names for entries 1..n.
    std::vector<u8> manifest;
    std::vector<std::string> names;
    const size_t max_names = entry_count > 0 ? size_t(entry_count - 1) : 0;
    if (entry_count > 1 && entries[0].size <= (64u << 20) && read_entry(entries[0], manifest)) {
        names.reserve(std::min<size_t>(max_names, 4096));
        std::string current;
        for (const u8 byte : manifest) {
            if (byte == '\n') {
                if (names.size() < max_names) {
                    names.push_back(current);
                }
                current.clear();
                if (names.size() == max_names) {
                    break;
                }
            } else if (byte != '\r' && current.size() < 4096) {
                current.push_back(char(byte));
            }
        }
        if (names.size() < max_names && !current.empty()) {
            names.push_back(current);
        }
        for (std::string& name : names) {
            if (!name.empty() && name.front() == '/') {
                name.erase(name.begin());
            }
        }
    }
    std::vector<u8> data;
    for (u32 i = 1; i < entry_count; ++i) {
        if (!read_entry(entries[i], data)) {
            continue;
        }
        const std::string name =
            size_t(i - 1) < names.size() && !names[i - 1].empty()
                ? names[i - 1]
                : fmt::format("#{}", static_cast<unsigned>(i));
        if (on_file && !data.empty()) {
            on_file(name, data, 0, 0);
        }
    }
    return true;
}

} // namespace

bool ReadPsarc(std::span<const u8> archive, const ArchiveFileCallback& on_file, PsarcStats& stats,
               std::string* error, size_t max_file_size) {
    const ReadAt read_at = [&](u64 offset, std::span<u8> out) {
        if (offset > archive.size() || out.size() > archive.size() - offset) {
            return false;
        }
        if (!out.empty()) {
            std::memcpy(out.data(), archive.data() + offset, out.size());
        }
        return true;
    };
    return ParsePsarc(archive.size(), read_at, on_file, stats, error, max_file_size);
}

bool ScanPsarc(const std::filesystem::path& path, const ArchiveFileCallback& on_file,
               PsarcStats& stats, std::string* error, size_t max_file_size) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        if (error != nullptr) {
            *error = "cannot open " + path.string();
        }
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (end < 0) {
        if (error != nullptr) {
            *error = "cannot size " + path.string();
        }
        return false;
    }
    const u64 size = u64(end);
    const ReadAt read_at = [&](u64 offset, std::span<u8> out) {
        if (offset > size || out.size() > size - offset) {
            return false;
        }
        file.seekg(std::streamoff(offset));
        return out.empty() || bool(file.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size())));
    };
    return ParsePsarc(size, read_at, on_file, stats, error, max_file_size);
}

} // namespace BbShaderScan
