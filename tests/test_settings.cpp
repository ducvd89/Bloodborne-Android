// SPDX-License-Identifier: GPL-2.0-or-later
// bbport_settings.cpp: the menu saves its keys into bbport.ini and keeps the launcher's (controls).
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>
#include "gpu/shim/bbport_settings.h"

static std::string Read(const char* path) {
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

int main() {
    {
        // Changed while the game runs (bbport_live.h): only what needs no new start.
        auto& v = BbSettings::Get();
        v.upscaler = BbSettings::UpscalerGsr2;
        assert(BbSettings::SetLive("upscaler", "fsr3") && v.upscaler == BbSettings::UpscalerFsr3);
        assert(!BbSettings::SetLive("upscaler", "off") && v.upscaler == BbSettings::UpscalerFsr3);
        v.upscaler = BbSettings::UpscalerOff;
        assert(!BbSettings::SetLive("upscaler", "gsr2") && v.upscaler == BbSettings::UpscalerOff);
        v.upscaler = BbSettings::UpscalerFsr3;
        assert(BbSettings::SetLive("sharpness", "0.40") && v.sharpness == 0.4f);
        assert(BbSettings::SetLive("show_fps", "1") && v.show_fps);
        v.show_fps = false;
        const int preset = v.preset;
        assert(!BbSettings::SetLive("preset", "5") && v.preset == preset);
        v.sharpness = 0.3f;
    }

    char path[] = "/tmp/bbport-settings-test-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    const char ini[] = "# launcher\nupscaler=fsr3\nkey.cross=X, Space\npad.circle=a\nshow_fps=0\n"
                       "fullscreen_hint=1\n";
    assert(write(fd, ini, sizeof(ini) - 1) == ssize_t(sizeof(ini) - 1));
    close(fd);
    setenv("BB_CONFIG", path, 1);

    BbSettings::Load();
    auto& s = BbSettings::Get();
    assert(s.upscaler == BbSettings::UpscalerFsr3 && !s.show_fps && s.menu_x < 0.0f);
    s.show_fps = true;
    s.upscaler = BbSettings::UpscalerFsr411;
    s.menu_x = 0.625f;
    s.menu_y = 0.125f;
    BbSettings::Save();

    const std::string saved = Read(path);
    // The launcher's controls, its other keys and comments stay; the menu's keys are replaced
    // in place, new ones appended.
    assert(saved.find("# launcher\nupscaler=fsr411\nkey.cross=X, Space\npad.circle=a\nshow_fps=1\n"
                      "fullscreen_hint=1\n") == 0);
    assert(saved.find("menu_pos=0.6250,0.1250\n") != std::string::npos);
    assert(saved.find("upscaler=fsr3") == std::string::npos);

    s.menu_x = -1.0f;
    s.menu_y = -1.0f;
    BbSettings::Load();
    assert(s.menu_x == 0.625f && s.menu_y == 0.125f && s.upscaler == BbSettings::UpscalerFsr411);
    s.upscaler = BbSettings::UpscalerDlss;
    BbSettings::Save();
    s.upscaler = BbSettings::UpscalerOff;
    BbSettings::Load();
    assert(s.upscaler == BbSettings::UpscalerDlss);
    assert(Read(path).find("upscaler=dlss") != std::string::npos);
    unlink(path);
    std::puts("PASS: settings save keeps other keys, menu position");
}
