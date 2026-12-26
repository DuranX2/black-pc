// --start-mission N (1-8) [--difficulty D] (0-3, default 1): straight into a mission, for testing. Runs on every
// front-end update (fe/calls.cpp fe_dispatch, the front end's own thread) and follows the page names:
//   PressStart, IntroCredits, BlackIntroSequence: START every 1.5 s (the boot screens; movies skip with it)
//   blacktitlemenu2 (the title menu), once it has been up 1.5 s (called as the page name changed, the call did
//     nothing: the menu was not ready; tried again every 5 s while it stays): the front end's LevelSelect FUN_0011B890 (mission index 0-7) and
//     SelectedDifficulty FUN_00124F00 (sets the difficulty and starts the mission), as CONTINUE LAST GAME does
//   FMVPlayer after that: START every 1.5 s (the mission's opening movie)
// Page names from the log ("[input] front-end page"). memcardmessage (the profile check) is left alone.
#include "common.h"
#include "xbe.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace xinput {
void auto_press(uint32_t buttons, uint32_t hold_ms);
}

namespace {
bool g_started, g_done;
ULONGLONG g_next_press, g_title_since, g_next_try;

void press_start()
{
    ULONGLONG now = GetTickCount64();
    if (now < g_next_press) return;
    g_next_press = now + 1500;
    xinput::auto_press(0x10, 300); // START
}
} // namespace

void autostart_update()
{
    if (g_cfg.start_mission < 1 || g_done) return;
    uint32_t fe = *(const uint32_t *)(uintptr_t)xbe_va(0x002D199C);
    if (!fe) return;
    const char *page = (const char *)(uintptr_t)(fe + 0x3840);
    if (!g_started) {
        if (!strcmp(page, "PressStart") || !strcmp(page, "IntroCredits") || !strcmp(page, "BlackIntroSequence")) press_start();
        if (strcmp(page, "blacktitlemenu2") != 0) {
            g_title_since = 0;
            return;
        }
        ULONGLONG now = GetTickCount64();
        if (!g_title_since) g_title_since = now;
        if (now < g_title_since + 1500 || now < g_next_try) return;
        g_next_try = now + 5000;
        char mission[8], difficulty[8];
        snprintf(mission, sizeof mission, "%d", g_cfg.start_mission - 1);
        snprintf(difficulty, sizeof difficulty, "%d", g_cfg.start_difficulty);
        logf("autostart: mission %d, difficulty %d", g_cfg.start_mission, g_cfg.start_difficulty);
        g_started = true;
        using Call = void(__cdecl *)(const char *);
        ((Call)(uintptr_t)xbe_va(0x0011B890))(mission);    // LevelSelect
        ((Call)(uintptr_t)xbe_va(0x00124F00))(difficulty); // SelectedDifficulty: sets it and starts the mission
        return;
    }
    if (!strcmp(page, "blacktitlemenu2")) { // still on the title menu: not taken, try again (above)
        g_started = false;
        return;
    }
    if (!strcmp(page, "FMVPlayer")) press_start();
    else if (!page[0]) g_done = true; // in play (no front-end page)
}
