// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: PlayStation archive (PSARC) reader for --scan-shaders.
//
// Header: "PSAR", version, compression name ("zlib"), TOC length, 30-byte TOC entries,
// 64 KiB blocks.  Entry 0 is the manifest (newline-separated paths); every later entry has
// a first block index, an uncompressed size and a data offset.  A block is raw when its
// stored size equals the block's uncompressed size and zlib otherwise.
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace BbShaderScan {

struct PsarcStats {
    u64 files = 0;
    u64 bytes_out = 0;
    u64 zlib_blocks = 0;
    u64 raw_blocks = 0;
    u64 bad_blocks = 0;
    u64 skipped_files = 0; ///< larger than the reader's per-file cap
};

using ArchiveFileCallback =
    std::function<void(std::string_view name, std::span<const u8> data, u64 base_offset,
                       u64 ignore_before)>;

/// Reads a PSARC from disk, inflates its entries and calls `on_file` for each.  Names come from
/// the manifest; a missing/short manifest falls back to "#<entry>".  False when the header is
/// not a supported PSARC (the caller can then scan the bytes as they are).
[[nodiscard]] bool ScanPsarc(const std::filesystem::path& path, const ArchiveFileCallback& on_file,
                             PsarcStats& stats, std::string* error = nullptr,
                             size_t max_file_size = 256u << 20);

/// The same reader over an archive already in memory (unit tests).
[[nodiscard]] bool ReadPsarc(std::span<const u8> archive, const ArchiveFileCallback& on_file,
                             PsarcStats& stats, std::string* error = nullptr,
                             size_t max_file_size = 256u << 20);

} // namespace BbShaderScan
