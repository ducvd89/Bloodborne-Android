// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: bb-probe --scan-shaders, the game's shader programs found in its files before
// it runs. See shader_scan.h for the format; shader_rebuild_internal.h shares the parser.
#include "render/shader_scan.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>
#include <miniz.h>

#include "render/shader_psarc.h"
#include "render/shader_ttdat.h"

namespace BbShaderScan {

namespace fs = std::filesystem;

namespace {

std::string Lower(std::string text) {
    std::ranges::transform(text, text.begin(),
                           [](unsigned char c) { return char(std::tolower(c)); });
    return text;
}

/// A CSV field: game paths can hold commas or quotes.
std::string CsvField(const std::string& text) {
    if (text.find_first_of(",\"\r\n") == std::string::npos) {
        return text;
    }
    std::string quoted;
    quoted.reserve(text.size() + 2);
    quoted.push_back('"');
    for (char c : text) {
        if (c == '"') {
            quoted.push_back('"');
        }
        quoted.push_back(c);
    }
    quoted.push_back('"');
    return quoted;
}

std::vector<u8> ReadFile(const fs::path& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        return {};
    }
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0) {
        return {};
    }
    file.seekg(0, std::ios::beg);
    std::vector<u8> data;
    data.resize(static_cast<size_t>(size));
    if (!data.empty() && !file.read(reinterpret_cast<char*>(data.data()), size)) {
        return {};
    }
    return data;
}

/// One program of the scan and the first place it was seen.
struct Hit {
    Program program;
    std::string file;
    std::string container;
    u64 occurrences = 1;
};

/// What the workers share: the programs by hash, the counters and the lock around them.
class Scanner {
public:
    Scanner(ProgramVisitor visitor, void* context) : visitor_{visitor}, context_{context} {}

    void Add(const Program& program, std::span<const u8> code, const std::string& file,
             const char* container) {
        bool first = false;
        {
            std::lock_guard lock{mutex_};
            auto [it, inserted] =
                hits_.try_emplace(program.hash, Hit{program, file, container, 1});
            first = inserted;
            if (!inserted) {
                ++it->second.occurrences;
                // The same program in several files: report the lexicographically first place,
                // so the list does not depend on the workers' order.
                if (file < it->second.file ||
                    (file == it->second.file &&
                     program.header_offset < it->second.program.header_offset)) {
                    it->second.program = program;
                    it->second.file = file;
                    it->second.container = container;
                }
            }
            ++entries_;
        }
        if (first && visitor_ != nullptr && code.size() >= program.length) {
            visitor_(context_, program, code.first(program.length));
        }
    }

    void AddFile(u64 bytes) {
        files_.fetch_add(1, std::memory_order_relaxed);
        bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }

    void AddDcx(bool inflated) {
        (inflated ? dcx_inflated_ : dcx_failed_).fetch_add(1, std::memory_order_relaxed);
    }
    void AddPsarc() {
        psarc_.fetch_add(1, std::memory_order_relaxed);
    }
    void AddPsarcFile() {
        psarc_files_.fetch_add(1, std::memory_order_relaxed);
    }
    void AddTtDat() {
        tt_dat_.fetch_add(1, std::memory_order_relaxed);
    }
    void AddTtDflt(u64 ok, u64 failed) {
        tt_dflt_.fetch_add(ok + failed, std::memory_order_relaxed);
        tt_dflt_ok_.fetch_add(ok, std::memory_order_relaxed);
        tt_dflt_failed_.fetch_add(failed, std::memory_order_relaxed);
    }
    void AddTtOther(u64 count = 1) {
        tt_other_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddTtLz2k(u64 count) {
        tt_lz2k_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddTtOodle(u64 count) {
        tt_oodle_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddTtBytes(u64 bytes) {
        tt_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    void AddTtDamaged(u64 count) {
        tt_damaged_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddTtWindowed(u64 count) {
        tt_windowed_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddTtRaw(u64 count) {
        tt_raw_.fetch_add(count, std::memory_order_relaxed);
    }
    void AddUnreadable(u64 count = 1) {
        unreadable_.fetch_add(count, std::memory_order_relaxed);
    }

    [[nodiscard]] u64 Entries() const {
        return entries_;
    }
    [[nodiscard]] u64 Files() const {
        return files_;
    }
    [[nodiscard]] u64 Bytes() const {
        return bytes_;
    }
    [[nodiscard]] u64 DcxInflated() const {
        return dcx_inflated_;
    }
    [[nodiscard]] u64 DcxFailed() const {
        return dcx_failed_;
    }
    [[nodiscard]] u64 Psarc() const {
        return psarc_;
    }
    [[nodiscard]] u64 PsarcFiles() const {
        return psarc_files_;
    }
    [[nodiscard]] u64 TtDat() const {
        return tt_dat_;
    }
    [[nodiscard]] u64 TtDflt() const {
        return tt_dflt_;
    }
    [[nodiscard]] u64 TtDfltOk() const {
        return tt_dflt_ok_;
    }
    [[nodiscard]] u64 TtDfltFailed() const {
        return tt_dflt_failed_;
    }
    [[nodiscard]] u64 TtOther() const {
        return tt_other_;
    }
    [[nodiscard]] u64 TtLz2k() const {
        return tt_lz2k_;
    }
    [[nodiscard]] u64 TtOodle() const {
        return tt_oodle_;
    }
    [[nodiscard]] u64 TtBytes() const {
        return tt_bytes_;
    }
    [[nodiscard]] u64 TtDamaged() const {
        return tt_damaged_;
    }
    [[nodiscard]] u64 TtWindowed() const {
        return tt_windowed_;
    }
    [[nodiscard]] u64 TtRaw() const {
        return tt_raw_;
    }
    [[nodiscard]] u64 Unreadable() const {
        return unreadable_;
    }
    [[nodiscard]] const std::map<u64, Hit>& Hits() const {
        return hits_;
    }

private:
    ProgramVisitor visitor_ = nullptr;
    void* context_ = nullptr;
    std::mutex mutex_;
    std::map<u64, Hit> hits_;
    std::atomic<u64> entries_{0};
    std::atomic<u64> files_{0};
    std::atomic<u64> bytes_{0};
    std::atomic<u64> dcx_inflated_{0};
    std::atomic<u64> dcx_failed_{0};
    std::atomic<u64> psarc_{0};
    std::atomic<u64> psarc_files_{0};
    std::atomic<u64> tt_dat_{0};
    std::atomic<u64> tt_dflt_{0};
    std::atomic<u64> tt_dflt_ok_{0};
    std::atomic<u64> tt_dflt_failed_{0};
    std::atomic<u64> tt_other_{0};
    std::atomic<u64> tt_lz2k_{0};
    std::atomic<u64> tt_oodle_{0};
    std::atomic<u64> tt_bytes_{0};
    std::atomic<u64> tt_damaged_{0};
    std::atomic<u64> tt_windowed_{0};
    std::atomic<u64> tt_raw_{0};
    std::atomic<u64> unreadable_{0};
};

/// Reads one file in 64 MiB pieces with a 16 MiB + 1 KiB overlap: a program and its block fit in
/// one piece, and the overlap keeps a program whose code starts before the next piece's boundary.
void ScanRawFile(const fs::path& path, const std::string& name, Scanner& scanner) {
    // A block's 24-bit length can put the code start up to 16 MiB before it: the overlap must
    // cover that lookback, not just the next piece's boundary.
    constexpr u64 Piece = 64u << 20, Overlap = (16u << 20) + 1024;
    std::ifstream file{path, std::ios::binary};
    if (!file) {
        scanner.AddUnreadable();
        return;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (end < 0) {
        scanner.AddUnreadable();
        return;
    }
    const u64 size = u64(end);
    std::unordered_set<u64> headers;
    std::vector<Program> programs;
    std::vector<u8> data;
    for (u64 at = 0; at < size; at += Piece) {
        const u64 length = std::min(size - at, Piece + Overlap);
        data.resize(size_t(length));
        file.seekg(std::streamoff(at));
        if (!file.read(reinterpret_cast<char*>(data.data()), std::streamsize(length))) {
            scanner.AddUnreadable();
            return;
        }
        programs.clear();
        ScanBuffer(data, programs);
        for (const Program& program : programs) {
            const u64 header = at + program.header_offset;
            if (!headers.insert(header).second) {
                continue; // the same block in the previous piece's overlap
            }
            Program absolute = program;
            absolute.header_offset = header;
            absolute.code_offset = at + program.code_offset;
            scanner.Add(absolute, std::span<const u8>(data).subspan(
                                      program.code_offset, program.length),
                        name, "raw");
        }
    }
    scanner.AddFile(size);
}

void ScanDcxFile(const fs::path& path, const std::string& name, Scanner& scanner) {
    const std::vector<u8> dcx = ReadFile(path);
    std::vector<u8> inflated;
    if (InflateDcx(dcx, inflated)) {
        scanner.AddDcx(true);
        std::unordered_set<u64> headers;
        std::vector<Program> programs;
        ScanBuffer(inflated, programs);
        for (const Program& program : programs) {
            if (!headers.insert(program.header_offset).second) {
                continue;
            }
            scanner.Add(program, std::span<const u8>(inflated).subspan(
                                      program.code_offset, program.length),
                        name, "dcx");
        }
        scanner.AddFile(dcx.size());
        return;
    }
    scanner.AddDcx(false);
    // Some DCX variants may keep a program outside the stream, or not be zlib at all: scan the
    // bytes as they are rather than lose what is visible.
    ScanRawFile(path, name, scanner);
}

void ScanDecompressed(std::span<const u8> data, const std::string& name, const char* container,
                      u64 base, u64 ignore_before, Scanner& scanner) {
    std::vector<Program> programs;
    ScanBuffer(data, programs);
    for (Program& program : programs) {
        const u64 header = base + program.header_offset;
        if (header < ignore_before) {
            continue; // the overlap of the previous window was scanned already
        }
        const auto code = data.subspan(program.code_offset, program.length);
        program.header_offset = header;
        program.code_offset += base;
        scanner.Add(program, code, name, container);
    }
}

void ScanPsarcFile(const fs::path& path, const std::string& name, Scanner& scanner) {
    PsarcStats stats;
    std::string error;
    const auto callback = [&](std::string_view entry, std::span<const u8> data, u64 base,
                              u64 ignore_before) {
        ScanDecompressed(data, fmt::format("{}:{}", name, entry), "psarc", base, ignore_before,
                         scanner);
        scanner.AddPsarcFile();
    };
    if (ScanPsarc(path, callback, stats, &error)) {
        scanner.AddPsarc();
        if (stats.bad_blocks != 0 || stats.skipped_files != 0) {
            std::fprintf(stderr, "scan-shaders: %s: %llu bad PSARC blocks, %llu skipped files\n",
                         name.c_str(), (unsigned long long)stats.bad_blocks,
                         (unsigned long long)stats.skipped_files);
        }
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        if (!ec) {
            scanner.AddFile(u64(size));
        }
        return;
    }
    // The header is not a PSARC we know (or its TOC is damaged): scan the bytes as they are.
    std::fprintf(stderr, "scan-shaders: %s: %s (scanning raw)\n", name.c_str(), error.c_str());
    ScanRawFile(path, name, scanner);
}

void ScanTtFile(const fs::path& hdr_path, const fs::path& dat_path, const std::string& name,
                Scanner& scanner) {
    TtStats stats;
    std::string error;
    const auto callback = [&](std::string_view entry, std::span<const u8> data, u64 base,
                              u64 ignore_before) {
        ScanDecompressed(data, std::string(entry), "ttdat", base, ignore_before, scanner);
    };
    if (ScanTtArchive(hdr_path, dat_path, name, callback, stats, &error)) {
        scanner.AddTtDat();
        scanner.AddTtDflt(stats.dflt_ok, stats.dflt_failed);
        scanner.AddTtOther(stats.other_chunks);
        scanner.AddTtLz2k(stats.lz2k_chunks);
        scanner.AddTtOodle(stats.oodle_chunks);
        scanner.AddTtBytes(stats.bytes_out);
        scanner.AddTtDamaged(stats.damaged);
        scanner.AddTtWindowed(stats.windowed_entries);
        scanner.AddTtRaw(stats.raw_skipped);
        scanner.AddFile(stats.bytes_in);
        return;
    }
    std::fprintf(stderr, "scan-shaders: %s: %s (the DAT is read by the raw scan)\n",
                 name.c_str(), error.c_str());
}

struct ScanContext {
    const fs::path& root;
    Scanner& scanner;
    /// Basenames that occur exactly once in the tree; ambiguous names are not paired globally.
    const std::unordered_map<std::string, fs::path>& dat_unique;
    /// Same-directory pairs, keyed by lowercase "parent/filename".
    const std::unordered_map<std::string, fs::path>& dat_by_dir;
};

void ScanFile(const fs::path& path, const ScanContext& context) {
    std::error_code ec;
    const fs::path relative = fs::relative(path, context.root, ec);
    const std::string name = ec ? path.string() : relative.generic_string();
    const std::string extension = Lower(path.extension().string());
    if (extension == ".dcx") {
        ScanDcxFile(path, name, context.scanner);
        return;
    }
    if (extension == ".psarc") {
        ScanPsarcFile(path, name, context.scanner);
        return;
    }
    if (extension == ".hdr") {
        // The pair is handled once, from the HDR: the DAT may sit in another chunk folder
        // (STREAM0.HDR in chunk1, STREAM0.DAT in chunk2).  A same-directory sibling wins;
        // a global basename is used only when it is unambiguous.
        fs::path dat;
        const std::string dir_key = Lower(path.parent_path().string()) + "/" +
                                    Lower(path.stem().string()) + ".dat";
        const auto sibling = context.dat_by_dir.find(dir_key);
        if (sibling != context.dat_by_dir.end()) {
            dat = sibling->second;
        } else {
            const auto unique = context.dat_unique.find(Lower(path.stem().string()) + ".dat");
            if (unique != context.dat_unique.end()) {
                dat = unique->second;
            }
        }
        if (!dat.empty()) {
            ScanTtFile(path, dat, name, context.scanner);
            return;
        }
        ScanRawFile(path, name, context.scanner);
        return;
    }
    // Raw DATs are scanned even when an HDR exists: a TT payload can be uncompressed (the
    // header table's raw entries), and the previous scanner read those bytes too.  The HDR
    // reader only adds the compressed streams.
    ScanRawFile(path, name, context.scanner);
}

} // namespace

const char* StageName(u32 type) {
    switch (type) {
    case 0:
        return "ps";
    case 1:
        return "vs";
    case 2:
        return "es";
    case 3:
        return "ls";
    case 4:
        return "cs";
    case 5:
        return "gs";
    case 7:
        return "hs";
    case 8:
        return "ds";
    default:
        return "unknown";
    }
}

std::optional<Program> ParseProgram(std::span<const u8> data, size_t at) {
    if (at > data.size() || data.size() - at < BlockSize ||
        std::memcmp(data.data() + at, Signature, 7) != 0) {
        return std::nullopt;
    }
    u32 bits;
    std::memcpy(&bits, data.data() + at + 8, sizeof(bits));
    const u32 length = bits >> 8;
    if (length < 8 || length % 4 != 0 || length > at) {
        return std::nullopt;
    }
    // The first instruction (s_mov_b32 vcc_hi, literal) says where the code starts: literal + 1
    // 64-bit words before the block, as Gcn::FindBinaryInfo reads it. Padding can follow the code.
    const size_t last = std::min<size_t>(at, size_t{length} + 1024);
    for (size_t offset = length; offset <= last; offset += 4) {
        u32 words[2];
        std::memcpy(words, data.data() + at - offset, sizeof(words));
        if (words[0] == MovVccHi && (u64(words[1]) + 1) * 8 == offset) {
            Program program;
            std::memcpy(&program.hash, data.data() + at + 16, sizeof(program.hash));
            program.type = (bits >> 2) & 0xF;
            program.length = length;
            program.header_offset = at;
            program.code_offset = at - offset;
            return program;
        }
    }
    return std::nullopt;
}

void ScanBuffer(std::span<const u8> data, std::vector<Program>& out) {
    size_t at = 0;
    while (at + sizeof(Signature) - 1 <= data.size()) {
        const void* found =
            std::memchr(data.data() + at, Signature[0], data.size() - at - (sizeof(Signature) - 2));
        if (found == nullptr) {
            break;
        }
        const size_t position = size_t(static_cast<const u8*>(found) - data.data());
        if (data.size() - position >= sizeof(Signature) - 1 &&
            std::memcmp(data.data() + position, Signature, sizeof(Signature) - 1) == 0) {
            if (auto program = ParseProgram(data, position)) {
                out.push_back(*program);
            }
        }
        at = position + 1;
    }
}

bool InflateDcx(std::span<const u8> dcx, std::vector<u8>& out, size_t max_size) {
    out.clear();
    const auto find = [&](const char* tag) -> size_t {
        const size_t limit = std::min<size_t>(dcx.size(), 0x100);
        for (size_t i = 0; i + 4 <= limit; ++i) {
            if (std::memcmp(dcx.data() + i, tag, 4) == 0) {
                return i;
            }
        }
        return dcx.size();
    };
    const size_t dcs = find("DCS"), dca = find("DCA");
    if (dcx.size() < 0x4c || std::memcmp(dcx.data(), "DCX", 4) != 0 || dcs + 8 > dcx.size() ||
        dca + 8 > dcx.size()) {
        return false;
    }
    const u32 size = u32(dcx[dcs + 4]) << 24 | u32(dcx[dcs + 5]) << 16 |
                     u32(dcx[dcs + 6]) << 8 | u32(dcx[dcs + 7]);
    if (size == 0 || (max_size != 0 && size > max_size)) {
        return false;
    }
    out.resize(size);
    mz_ulong out_size = size;
    if (mz_uncompress(out.data(), &out_size, dcx.data() + dca + 8, dcx.size() - dca - 8) !=
        MZ_OK) {
        out.clear();
        return false;
    }
    out.resize(out_size);
    return true;
}

int ScanGame(const char* game_dir, const char* out_csv, ProgramVisitor visitor,
             void* visitor_context) {
    const auto start = std::chrono::steady_clock::now();
    const fs::path root{game_dir};
    std::error_code ec;
    if (!fs::is_directory(root, ec)) {
        std::fprintf(stderr, "scan-shaders: %s is not a directory\n", game_dir);
        return 1;
    }
    std::vector<fs::path> files;
    std::error_code walk_error;
    u64 stat_errors = 0;
    for (auto it = fs::recursive_directory_iterator{root, fs::directory_options::skip_permission_denied, ec};
         it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        if (ec) {
            walk_error = ec;
            break;
        }
        ec.clear();
        if (it->is_regular_file(ec)) {
            files.push_back(it->path());
        } else if (ec) {
            ++stat_errors;
        }
    }
    if (!walk_error && ec) {
        walk_error = ec;
    }
    if (walk_error) {
        if (files.empty()) {
            std::fprintf(stderr, "scan-shaders: walking %s: %s\n", game_dir,
                         walk_error.message().c_str());
            return 1;
        }
        // Scan the files collected so far: a game file's I/O error must not hide the rest.
        std::fprintf(stderr, "scan-shaders: walking %s: %s (continuing with %zu files)\n", game_dir,
                     walk_error.message().c_str(), files.size());
    }
    std::ranges::sort(files);
    Scanner scanner{visitor, visitor_context};
    scanner.AddUnreadable(stat_errors);
    std::unordered_map<std::string, std::vector<fs::path>> dat_lists;
    std::unordered_map<std::string, fs::path> dat_by_dir;
    for (const fs::path& path : files) {
        if (Lower(path.extension().string()) == ".dat") {
            const std::string filename = Lower(path.filename().string());
            dat_lists[filename].push_back(path);
            dat_by_dir.emplace(Lower(path.parent_path().string()) + "/" + filename, path);
        }
    }
    std::unordered_map<std::string, fs::path> dat_unique;
    for (const auto& [filename, list] : dat_lists) {
        if (list.size() == 1) {
            dat_unique.emplace(filename, list.front());
        }
    }
    const ScanContext context{root, scanner, dat_unique, dat_by_dir};
    const unsigned workers =
        std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (unsigned i = 0; i < workers; ++i) {
        threads.emplace_back([&] {
            while (true) {
                const size_t index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= files.size()) {
                    return;
                }
                ScanFile(files[index], context);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    const auto& hits = scanner.Hits();
    std::map<u32, u64> stages;
    for (const auto& [hash, hit] : hits) {
        ++stages[hit.program.type];
    }
    const double seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("Shader scan: %zu programs, %llu blocks in %llu files (%.1f GiB read, %.1f s)\n",
                hits.size(), (unsigned long long)scanner.Entries(),
                (unsigned long long)scanner.Files(),
                double(scanner.Bytes()) / double(1ull << 30), seconds);
    std::printf("  stages:");
    for (const auto& [type, count] : stages) {
        std::printf(" %s(%u) %llu,", StageName(type), type, (unsigned long long)count);
    }
    std::printf("\n  dcx: %llu inflated, %llu not zlib; psarc: %llu archives, %llu entries; "
                "TT: %llu archives, %llu DFLT chunks (%llu ok, %llu failed), %llu other "
                "chunks (LZ2K %llu, Oodle %llu), %llu damaged, %llu window flushes, "
                "%llu raw entries, %.1f MiB out; unreadable files: %llu\n",
                (unsigned long long)scanner.DcxInflated(),
                (unsigned long long)scanner.DcxFailed(), (unsigned long long)scanner.Psarc(),
                (unsigned long long)scanner.PsarcFiles(), (unsigned long long)scanner.TtDat(),
                (unsigned long long)scanner.TtDflt(), (unsigned long long)scanner.TtDfltOk(),
                (unsigned long long)scanner.TtDfltFailed(), (unsigned long long)scanner.TtOther(),
                (unsigned long long)scanner.TtLz2k(), (unsigned long long)scanner.TtOodle(),
                (unsigned long long)scanner.TtDamaged(),
                (unsigned long long)scanner.TtWindowed(),
                (unsigned long long)scanner.TtRaw(),
                double(scanner.TtBytes()) / double(1ull << 20),
                (unsigned long long)scanner.Unreadable());
    if (out_csv != nullptr) {
        std::ofstream out{out_csv, std::ios::binary};
        if (!out) {
            std::fprintf(stderr, "scan-shaders: cannot write %s\n", out_csv);
            return 1;
        }
        out << "hash,stage,type,code_bytes,occurrences,container,file,header_offset,code_offset\n";
        for (const auto& [hash, hit] : hits) {
            out << fmt::format("0x{:016x},{},{},{},{},{},{},{:#x},{:#x}\n", hash,
                               StageName(hit.program.type), hit.program.type, hit.program.length,
                               hit.occurrences, CsvField(hit.container), CsvField(hit.file),
                               hit.program.header_offset, hit.program.code_offset);
        }
        out.flush();
        if (!out) {
            std::fprintf(stderr, "scan-shaders: writing %s failed\n", out_csv);
            return 1;
        }
        std::printf("  programs -> %s\n", out_csv);
    }
    return 0;
}

} // namespace BbShaderScan

extern "C" int bbgpu_scan_shaders(const char* game_dir, const char* out_csv) {
    return BbShaderScan::ScanGame(game_dir, out_csv);
}
