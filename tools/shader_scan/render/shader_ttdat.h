// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: TT Games .HDR/.DAT archives (LEGO Dimensions), read for --scan-shaders.
//
// The pair is a container: the .HDR holds a table of (offset, compressed size, size) entries
// into the .DAT.  Payloads whose first four bytes are "DFLT" are a chunk stream of TT's
// nu2api deflate variant: the block-type field has a non-standard encoding (0 dynamic,
// 1 fixed, 2 stored), so an off-the-shelf zlib decoder rejects the dynamic blocks.  The
// header layouts here are the two public TT layouts: the old little-endian table and the
// ".CC4"/"0TAD" big-endian layout.  Only the table is needed to find data; names are not.
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace BbShaderScan {

/// One payload of a TT archive: where it is in the .DAT and how large it is.
struct TtEntry {
    u64 offset = 0;
    u32 compressed_size = 0; ///< bytes of the chunk stream in the .DAT
    u32 size = 0;            ///< uncompressed bytes
    u32 packed = 0;          ///< 2/3 when the payload is a chunk stream
};

struct TtStats {
    u64 archives = 0;
    u64 entries = 0;
    u64 compressed_entries = 0;
    u64 dflt_chunks = 0;
    u64 dflt_ok = 0;
    u64 dflt_failed = 0;
    u64 other_chunks = 0; ///< LZ2K/ZLIB/LZMA/ZIPX/OODL, not decoded here
    u64 lz2k_chunks = 0;
    u64 oodle_chunks = 0;
    u64 raw_skipped = 0;  ///< raw payloads; the raw file scan already read them
    u64 bytes_in = 0;     ///< HDR plus the compressed chunk bytes actually read
    u64 bytes_out = 0;
    u64 windowed_entries = 0; ///< entries larger than the 64 MiB scan window
    u64 damaged = 0;          ///< entries with a truncated/implausible chunk stream
};

using ArchiveFileCallback =
    std::function<void(std::string_view name, std::span<const u8> data, u64 base_offset,
                       u64 ignore_before)>;

/// Parses an .HDR (either TT layout). False when it is neither layout or the table is truncated.
[[nodiscard]] bool ParseTtHeader(std::span<const u8> hdr, std::vector<TtEntry>& entries,
                                 bool& new_format, std::string* error = nullptr);

/// TT's nu2api "DFLT" deflate. `out` must be the exact decompressed size; false on a damaged
/// stream or a size mismatch. The block type encoding is 0 dynamic, 1 fixed, 2 stored.
[[nodiscard]] bool InflateDflt(std::span<const u8> in, std::span<u8> out,
                               size_t* written = nullptr);

/// Reads one .HDR/.DAT pair, decompresses its DFLT chunk streams and calls `on_file` for every
/// payload (base_offset is the payload offset in that file). Raw payloads are counted, not read.
[[nodiscard]] bool ScanTtArchive(const std::filesystem::path& hdr_path,
                                 const std::filesystem::path& dat_path,
                                 std::string_view display_name, const ArchiveFileCallback& on_file,
                                 TtStats& stats, std::string* error = nullptr);

} // namespace BbShaderScan
