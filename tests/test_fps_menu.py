"""Exercise the pause menu's live Frame rate setting (Auto / 30 FPS / 60 FPS) across real C code."""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

from porter.upstream import android_profile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import csrc  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
DM = ROOT / 'nxnative/dm'


class FpsMenu(unittest.TestCase):
    def test_settings_roundtrip_and_menu_actions(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a C compiler is required')
        front = (DM / 'android/front_android.c').read_text(encoding='utf-8')
        helpers = csrc.between(front, 'static _Atomic int g_set_fps_cap', '// the menu button in play')
        load_fn = csrc.function(front, 'static void settings_load(')
        save_fn = csrc.function(front, 'static void settings_save(')
        menu_fn = csrc.function(front, 'static void menu_fps_cap(')
        harness = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overlay_layout.h"
''' + csrc.PACING_INCLUDE + r'''
static char g_root[512];
static _Atomic int g_set_overlay = 1, g_set_rumble = 1, g_set_fps, g_set_touch, g_set_opacity = 60;
static _Atomic int g_set_sr, g_set_sharp, g_set_grid, g_set_zone, g_set_display, g_set_menu_autohide, g_set_labels = -1;
static _Atomic int g_fps_ver;
static _Atomic int g_cust[2][2][OV_N][4];
static const char *const LAYOUT_NAMES[2] = {"tablet", "phone"};
static int taps, redraws;
static int ctl_named(const char *n) { (void)n; return -1; }
static int dm_opmode(void) { return 0; }
static int fps_opt_parse(const char *l) { (void)l; return 0; }
static void fps_opt_write(FILE *f) { (void)f; }
static void dm_haptics_android_tap(void) { taps++; }
static void dm_overlay_redraw(void) { redraws++; }
static void fake_setenv(const char *k, const char *v, int o) { (void)k; (void)v; (void)o; }
#define setenv fake_setenv
#ifdef _WIN32
static int posix_rename(const char *a, const char *b) { remove(b); return rename(a, b); }
#define rename posix_rename
#endif
#define LOG(...) ((void)0)
''' + helpers + load_fn + save_fn + menu_fn + r'''
static void write_file(const char *path, const char *content) {
    FILE *f = fopen(path, "w"); assert(f); fputs(content, f); fclose(f);
}
static void read_file(const char *path, char *buf, size_t n) {
    FILE *f = fopen(path, "r"); assert(f); size_t r = fread(buf, 1, n - 1, f); buf[r] = 0; fclose(f);
}
int main(int argc, char **argv) {
    assert(argc == 2);
    snprintf(g_root, sizeof g_root, "%s", argv[1]);
    char path[600], buf[1024];
    snprintf(path, sizeof path, "%s/settings.txt", g_root);

    // Default: Auto (0)
    assert(fps_cap_mode() == OV_FPS_AUTO && dm_overlay_fps_mode() == OV_FPS_AUTO && dm_pacing_override() == 0);

    // Menu selection updates pacing override immediately, bumps g_fps_ver, saves settings.txt
    menu_fps_cap(OV_FPS_60);
    assert(dm_overlay_fps_mode() == OV_FPS_60 && dm_pacing_override() == 60);
    assert(atomic_load(&g_fps_ver) == 1 && taps == 1 && redraws == 1);
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "fps_cap=60\n") != NULL);

    // Out-of-range clamps cleanly without spurious saves
    menu_fps_cap(99);
    assert(dm_overlay_fps_mode() == OV_FPS_60 && atomic_load(&g_fps_ver) == 1 && taps == 1);

    // Reload from settings.txt restores 60 FPS override before host_thread starts
    atomic_store(&g_set_fps_cap, OV_FPS_AUTO);
    dm_pacing_set_override(0);
    settings_load();
    assert(dm_overlay_fps_mode() == OV_FPS_60 && dm_pacing_override() == 60);

    // Switch to 30 FPS and reload
    menu_fps_cap(OV_FPS_30);
    assert(dm_overlay_fps_mode() == OV_FPS_30 && dm_pacing_override() == 30 && atomic_load(&g_fps_ver) == 2);
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "fps_cap=30\n") != NULL);
    atomic_store(&g_set_fps_cap, OV_FPS_AUTO);
    dm_pacing_set_override(0);
    settings_load();
    assert(dm_overlay_fps_mode() == OV_FPS_30 && dm_pacing_override() == 30);

    // Switch back to Auto and reload
    menu_fps_cap(OV_FPS_AUTO);
    assert(dm_overlay_fps_mode() == OV_FPS_AUTO && dm_pacing_override() == 0 && atomic_load(&g_fps_ver) == 3);
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "fps_cap=auto\n") != NULL);
    atomic_store(&g_set_fps_cap, OV_FPS_60);
    dm_pacing_set_override(60);
    settings_load();
    assert(dm_overlay_fps_mode() == OV_FPS_AUTO && dm_pacing_override() == 0);

    // Invalid value in settings.txt falls back safely to Auto
    write_file(path, "fps_cap=120\n");
    atomic_store(&g_set_fps_cap, OV_FPS_60);
    settings_load();
    assert(dm_overlay_fps_mode() == OV_FPS_AUTO && dm_pacing_override() == 0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='nx2a_fps_menu_settings_') as tmp:
            tmp = Path(tmp)
            csrc.pacing_files(tmp)
            (tmp / 'android_profile.h').write_text(android_profile.header(None), encoding='utf-8')
            src, exe = tmp / 'check.c', tmp / 'check'
            src.write_text(harness, encoding='utf-8')
            build = subprocess.run(
                [cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                 f'-I{tmp}', f'-I{DM / "android"}', f'-I{DM / "host"}',
                 str(src), '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe), str(tmp)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_fstep_live_switch_unlocks_hold_and_caps_30(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a C compiler is required')
        nvn = csrc.read('nxnative/dm/gfx/nvn/hle_nvn.c')
        fstep_cap = csrc.function(nvn, 'static int fps_step_cap(', 'hle_nvn.c')
        fstep_hold = csrc.function(nvn, 'static int fstep_hold(', 'hle_nvn.c')
        fstep_sync = csrc.function(nvn, 'static void fstep_sync_target(', 'hle_nvn.c')
        fstep_tick = csrc.function(nvn, 'static void fstep_tick(', 'hle_nvn.c')
        harness = r'''
#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn_fstep.h"
''' + csrc.PACING_INCLUDE + r'''
typedef struct { uint64_t presents; } win_t;
static uint64_t g_fake_now_ns = 10000000000ULL, g_frame, g_fs_start, g_fs_wait, g_fs_pq;
static _Atomic uint64_t g_fs_replay_ns;
static _Atomic int g_fs_k;
static nvn_fstep g_fs;
static nvn_fgpu g_fg;
static int g_fs_pshare = 100, g_movie;
static double g_gpu_ms = 12.0;
static uint8_t g_fake_fps_state[0x40];
static uint8_t *dm_fps_state = g_fake_fps_state;
static void log_noop(const char *fmt, ...) { (void)fmt; }
#define LOG(...) log_noop(__VA_ARGS__)
static uint64_t now_ns(void) { return g_fake_now_ns; }
static double mtl_gpu_ms(uint64_t f) { (void)f; return g_gpu_ms; }
static int mtl_link_active(void) { return 0; }
static int dm_movie_playing(void) { return g_movie; }
static int front_screen_max_fps(void) { return 120; }
static int fstep_cpu_slowed(uint64_t presents) { (void)presents; return 0; }
static int dm_thermal_now(void) { return 0; }
static int dm_low_power_now(void) { return 0; }
''' + fstep_cap + fstep_hold + fstep_sync + fstep_tick + r'''
static void step_frame(win_t *w, double shown_vs, double rpl_vs, double gpu_ms) {
    const double v = 1e9 / 60.0;
    g_fake_now_ns += (uint64_t)llround(shown_vs * v);
    g_fs_start = g_fake_now_ns; g_fs_wait = 0; g_fs_pq = 0;
    atomic_store(&g_fs_replay_ns, (uint64_t)llround(rpl_vs * v));
    g_gpu_ms = gpu_ms;
    g_frame++; w->presents++;
    fstep_sync_target();
    fstep_tick(w);
}
int main(void) {
    win_t w = {0};
    // Simulate BotW profile (fps_target=60, fps_hold=1) initialized by loader.c
    float boot = 60.0f; memcpy(dm_fps_state, &boot, sizeof boot);
    for (int i = 0; i < 10; i++) step_frame(&w, 1.0, 0.30, 12.0);
    assert(g_fs.k == 1 && fps_step_cap() == 60);

    // Auto mode: three 19 ms frames (~53 fps) trigger hold down to 30 fps (k = 2)
    for (int i = 0; i < 4; i++) step_frame(&w, 1.15, 1.15, 19.0);
    assert(g_fs.k == 2 && atomic_load(&g_fs_k) == 2);

    // Pause menu -> 60 FPS: VERY NEXT FRAME unlocks k=2 -> k=1 and stays k=1 under 19 ms frames
    dm_pacing_set_override(60);
    step_frame(&w, 1.15, 1.15, 19.0);
    assert(g_fs.k == 1 && atomic_load(&g_fs_k) == 1 && fps_step_cap() == 60);
    for (int i = 0; i < 30; i++) {
        step_frame(&w, 1.15, 1.15, 19.0);
        assert(g_fs.k == 1 && atomic_load(&g_fs_k) == 1);
    }

    // Prerendered movie still forces 30 fps cap even in 60 FPS mode
    g_movie = 1;
    assert(fps_step_cap() == 30);
    g_movie = 0;
    assert(fps_step_cap() == 60);

    // Pause menu -> 30 FPS: dm_fps_state updates to 30.0f and k locks at 2
    dm_pacing_set_override(30);
    step_frame(&w, 1.0, 0.30, 10.0);
    assert(fps_step_cap() == 30 && g_fs.k == 2 && atomic_load(&g_fs_k) == 2);

    // Pause menu -> Auto: restores profile target (60) and hold behavior
    dm_pacing_set_override(0);
    step_frame(&w, 1.0, 0.30, 10.0);
    assert(fps_step_cap() == 60 && g_fs.k == 1);
    for (int i = 0; i < 35; i++) step_frame(&w, 1.15, 1.15, 19.0);
    assert(g_fs.k == 2);   // probe grace passes, hold steps up again in Auto
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='nx2a_fps_menu_fstep_') as tmp:
            tmp = Path(tmp)
            csrc.pacing_files(tmp)
            # BotW-like profile: fps_target=60, fps_hold=1
            (tmp / 'game_profile.h').write_text(
                '#pragma once\n'
                '#define DM_GAME_FPS_TARGET 60\n'
                '#define DM_GAME_FPS_CEILING 0\n'
                '#define DM_GAME_FPS_HOLD 1\n'
                '#define DM_GAME_PRESENT_DISPLAY 0\n',
                encoding='utf-8',
            )
            src, exe = tmp / 'check.c', tmp / 'check'
            src.write_text(harness, encoding='utf-8')
            build = subprocess.run(
                [cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                 f'-I{tmp}', f'-I{DM / "gfx/nvn"}', f'-I{DM / "host"}',
                 str(src), '-lm', '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_android_governor_and_ceiling_live_override(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a C compiler is required')
        perf = (DM / 'android/perf_android.c').read_text(encoding='utf-8')
        present = (DM / 'android/gfx_vk_present.c').read_text(encoding='utf-8')
        controller = csrc.between(perf, 'static const int64_t STEPS[]', '// hle_nvn.c, the first acquire')
        hint, shown = controller.index("// The frame's work to the CPU hint"), controller.index("// The frames' time on screen")
        controller = controller[:hint] + controller[shown:]
        controller = controller.replace('__attribute__((weak)) int dm_fps_ceiling(void) { return 0; }', '')
        ceiling_fn = csrc.function(present, 'int dm_fps_ceiling(')
        harness = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define LOG(...) do { if (0) printf(__VA_ARGS__); } while (0)
#ifdef _WIN32
static int unsetenv(const char *k) { char s[256]; snprintf(s, sizeof s, "%s=", k); return _putenv(s); }
#endif
''' + csrc.PACING_INCLUDE + r'''
static uint8_t *dm_fps_state;
''' + ceiling_fn + controller + r'''
int main(void) {
    unsetenv("DM_FPS_CEILING"); unsetenv("DM_ADAPTIVE_FPS"); unsetenv("DM_FPS_PIN");
    // Profile with 30 fps ceiling: Auto caps at 30 fps
    game_mode_sync();
    assert(dm_fps_ceiling() == 30 && dm_present_period_adapt(16666667) == 33333333);

    // Pause menu -> 60 FPS: immediately lifts profile ceiling & disables adaptive step-down even before game_mode_sync
    dm_pacing_set_override(60);
    assert(dm_fps_ceiling() == 0 && dm_present_period_adapt(16666667) == 16666667);
    game_mode_sync();
    assert(!adaptive_enabled());
    for (int i = 0; i < 80; i++) adapt_frame(30000000, 10000000000ll + i * 20000000ll);
    assert(dm_present_period_adapt(16666667) == 16666667);

    // Pause menu -> 30 FPS: immediately caps non-fstep games at 30 fps
    dm_pacing_set_override(30);
    assert(dm_fps_ceiling() == 30 && dm_present_period_adapt(16666667) == 33333333);
    game_mode_sync();
    assert(dm_present_period_adapt(16666667) == 33333333);

    // Frame-step game (dm_fps_state != NULL) stays exempt from 30 fps present ceiling so VFR override runs at 1.0x
    uint8_t fake_state[0x40] = {0};
    dm_fps_state = fake_state;
    assert(dm_fps_ceiling() == 0 && dm_present_period_adapt(16666667) == 16666667);
    dm_fps_state = NULL;

    // Pause menu -> Auto: restores profile ceiling & adaptive governor cleanly
    dm_pacing_set_override(0);
    game_mode_sync();
    assert(adaptive_enabled() && dm_fps_ceiling() == 30 && dm_present_period_adapt(16666667) == 33333333);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='nx2a_fps_menu_gov_') as tmp:
            tmp = Path(tmp)
            csrc.pacing_files(tmp)
            (tmp / 'game_profile.h').write_text(
                '#pragma once\n'
                '#define DM_GAME_FPS_TARGET 0\n'
                '#define DM_GAME_FPS_CEILING 30\n'
                '#define DM_GAME_FPS_HOLD 1\n'
                '#define DM_GAME_PRESENT_DISPLAY 0\n',
                encoding='utf-8',
            )
            src, exe = tmp / 'check.c', tmp / 'check'
            src.write_text(harness, encoding='utf-8')
            build = subprocess.run(
                [cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror', f'-I{tmp}', str(src), '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()
