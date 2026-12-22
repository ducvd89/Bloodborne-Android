// bbport: the live settings of Lossless Scaling frame generation (Bionic only).
//
// The app's "Frame generation" menu writes bbport/lsfg.state (whole file, then a rename) and the
// presenter follows it while the game runs; run-bionic.sh writes the same file at start from
// bbport.ini and names it in BB_LSFG_STATE_FILE. The file is the one source of truth:
//
//     multiplier=3      0 or missing: off; 2, 3, 4: frames shown per game frame
//     flow=0.75         flow scale, 0.25 .. 1.0
//     performance=1     1: the light model, 0: the quality model
//     fp16=1            1 (default): half-precision shaders when Lossless.dll and the GPU have them
//     model=lsfg        lsfg (default): Lossless Scaling's LSFG 3.1 from Lossless.dll; lsfg4: its experimental
//                       LSFG 4.0 (the Lossless.dll of Lossless Scaling 3.3 or newer; performance is ignored);
//                       mako: the experimental MAKO-FG backend of Bloodframe 2.0 (bbport/mako-fg/model,
//                       downloaded by the app)
//
// Without BB_LSFG_STATE_FILE (a harness, a desktop run) the same four settings come from the
// environment once, at start: BB_LSFG_MULTIPLIER, BB_LSFG_FLOW_SCALE, BB_LSFG_PERFORMANCE, BB_LSFG_FP16, BB_LSFG_MODEL.
#pragma once
#ifdef __ANDROID__
#include <chrono>
#include <string>
#include "common/types.h"

namespace BbLsfgState {

enum class Model : u32 {
    Lsfg = 0, ///< Lossless Scaling frame generation 3.1, shaders from the player's Lossless.dll
    Mako = 1, ///< Bloodframe 2.0's experimental MAKO-FG backend (bb_lsfg_init_v2), no Lossless.dll
    Lsfg4 = 2, ///< Lossless Scaling frame generation 4.0 (bb_lsfg_init_v2), experimental; one model
};

/// "lsfg", "lsfg4" or "mako".
const char* ModelName(Model model);

struct State {
    u32 multiplier = 0; ///< 0: off, else 2-4
    Model model = Model::Lsfg;
    float flow = 0.75f;
    bool performance = true;
    bool fp16 = true; ///< half precision wanted (Bloodframe falls back to full precision when it cannot)

    bool On() const {
        return multiplier >= 2;
    }
    bool operator==(const State& other) const {
        return multiplier == other.multiplier && flow == other.flow && performance == other.performance &&
               fp16 == other.fp16 && model == other.model;
    }
};

/// BB_LSFG_STATE_FILE, or null.
const char* FilePath();

/// Reads the file into `state` (keys it lacks keep their value). False when it is missing, cannot
/// be read, or has no valid multiplier line. Only complete lines count: a half-written last line
/// is ignored.
bool Read(const char* path, State& state);

/// The environment's settings (BB_LSFG_MULTIPLIER, BB_LSFG_FLOW_SCALE, BB_LSFG_PERFORMANCE, BB_LSFG_FP16,
/// BB_LSFG_MODEL).
State FromEnvironment();

/// The state at start: the file when there is one and it reads, else the environment.
State Initial();

/// The player's Lossless.dll: BB_LSFG_DLL when that file exists, else bbport/Lossless.dll next to
/// the state file, else Bloodborne/Lossless.dll of shared storage (the order run-bionic.sh uses).
/// Empty when there is none.
std::string FindDll();

/// The MAKO-FG model directory (weights.bin, transport.spv, ...): BB_MAKO_MODEL when it holds weights.bin,
/// else bbport/mako-fg/model next to the state file (where the app downloads it). Empty when there is none.
/// Bloodframe checks the files' SHA-256 itself.
std::string FindMakoModel();

/// Follows the file cheaply: at most one stat() every 250 ms, a read only when it changed.
class Watcher {
public:
    /// `initial`: the state the game started with (Initial()).
    explicit Watcher(const State& initial) : last{initial} {}

    /// True when the file was rewritten and reads: `state` is then what it says (equal to the
    /// last one when only the time changed: a retry the player asked for).
    bool Poll(State& state);

private:
    std::chrono::steady_clock::time_point last_check{};
    long long signature_time = 0;
    long long signature_size = -1;
    unsigned long long signature_inode = 0;
    bool seen = false;
    State last;
};

} // namespace BbLsfgState
#endif // __ANDROID__
