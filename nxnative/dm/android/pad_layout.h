// Automatic face-button layout classification for Android game controllers (front_android.c).
// Android normalizes standard controllers so BUTTON_A is South (bottom), BUTTON_B is East (right),
// BUTTON_X is West (left), and BUTTON_Y is North (top).
//   0 = Position (Nintendo layout: East -> A, South -> B, North -> X, West -> Y; also PlayStation and built-in handhelds)
//   1 = Label    (Xbox / Android ABXY layout: South -> A, East -> B, West -> X, North -> Y)
// No Android or JNI headers here: tests/test_pad_layout.py compiles and exercises this directly on the host.
#ifndef DM_PAD_LAYOUT_H
#define DM_PAD_LAYOUT_H
#include <stddef.h>

static inline int pad_name_has(const char *name, const char *needle) {
    if (!name || !needle || !*needle) return 0;
    for (const char *p = name; *p; p++) {
        size_t i = 0;
        while (needle[i]) {
            unsigned char a = (unsigned char)p[i], b = (unsigned char)needle[i];
            if (!a) return 0;
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) break;
            i++;
        }
        if (!needle[i]) return 1;
    }
    return 0;
}

static inline int pad_layout_auto(int vendor, int product, const char *name) {
    // 1. Official Nintendo controllers, plus 3rd-party pads in Switch mode (which spoof 057e:2009)
    if (vendor == 0x057e) return 0;
    // 2. Sony PlayStation controllers (Cross/Circle/Square/Triangle: positional Nintendo mapping)
    if (vendor == 0x054c) return 0;

    // 3. Explicit Nintendo or PlayStation names override multi-platform vendors (HORI, PowerA, PDP, Backbone PS, Nacon PS)
    if (name && *name) {
        static const char *const POS_NAMES[] = {
            "nintendo", "joy-con", "joycon", "pro controller", "switch",
            "snes", "famicom", "gamecube", "horipad s",
            "playstation", "dualshock", "dualsense", "ps3", "ps4", "ps5",
        };
        for (size_t i = 0; i < sizeof POS_NAMES / sizeof POS_NAMES[0]; i++)
            if (pad_name_has(name, POS_NAMES[i])) return 0;
    }

    // 4. Known Xbox / Android ABXY-South-A controller USB/BT vendor IDs
    switch (vendor) {
    case 0x045e:   // Microsoft Xbox 360 / One / Series / Elite (and XInput mode on 3rd-party pads)
    case 0x3537:   // GameSir (G8, G8+, G7, X2/X3/X4/X5, Nova, Cyclone, Tarantula in Android/Xbox mode)
    case 0x1532:   // Razer (Kishi, Kishi V2/Ultra, Wolverine, Junglecat)
    case 0x358a:   // Backbone One (Standard/Xbox; PlayStation edition handled in step 3)
    case 0x046d:   // Logitech (F310/F510/F710, G Cloud)
    case 0x1038:   // SteelSeries (Stratus+, Stratus Duo, Nimbus)
    case 0x24c6:   // PowerA / BDA / MOGA (Xbox/Android)
    case 0x0e6f:   // PDP (Xbox; Switch models handled in step 3)
    case 0x20d6:   // PowerA (Xbox/MOGA; Switch models handled in step 3)
    case 0x1bad:   // Harmonix / Mad Catz / Razer Xbox 360
    case 0x0738:   // Mad Catz
    case 0x0955:   // NVIDIA Shield
    case 0x1949:   // Amazon Luna
    case 0x28de:   // Valve Steam Controller / Steam Deck
    case 0x2dc8:   // 8BitDo (Android/Xbox/D-Input; Switch mode reports 0x057e)
    case 0x3285:   // Flydigi (Vader, Apex, Direwolf; Switch mode reports 0x057e)
    case 0x2f24:   // EasySMX / GuliKit / Beitong
    case 0x20bc:   // Beitong / Betop
    case 0x2e24:   // Abxylute / Hyperkin
    case 0x146b:   // BigBen / Nacon (MG-X; PS models handled in step 3)
    case 0x11c9:   // Nacon / BigBen
    case 0x2e95:   // SCUF
    case 0x10f5:   // Turtle Beach
    case 0x35e0:   // Turtle Beach (Atom / Stealth)
    case 0x044f:   // Thrustmaster (eSwap X)
    case 0x2563:   // ShanWan Android/Xbox HID
        return 1;
    case 0x18d1:   // Google: only Stadia Controller (0x9400), not remotes/keyboards/styluses
        if (product == 0x9400) return 1;
        break;
    default:
        break;
    }

    // 5. Name-based detection for Bluetooth / OEM controllers with VID 0 or generic VIDs
    if (name && *name) {
        static const char *const LABEL_NAMES[] = {
            "xbox", "x-box", "xinput", "x-input",
            "gamesir", "kishi", "backbone", "flydigi", "vader", "direwolf",
            "stadia", "luna", "shield", "moga", "stratus", "legion",
            "abxylute", "logitech", "gulikit", "easysmx", "beitong", "betop",
            "nacon", "mg-x", "turtle beach", "scuf", "steam", "8bitdo",
        };
        for (size_t i = 0; i < sizeof LABEL_NAMES / sizeof LABEL_NAMES[0]; i++)
            if (pad_name_has(name, LABEL_NAMES[i])) return 1;
    }

    // 6. Default: Position (built-in Android handhelds, unknown Nintendo-style pads, virtual input)
    return 0;
}

#endif
