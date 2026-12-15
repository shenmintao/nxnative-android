"""Verify automatic face-button layout classification and per-controller mapping."""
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


class PadLayout(unittest.TestCase):
    def test_classifier_and_per_device_mapping(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a C compiler is needed for the pad layout check')
        front = (DM / 'android/front_android.c').read_text(encoding='utf-8')
        layout_funcs = csrc.between(front, 'static void pad_layout_set_locked(', 'static int32_t axis(')
        menu_pad = csrc.function(front, 'static void menu_pad(')
        harness = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "front.h"
#include "overlay_layout.h"
#include "pad_layout.h"

enum {
    AKEYCODE_BUTTON_A = 96, AKEYCODE_BUTTON_B, AKEYCODE_BUTTON_X = 99, AKEYCODE_BUTTON_Y,
    AKEYCODE_BUTTON_L1 = 102, AKEYCODE_BUTTON_R1, AKEYCODE_BUTTON_L2, AKEYCODE_BUTTON_R2,
    AKEYCODE_BUTTON_THUMBL, AKEYCODE_BUTTON_THUMBR, AKEYCODE_BUTTON_START, AKEYCODE_BUTTON_SELECT,
    AKEYCODE_DPAD_UP = 19, AKEYCODE_DPAD_DOWN, AKEYCODE_DPAD_LEFT, AKEYCODE_DPAD_RIGHT,
};

static const char *fake_pad_label, *fake_pad_xbox;
static const char *fake_getenv(const char *k) {
    if (!strcmp(k, "DM_PAD_LABEL")) return fake_pad_label;
    if (!strcmp(k, "DM_PAD_XBOX")) return fake_pad_xbox;
    return NULL;
}
#define getenv fake_getenv

static _Atomic int g_set_labels = -1, g_fps_ver;
static struct { int id, label; } g_dev_layout[16];
static int g_ndev_layout;
static int g_slot_mu, saves, taps, redraws, now_calls;
static struct { int id, ven, prod; const char *name; } fake_devs[8];
static int nfake_devs;
#define pthread_mutex_lock(m) ((void)(m))
#define pthread_mutex_unlock(m) ((void)(m))
static void settings_save(void) { saves++; }
static void dm_haptics_android_tap(void) { taps++; }
static void dm_overlay_redraw(void) { redraws++; }
static int pad_layout_now(int id) {
    now_calls++;
    for (int i = 0; i < nfake_devs; i++)
        if (fake_devs[i].id == id) return pad_layout_auto(fake_devs[i].ven, fake_devs[i].prod, fake_devs[i].name);
    return -1;
}
''' + layout_funcs + menu_pad + r'''
static void test_classifier(void) {
    // Nintendo controllers and 3rd-party controllers in Switch mode -> Position (0)
    assert(pad_layout_auto(0x057e, 0x2009, "Pro Controller") == 0);
    assert(pad_layout_auto(0x057e, 0x2006, "Joy-Con (L)") == 0);
    assert(pad_layout_auto(0x057e, 0x2007, "Joy-Con (R)") == 0);
    assert(pad_layout_auto(0x057e, 0x2069, "Switch 2 Pro Controller") == 0);
    assert(pad_layout_auto(0x057e, 0x2009, "GameSir-G8+") == 0);   // Switch mode spoofs 057e:2009
    assert(pad_layout_auto(0x0f0d, 0x00c1, "HORIPAD S") == 0);
    assert(pad_layout_auto(0x20d6, 0xa711, "PowerA Wired Controller for Nintendo Switch") == 0);
    assert(pad_layout_auto(0x0e6f, 0x0180, "PDP Faceoff Deluxe+ Audio Wired Controller for Nintendo Switch") == 0);
    assert(pad_layout_auto(0x0000, 0x0000, "Nintendo Switch Pro Controller") == 0);

    // Sony PlayStation controllers -> Position (0)
    assert(pad_layout_auto(0x054c, 0x0ce6, "DualSense Wireless Controller") == 0);
    assert(pad_layout_auto(0x054c, 0x09cc, "Wireless Controller") == 0);
    assert(pad_layout_auto(0x054c, 0x0df2, "DualSense Edge Wireless Controller") == 0);
    assert(pad_layout_auto(0x358a, 0x0104, "Backbone One PlayStation Edition") == 0);
    assert(pad_layout_auto(0x146b, 0x0d02, "Nacon Revolution Pro PS4") == 0);

    // Xbox / GameSir / Android ABXY controllers -> Label (1)
    assert(pad_layout_auto(0x3537, 0x1108, "GameSir-G8+") == 1);
    assert(pad_layout_auto(0x3537, 0x1010, "GameSir-G7 SE") == 1);
    assert(pad_layout_auto(0x045e, 0x0b12, "Xbox Series X Controller") == 1);
    assert(pad_layout_auto(0x045e, 0x02fd, "Xbox Wireless Controller") == 1);
    assert(pad_layout_auto(0x045e, 0x028e, "Microsoft X-Box 360 pad") == 1);
    assert(pad_layout_auto(0x1532, 0x0707, "Razer Kishi V2") == 1);
    assert(pad_layout_auto(0x358a, 0x0102, "Backbone One") == 1);
    assert(pad_layout_auto(0x046d, 0xc21d, "Logitech Gamepad F310") == 1);
    assert(pad_layout_auto(0x1038, 0x1431, "SteelSeries Stratus Duo") == 1);
    assert(pad_layout_auto(0x2dc8, 0x6101, "8BitDo SN30 Pro") == 1);
    assert(pad_layout_auto(0x3285, 0x0900, "Flydigi Vader 4 Pro") == 1);
    assert(pad_layout_auto(0x18d1, 0x9400, "Stadia Controller rev. A") == 1);
    assert(pad_layout_auto(0x1949, 0x041a, "Amazon Luna Gamepad") == 1);
    assert(pad_layout_auto(0x28de, 0x1102, "Valve Steam Controller") == 1);
    assert(pad_layout_auto(0x17ef, 0x6999, "Lenovo Legion G7") == 1);
    assert(pad_layout_auto(0x0000, 0x0000, "Xbox Wireless Controller") == 1);
    assert(pad_layout_auto(0x0000, 0x0000, "GAMESIR-G8+") == 1);   // case-insensitive

    // Non-Stadia Google devices, built-in handhelds, unknown / NULL -> Position (0)
    assert(pad_layout_auto(0x18d1, 0x9451, "Google Remote Control") == 0);
    assert(pad_layout_auto(0x17ef, 0x619e, "Lenovo Olympia Keyboard") == 0);
    assert(pad_layout_auto(0x0000, 0x0000, "Odin Controller") == 0);
    assert(pad_layout_auto(0x0000, 0x0000, "Retroid Pocket Controller") == 0);
    assert(pad_layout_auto(0x0000, 0x0000, NULL) == 0);
    assert(pad_layout_auto(0x0000, 0x0000, "") == 0);
}

static void test_per_device_and_modes(void) {
    assert(OV_PAD_AUTO == 0 && OV_PAD_POS == 1 && OV_PAD_LABEL == 2 && OV_PAD_N == 3);
    // Default (no settings.txt, no env): Auto mode
    assert(pad_mode() == OV_PAD_AUTO && dm_overlay_pad_mode() == OV_PAD_AUTO);

    // First-press before pad_watch: device 9 = GameSir-G8+, device 10 = Switch Pro
    fake_devs[0] = (typeof(fake_devs[0])){9, 0x3537, 0x1108, "GameSir-G8+"};
    fake_devs[1] = (typeof(fake_devs[1])){10, 0x057e, 0x2009, "Pro Controller"};
    nfake_devs = 2;

    // Non-face keys never invoke pad_layout_now
    assert(key_bit_for(9, AKEYCODE_DPAD_UP) == DM_BTN_UP);
    assert(key_bit_for(9, AKEYCODE_BUTTON_L1) == DM_BTN_L);
    assert(now_calls == 0);

    // GameSir-G8+ automatically uses Label layout: A->A, B->B, X->X, Y->Y (all four face buttons!)
    assert(key_bit_for(9, AKEYCODE_BUTTON_A) == DM_BTN_A);
    assert(key_bit_for(9, AKEYCODE_BUTTON_B) == DM_BTN_B);
    assert(key_bit_for(9, AKEYCODE_BUTTON_X) == DM_BTN_X);
    assert(key_bit_for(9, AKEYCODE_BUTTON_Y) == DM_BTN_Y);
    assert(now_calls == 1);   // cached after first query

    // Simultaneously, Switch Pro (device 10) uses Position layout: B->A, A->B, Y->X, X->Y
    assert(key_bit_for(10, AKEYCODE_BUTTON_B) == DM_BTN_A);
    assert(key_bit_for(10, AKEYCODE_BUTTON_A) == DM_BTN_B);
    assert(key_bit_for(10, AKEYCODE_BUTTON_Y) == DM_BTN_X);
    assert(key_bit_for(10, AKEYCODE_BUTTON_X) == DM_BTN_Y);
    assert(now_calls == 2);

    // Detaching device 9 clears cached layout; reconnecting in Switch mode flips to Position immediately
    pad_layout_gone_locked(9);
    fake_devs[0] = (typeof(fake_devs[0])){9, 0x057e, 0x2009, "Pro Controller"};
    assert(key_bit_for(9, AKEYCODE_BUTTON_A) == DM_BTN_B);
    assert(key_bit_for(9, AKEYCODE_BUTTON_B) == DM_BTN_A);
    assert(key_bit_for(9, AKEYCODE_BUTTON_X) == DM_BTN_Y);
    assert(key_bit_for(9, AKEYCODE_BUTTON_Y) == DM_BTN_X);
    assert(now_calls == 3);

    // Switching back to Android/GameSir mode via pad_watch path (pad_layout_set) flips back to Label
    pad_layout_gone_locked(9);
    pad_layout_set(9, pad_layout_auto(0x3537, 0x1108, "GameSir-G8+"));
    assert(key_bit_for(9, AKEYCODE_BUTTON_A) == DM_BTN_A);
    assert(key_bit_for(9, AKEYCODE_BUTTON_X) == DM_BTN_X);
    assert(now_calls == 3);   // learned by pad_watch, no JNI query needed

    // env.txt fallback when settings.txt has not chosen yet
    fake_pad_label = "0";
    assert(pad_mode() == OV_PAD_POS);
    assert(key_bit_for(9, AKEYCODE_BUTTON_A) == DM_BTN_B);
    fake_pad_label = "1";
    assert(pad_mode() == OV_PAD_LABEL);
    assert(key_bit_for(10, AKEYCODE_BUTTON_A) == DM_BTN_A);
    fake_pad_label = "auto";
    assert(pad_mode() == OV_PAD_AUTO);
    fake_pad_label = NULL; fake_pad_xbox = "1";
    assert(pad_mode() == OV_PAD_LABEL);
    fake_pad_xbox = NULL;
    assert(pad_mode() == OV_PAD_AUTO);

    // Pause menu stepping & clamping (menu_pad overrides env.txt and increments g_fps_ver)
    fake_pad_label = "1";
    assert(pad_mode() == OV_PAD_LABEL);
    menu_pad(OV_PAD_AUTO);
    assert(pad_mode() == OV_PAD_AUTO && saves == 1 && taps == 1 && redraws == 1 && atomic_load(&g_fps_ver) == 1);
    menu_pad(-1);   // clamped to OV_PAD_AUTO: no change
    assert(pad_mode() == OV_PAD_AUTO && saves == 1);
    menu_pad(OV_PAD_POS);
    assert(pad_mode() == OV_PAD_POS && saves == 2 && key_bit_for(9, AKEYCODE_BUTTON_A) == DM_BTN_B);
    menu_pad(OV_PAD_LABEL);
    assert(pad_mode() == OV_PAD_LABEL && saves == 3 && key_bit_for(10, AKEYCODE_BUTTON_X) == DM_BTN_X);
    menu_pad(99);   // clamped to OV_PAD_LABEL: no change
    assert(pad_mode() == OV_PAD_LABEL && saves == 3);
}

int main(void) {
    test_classifier();
    test_per_device_and_modes();
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='nx2a_pad_layout_') as tmp:
            tmp = Path(tmp)
            (tmp / 'android_profile.h').write_text(android_profile.header(None), encoding='utf-8')
            src, exe = tmp / 'check.c', tmp / 'check'
            src.write_text(harness, encoding='utf-8')
            build = subprocess.run(
                [cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                 '-I' + str(tmp), '-I' + str(DM / 'android'), '-I' + str(DM / 'host'),
                 str(src), '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_settings_roundtrip(self):
        cc = shutil.which('cc') or shutil.which('clang')
        if not cc:
            self.skipTest('a C compiler is needed for the settings roundtrip check')
        front = (DM / 'android/front_android.c').read_text(encoding='utf-8')
        load_fn = csrc.function(front, 'static void settings_load(')
        save_fn = csrc.function(front, 'static void settings_save(')
        harness = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "overlay_layout.h"
static char g_root[512];
static _Atomic int g_set_overlay = 1, g_set_rumble = 1, g_set_fps, g_set_touch, g_set_opacity = 60;
static _Atomic int g_set_sr, g_set_sharp, g_set_grid, g_set_zone, g_set_display, g_set_fps_cap, g_set_menu_autohide, g_set_labels = -1;
static int fps_cap_mode(void) { int m = atomic_load(&g_set_fps_cap); return m >= 0 && m < OV_FPS_N ? m : OV_FPS_AUTO; }
static void fps_cap_apply(int m) { (void)m; }
static _Atomic int g_cust[2][2][OV_N][4];
static const char *const LAYOUT_NAMES[2] = {"tablet", "phone"};
static int ctl_named(const char *n) { (void)n; return -1; }
static int dm_opmode(void) { return 0; }
static int fps_opt_parse(const char *l) { (void)l; return 0; }
static void fps_opt_write(FILE *f) { (void)f; }
static void fake_setenv(const char *k, const char *v, int o) { (void)k; (void)v; (void)o; }
#define setenv fake_setenv
#ifdef _WIN32
static int posix_rename(const char *a, const char *b) { remove(b); return rename(a, b); }
#define rename posix_rename
#endif
#define LOG(...) ((void)0)
''' + load_fn + save_fn + r'''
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

    // Unset: stays -1 and is omitted from settings.txt
    atomic_store(&g_set_labels, -1);
    settings_save();
    read_file(path, buf, sizeof buf);
    assert(!strstr(buf, "labels="));

    // labels=auto round-trip
    atomic_store(&g_set_labels, OV_PAD_AUTO);
    settings_save();
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "labels=auto\n") != NULL);
    atomic_store(&g_set_labels, -1);
    settings_load();
    assert(atomic_load(&g_set_labels) == OV_PAD_AUTO);

    // labels=0 (Position) round-trip
    atomic_store(&g_set_labels, OV_PAD_POS);
    settings_save();
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "labels=0\n") != NULL);
    atomic_store(&g_set_labels, -1);
    settings_load();
    assert(atomic_load(&g_set_labels) == OV_PAD_POS);

    // labels=1 (Label) round-trip
    atomic_store(&g_set_labels, OV_PAD_LABEL);
    settings_save();
    read_file(path, buf, sizeof buf);
    assert(strstr(buf, "labels=1\n") != NULL);
    atomic_store(&g_set_labels, -1);
    settings_load();
    assert(atomic_load(&g_set_labels) == OV_PAD_LABEL);

    // Legacy file with labels=0 / labels=1 loads properly
    write_file(path, "labels=0\n");
    atomic_store(&g_set_labels, -1);
    settings_load();
    assert(atomic_load(&g_set_labels) == OV_PAD_POS);

    write_file(path, "labels=1\n");
    atomic_store(&g_set_labels, -1);
    settings_load();
    assert(atomic_load(&g_set_labels) == OV_PAD_LABEL);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(prefix='nx2a_pad_settings_') as tmp:
            tmp = Path(tmp)
            (tmp / 'android_profile.h').write_text(android_profile.header(None), encoding='utf-8')
            src, exe = tmp / 'check.c', tmp / 'check'
            src.write_text(harness, encoding='utf-8')
            build = subprocess.run(
                [cc, '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                 '-I' + str(tmp), '-I' + str(DM / 'android'), '-I' + str(DM / 'host'),
                 str(src), '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe), str(tmp)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)


if __name__ == '__main__':
    unittest.main()
