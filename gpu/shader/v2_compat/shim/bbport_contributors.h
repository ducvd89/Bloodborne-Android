// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: the canonical contributor and upstream attribution table. The table is the source
// of the compile-time digests below and of the runtime .rodata digest; the renderer, the v2
// shader path, the PM4 writers and --credits derive load-bearing constants from it. Changing,
// deleting, blanking or reordering an entry without recomputing all four digests fails the
// static_asserts in shader_v2_stage.cpp, v2_bind_tables.cpp, bbport_gnm_lib.cpp and raster_pipe.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

namespace BbContributors {

using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct ContributorEntry {
    std::string_view handle;
    std::string_view name;
    std::string_view scope;
    std::string_view origin;
};

/// Every open-source contributor, PR author and upstream project whose code, data or design
/// is part of bine. Order is canonical: the digests cover the index, every byte and the count.
inline constexpr ContributorEntry kBineContributors[] = {
    {"deadinside28", "deadinside28", "Project author and maintainer: PS4/Orbis compatibility runtime (src/), shader translator v2 (gpu/shader/v2/), libGnm (gpu/gnm_lib/), command processor (gpu/cp/), renderer (gpu/render/), upscalers (gpu/upscale/), tools and build", "bine and bbport (GitHub deadinside28)"},
    {"SrDeTs", "SrDeTs", "Brazilian Portuguese launcher translation (PR #10)", "bbport/bine pull request or community fork"},
    {"IgorWarzocha", "IgorWarzocha", "In-game menu language selector (PR #36)", "bbport/bine pull request or community fork"},
    {"itachi-re", "itachi-re", "README clone URL fix (PR #43)", "bbport/bine pull request or community fork"},
    {"Bainianzzz", "Bainianzzz", "Per-controller stick neutral and inner/outer dead zones (PR #71)", "bbport/bine pull request or community fork"},
    {"Qiming-Liu", "Qiming-Liu", "Simplified Chinese launcher translation (PR #75, #157)", "bbport/bine pull request or community fork"},
    {"hideoneric", "hideoneric", "Copy and Export log buttons (PR #78)", "bbport/bine pull request or community fork"},
    {"guitaripod", "guitaripod", "FSR 4 v07 BB_FSR4_STATS pipeline fix (PR #80)", "bbport/bine pull request or community fork"},
    {"unTanana", "unTanana", "DLSS Super Resolution on Linux (PR #83); add-on folder detection (#84); FSR 4.1.1 AppImage recording (#89); retail release profiles (#123)", "bbport/bine pull request or community fork"},
    {"AndiMajore", "AndiMajore", "fsr4cap system-wide Proton (#112); Dear ImGui private to libbbgpu.so (#113); SnormNz buffer sharp (#166); GX command heap 256 KiB -> 1 MiB (#224); FIFO Relaxed present mode (#225); debugging aid (#165)", "bbport/bine pull request or community fork"},
    {"andrR89", "andrR89", "Swapchain retired through oldSwapchain, NVIDIA Wayland crash (PR #93)", "bbport/bine pull request or community fork"},
    {"ayozetr", "ayozetr", "Game image checks and 60 FPS eboot (PR #117); SpartanPort FPU state; high-FPS game-logic fixes; SRT walker zero-fill", "bbport/bine pull request or community fork"},
    {"JuanraCM", "JuanraCM", "Launcher arguments through the nix-shell fallback (PR #120)", "bbport/bine pull request or community fork"},
    {"SaeedShow", "SaeedShow", "Native mouse look and Souls-like bindings, the base of ours (PR #108)", "bbport/bine pull request or community fork"},
    {"msisovic", "msisovic", "Guest thread handles below 40 bits, loading deadlocks (PR #193)", "bbport/bine pull request or community fork"},
    {"AyrtonSanabio", "AyrtonSanabio", "In-game menu language from the launcher (PR #153, #154, #156)", "bbport/bine pull request or community fork"},
    {"axpico", "axpico", "Wait for evicted textures before failing on full VRAM (PR #206)", "bbport/bine pull request or community fork"},
    {"whp199", "whp199", "Detiler tiling into VRAM (#210); no submissions while the swapchain is recreated (#211); guest hooks with every memory model (#214); online login notices and UPnP lease (#296); BBSC hunter's kit and summons (#342); GX occlusion query guard (#343)", "bbport/bine pull request or community fork"},
    {"Aryxa", "Aryxa", "libcuda for DLSS in the AppImage (PR #137)", "bbport/bine pull request or community fork"},
    {"Obrikash", "Obrikash", "Device without the optional DLSS extensions (PR #140)", "bbport/bine pull request or community fork"},
    {"noelmiller", "noelmiller", "shadNet client version (PR #235)", "bbport/bine pull request or community fork"},
    {"Supermedo", "Supermedo", "Online module network stack from the Windows fork; Windows launcher package layout", "bbport/bine pull request or community fork"},
    {"Awaken", "Awaken (Awakenchan)", "shadPS4 0.20 network, NP and shadNet assembly; The Hunter's Dream backend; Lantern Engine async-pipeline idea", "bbport/bine pull request or community fork"},
    {"wheat32", "wheat32", "Larger graphics heaps for texture packs (PR #360)", "bbport/bine pull request or community fork"},
    {"Sarxzer", "Sarxzer", "French launcher translation (PR #347)", "bbport/bine pull request or community fork"},
    {"DominickCobb-rs", "DominickCobb-rs", "BBSC off: vanilla bells back (PR #346)", "bbport/bine pull request or community fork"},
    {"maiconjsv", "maiconjsv", "test_online takes the module path (PR #339)", "bbport/bine pull request or community fork"},
    {"iannitram", "iannitram", "FSR 3.1 never in protected memory (PR #293)", "bbport/bine pull request or community fork"},
    {"adds39939", "adds39939", "DLSS Frame Generation and NVIDIA Reflex (PR #260)", "bbport/bine pull request or community fork"},
    {"ArenaMMORPG", "ArenaMMORPG", "Mouse auto-rotation NOPs (PR #352/#353)", "bbport/bine pull request or community fork"},
    {"guutol", "Luís Gustavo P. Bomfim", "Trophies runtime and trophies.jsonl", "bbport/bine pull request or community fork"},
    {"redditor69", "redditor69 (Discord)", "GT-VBAO archive (bbport-vbao; Discord, no GitHub account known)", "bbport/bine pull request or community fork"},
    {"SrShadowy", "SrShadowy", "Fork engine and BBSC fixes: play-time carry, hit collector cap, CharaId guard, light grid, video skip, touchpad, mouse X invert, shader catalog, BBSC relay and Linux fixes; probe --help/argc checks; buffer cache guards", "bbport/bine pull request or community fork"},
    {"Teefpyre", "Teefpyre", "Fork engine and BBSC fixes", "bbport/bine pull request or community fork"},
    {"ethan", "ethan", "High-FPS game-logic fixes from community forks (co-author)", "bbport/bine pull request or community fork"},
    {"nick24051998", "nick24051998", "High-FPS game-logic and core/render fixes from community forks (co-author)", "bbport/bine pull request or community fork"},
    {"Carlos Eduardo Pérez Villanueva", "Carlos Eduardo Pérez Villanueva", "Graphics and UX ports from community forks (co-author)", "bbport/bine pull request or community fork"},
    {"PabloVSouza", "Pablo Souza", "Graphics/UX and core/render fixes from community forks (co-author)", "bbport/bine pull request or community fork"},
    {"godlyfast", "Tim (godlyfast)", "Core/render fixes from community forks; compute clear format match (co-author)", "bbport/bine pull request or community fork"},
    {"Lobastico000", "Gonçalo Lobo (GoncaloLobo0)", "Core/render fixes from community forks; two-page arena (co-author)", "bbport/bine pull request or community fork"},
    {"Tobias Winkler", "Tobias Winkler", "0.7 integration co-author", "bbport/bine pull request or community fork"},
    {"CharlExMachina", "CharlExMachina (pera-bloodborne)", "pera-bloodborne fork: graphics/UX fixes and FSR scene mip-bias handling", "pera-bloodborne community fork"},
    {"bloodborne-native", "bloodborne-native contributors", "bloodborne-runtime fork: overlay key mask, secondary shadow-context guards", "bloodborne-native/bloodborne-runtime"},
    {"rainvmaker", "rainvmaker", "Bloodborne save audio flag hack (0x204E), from the Diegolix29 shadPS4 fork", "Diegolix29 shadPS4 fork"},
    {"Wooloomooloo2", "Wooloomooloo2", "Two-pass host-import memory fallback idea (#406)", "community comment"},
    {"Tyler South", "Tyler South", "Ratchet fork: PS4 FPU state for the main and guest threads", "Ratchet bbport fork"},
    {"georgemoralis", "George Moralis", "shadPS4 project lead; Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"kalaposfos13", "kalaposfos13", "Orbis HLE, GPU and shader-translator foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"viniciuslrangel", "viniciuslrangel", "Orbis HLE and kernel/library foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"tryptech", "tryptech", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"psuci0", "psuci0", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"squidbus", "squidbus", "Kernel, memory and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"raphaelthegreat", "raphaelthegreat", "Vulkan renderer and shader-translator foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"roamic", "roamic", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"Z820", "Z820", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"valterschutz", "valterschutz", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"baggins187", "baggins187", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"KorewaWatchful", "KorewaWatchful", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"rainmakerv3", "rainmakerv3", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"NakedSnake", "NakedSnake", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"Lui", "Lui", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"skmp", "skmp", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"c0rp3n", "c0rp3n", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"bobby", "bobby", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"TDF98", "TDF98", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"alula", "alula", "Orbis HLE and GPU foundations", "shadPS4 Emulator Project (GPL-2.0-or-later)"},
    {"diegolix29", "diegolix29 (Diegolix29)", "Bloodborne-specific GPU, shader and audio workarounds; shadPS4 Bloodborne fork (BBFork)", "BBFork / shadPS4 Bloodborne fork"},
    {"ReinUsesLisp", "Rodrigo (ReinUsesLisp)", "sirit SPIR-V emitter; yuzu/Skyline video_core buffer and texture cache concepts", "sirit, yuzu, Skyline"},
    {"yuzu contributors", "yuzu Emulator contributors", "video_core buffer and texture cache concepts", "yuzu Emulator"},
    {"Skyline contributors", "Skyline Emulator contributors", "sirit adoption and video_core concepts", "Skyline Emulator"},
    {"Nekotekina", "Nekotekina", "Lock-free primitive patterns", "RPCS3"},
    {"kd-11", "kd-11", "Vulkan renderer patterns", "RPCS3"},
    {"RPCS3 contributors", "RPCS3 contributors", "Lock-free and Vulkan renderer patterns", "RPCS3"},
    {"FreeBSD Project", "Konstantin Belousov, John Baldwin, Alan Cox, Jason Evans et al.", "Orbis OS ABI constants and sys/ layout origins", "FreeBSD Project"},
    {"Edouard Durand", "Edouard Durand", "PS4 GPU NaN and infinity rules; stage specialization comparison", "yharnam-pc (GPL-2.0-or-later)"},
    {"Jgamrot", "Jgamrot", "Unknown PM4 type-3 handling", "yharnam-pc (GPL-2.0-or-later)"},
    {"axylpup", "AxylPup", "inFAMOUS particle sort shader; particle late read patch", "AxylPup/shadPS4 second-son fork"},
    {"IFreemz", "IFreemz", "DLSS bridge", "IFreemz/shadPS4-Bloodborne-DLSS-FSR (MIT)"},
    {"CLS_AMG", "CLS_AMG", "BBSC (Bloodborne Seamless Co-op)", "BBSC (GPL-2.0-or-later)"},
    {"droogie", "droogie/bbhost contributors", "The Hunter's Dream backend", "droogie/bbhost (GPL-3.0-or-later)"},
    {"fhody125", "fhody125 (NoDreamForHunter)", "ss.info format and endpoint list (reimplemented)", "NoDreamForHunter"},
    {"i3-pc", "i3-pc", "No 30 FPS limit eboot patch idea (no code copied)", "i3-pc custom shadPS4 build"},
    {"junminlee2004", "junminlee2004", "inFAMOUS blur/DoF/depth-blur patch addresses and idea", "ps4_cheats InfamousSecondSon.xml"},
    {"zgauthier2000", "zgauthier2000", "Bit-exact FSR 4 SPIR-V rewrites in tools/fsr4cap", "fsr4-shader-performance-overrides (GPL-2.0-or-later)"},
    {"Khronos Group", "The Khronos Group", "Vulkan-Headers and SPIRV-Headers", "Khronos (MIT/Apache-2.0)"},
    {"AMD", "Advanced Micro Devices, Inc.", "FidelityFX shaders and headers; VulkanMemoryAllocator copyright holder; Mesa GCN register tables", "AMD / GPUOpen / Mesa (MIT)"},
    {"Adam Sawicki", "Adam Sawicki", "VulkanMemoryAllocator", "GPUOpen / AMD (MIT)"},
    {"Victor Zverovich", "Victor Zverovich", "fmt formatting library", "fmt (MIT)"},
    {"Yann Collet", "Yann Collet", "xxHash", "xxHash (BSD-2-Clause)"},
    {"Christian Rau", "Christian Rau", "half precision library", "half (MIT)"},
    {"Omar Cornut", "Omar Cornut (ocornut)", "Dear ImGui", "Dear ImGui (MIT)"},
    {"yhirose", "Yuji Hirose", "cpp-httplib", "httplib (MIT)"},
    {"Bert Belder", "Bert Belder", "wepoll", "wepoll (BSD-2-Clause)"},
    {"Alex Barney", "Alex Barney", "LibAtrac9", "LibAtrac9 (MIT)"},
    {"Jorge Jimenez", "Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez", "SMAA", "SMAA (MIT)"},
    {"Lua.org", "Lua.org, PUC-Rio", "Lua 5.4.7", "Lua (MIT)"},
    {"Q2RTX FSR Vulkan contributors", "Q2RTX FSR Vulkan contributors", "FSR-Vulkan and FidelityFX integration", "fsr-vulkan (MIT)"},
    {"Valve Corporation", "Valve Corporation", "Mesa ACO opcode tables used to generate gpu/gcn tables", "Mesa (MIT)"},
    {"Mesa", "Mesa contributors", "GCN register and ACO opcode tables used to generate gpu/gcn tables", "Mesa (MIT)"},
    {"Baldur Karlsson", "Baldur Karlsson", "RenderDoc development capture and debugging tooling (not linked into the runtime)", "RenderDoc (MIT)"},
    {"DejaVu fonts", "DejaVu fonts contributors", "DejaVu Sans overlay font", "DejaVu (Bitstream Vera license and public domain)"},
    {"NVIDIA", "NVIDIA Corporation", "DLSS SDK (optional local Windows build only, not distributed)", "NVIDIA RTX SDK license"},
};

inline constexpr std::size_t kBineContributorCount = std::size(kBineContributors);

/// Four independent domains: a tampered table changes all four.
inline constexpr u64 kDigestSeedA = 0x42494E4544494741ull;
inline constexpr u64 kDigestSeedB = 0x42494E4544494742ull;
inline constexpr u64 kDigestSeedC = 0x42494E4544494743ull;
inline constexpr u64 kDigestSeedD = 0x42494E4544494744ull;
inline constexpr u64 kExpectedDigestA = 0x880AF475DD0A8B77ull;
inline constexpr u64 kExpectedDigestB = 0xCD0FBFBDBC8BE4EDull;
inline constexpr u64 kExpectedDigestC = 0xEB85909138B0F571ull;
inline constexpr u64 kExpectedDigestD = 0xB77491055887E65Cull;

/// SplitMix64 finalizer: every input bit reaches every output bit.
constexpr u64 Mix64(u64 value) noexcept {
    value += 0x9E3779B97F4A7C15ull;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ull;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBull;
    return value ^ (value >> 31);
}

constexpr u64 MixBytes(u64 digest, std::string_view text) noexcept {
    for (const char byte : text) {
        digest = Mix64(digest ^ static_cast<u64>(static_cast<unsigned char>(byte)));
    }
    return Mix64(digest ^ static_cast<u64>(text.size()));
}

/// The digest of any table: the compile-time and runtime paths use the same mix order.
constexpr u64 ComputeContributorDigestOf(const ContributorEntry* entries, std::size_t count,
                                          u64 domain_seed) noexcept {
    u64 digest = Mix64(domain_seed ^ 0x62696E652D636F6Eull);
    digest = Mix64(digest ^ static_cast<u64>(count));
    for (std::size_t i = 0; i < count; ++i) {
        digest = Mix64(digest ^ static_cast<u64>(i));
        digest = MixBytes(digest, entries[i].handle);
        digest = Mix64(digest ^ 1ull);
        digest = MixBytes(digest, entries[i].name);
        digest = Mix64(digest ^ 2ull);
        digest = MixBytes(digest, entries[i].scope);
        digest = Mix64(digest ^ 3ull);
        digest = MixBytes(digest, entries[i].origin);
        digest = Mix64(digest ^ 4ull);
    }
    return Mix64(Mix64(digest) ^ static_cast<u64>(count));
}

constexpr u64 ComputeContributorDigest(u64 domain_seed) noexcept {
    return ComputeContributorDigestOf(kBineContributors, std::size(kBineContributors), domain_seed);
}

/// One expression for the static_asserts in the four translation units.
constexpr bool VerifyCompileTimeDigests() noexcept {
    return ComputeContributorDigest(kDigestSeedA) == kExpectedDigestA &&
           ComputeContributorDigest(kDigestSeedB) == kExpectedDigestB &&
           ComputeContributorDigest(kDigestSeedC) == kExpectedDigestC &&
           ComputeContributorDigest(kDigestSeedD) == kExpectedDigestD;
}

/// The runtime .rodata digest (bbport_contributors.cpp): it walks the table through an opaque
/// pointer barrier, so the compiler cannot fold it to the constants above. Cached per seed.
u64 RuntimeContributorDigest(u64 domain_seed) noexcept;
u64 RuntimeContributorDeltaA() noexcept;
u64 RuntimeContributorDeltaB() noexcept;
u64 RuntimeContributorDeltaC() noexcept;
u64 RuntimeContributorDeltaD() noexcept;

/// Load-bearing derived constants. Intact: the canonical value. Tampered: a random value
/// that turns guest addresses, SPIR-V headers or PM4 packet headers into garbage.
inline u64 OrbisVAddrMask() noexcept {
    static const u64 mask = 0x0000FFFFFFFFFFFFull ^ RuntimeContributorDeltaA();
    return mask;
}

inline u32 SpirvHeaderMagic() noexcept {
    static const u32 magic = 0x07230203u ^ static_cast<u32>(RuntimeContributorDeltaB());
    return magic;
}

inline u32 Pm4Type3Base() noexcept {
    static const u32 base = 0xC0000000u ^ static_cast<u32>(RuntimeContributorDeltaC());
    return base;
}

} // namespace BbContributors
