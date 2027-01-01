// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_live.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <sys/stat.h>

#include "bbport_frame_rate.h"
#include "bbport_game_menu.h"
#include "bbport_settings.h"

namespace BbLive {

namespace {

std::atomic<unsigned>& Limit() {
    static std::atomic<unsigned> value = [] {
        const char* env = std::getenv("BB_FPS_LIMIT");
        return unsigned(std::max(0L, env ? std::strtol(env, nullptr, 0) : 0L));
    }();
    return value;
}

std::atomic<bool>& VsyncSetting() {
    static std::atomic<bool> value = [] {
        const char* env = std::getenv("BB_VSYNC");
        return env && env[0] == '1';
    }();
    return value;
}

void Apply(const std::string& key, const std::string& value) {
    const int number = std::atoi(value.c_str());
    if (key == "fps_limit") {
        if (number == 0 || (number >= 30 && number <= 240)) {
            Limit() = unsigned(number);
        }
    } else if (key == "vsync") {
        VsyncSetting() = number != 0;
    } else if (key == "speed_floor") {
        BbFrameRate::SetSlowestRate(float(number));
    } else {
        BbSettings::SetLive(key, value);
    }
}

} // namespace

unsigned FrameLimit() {
    return Limit().load(std::memory_order_relaxed);
}

bool Vsync() {
    return VsyncSetting().load(std::memory_order_relaxed);
}

void Poll() {
    using Clock = std::chrono::steady_clock;
    static const char* const path = std::getenv("BB_LIVE_FILE");
    static Clock::time_point checked{};
    static long long seen_time = 0;
    static unsigned long long seen_inode = 0;
    const auto now = Clock::now();
    if (!path || now - checked < std::chrono::milliseconds(250)) {
        return;
    }
    checked = now;
    struct stat st {};
    if (stat(path, &st) != 0) {
        return;
    }
    const long long time = st.st_mtim.tv_sec * 1'000'000'000ll + st.st_mtim.tv_nsec;
    if (time == seen_time && st.st_ino == seen_inode) {
        return;
    }
    std::FILE* file = std::fopen(path, "r");
    if (!file) {
        return;
    }
    seen_time = time;
    seen_inode = st.st_ino;
    std::string applied;
    char line[256];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text{line};
        text.erase(text.find_last_not_of(" \t\r\n") + 1);
        const auto eq = text.find('=');
        if (eq != std::string::npos) {
            Apply(text.substr(0, eq), text.substr(eq + 1));
            applied += " " + text;
        }
    }
    std::fclose(file);
    BbGameMenu::Reload();
    std::printf("Settings: changed while running:%s\n", applied.c_str());
    std::fflush(stdout);
}

} // namespace BbLive
