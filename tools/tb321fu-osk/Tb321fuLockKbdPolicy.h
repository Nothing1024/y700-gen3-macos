// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C state-machine policy and macOS CGKeyCode -> USB HID Keyboard Usage (Page 0x07)
// mapping for rendering tb321fu-liquidkbd natively above macOS Lock Screen / LoginWindow
// via SkyLight SLSSpaceSetAbsoluteLevel(500) + IOHIDEventSystemClientDispatchEvent.
#ifndef TB321FU_LOCK_KBD_POLICY_H
#define TB321FU_LOCK_KBD_POLICY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool lock_space_active;
} Tb321fuLockKbdPolicy;

typedef struct {
    bool enter_lock_space;
    bool leave_lock_space;
    bool show_liquid_panel;
    bool hide_liquid_panel;
    bool disable_legacy_ua;
    const char *reason;
} Tb321fuLockKbdDecision;

static inline void tb_lock_kbd_init(Tb321fuLockKbdPolicy *p) {
    if (!p) return;
    p->lock_space_active = false;
}

static inline Tb321fuLockKbdDecision tb_lock_kbd_evaluate(
    Tb321fuLockKbdPolicy *p,
    bool screen_locked,
    bool has_external_keyboard,
    bool ua_currently_enabled)
{
    Tb321fuLockKbdDecision d = { false, false, false, false, ua_currently_enabled, "steady" };
    if (!p) return d;

    if (screen_locked) {
        if (has_external_keyboard) {
            if (p->lock_space_active) {
                p->lock_space_active = false;
                d.leave_lock_space = true;
            }
            d.hide_liquid_panel = true;
            d.reason = "locked-external-kbd";
            return d;
        }
        p->lock_space_active = true;
        d.enter_lock_space = true;
        d.show_liquid_panel = true;
        d.reason = "locked-show-liquid";
        return d;
    }

    // Unlocked Aqua desktop: exit Lock Screen SkyLight space immediately and hide lock panel.
    if (p->lock_space_active) {
        p->lock_space_active = false;
        d.leave_lock_space = true;
        d.hide_liquid_panel = true;
        d.reason = "unlocked-leave-lock-space";
        return d;
    }

    if (has_external_keyboard) {
        d.hide_liquid_panel = true;
        d.reason = "unlocked-external-kbd";
    }
    return d;
}

// Convert Apple virtual key code (Carbon/CGKeyCode) to USB HID Usage Page 0x07 Keyboard Usage.
// Returns 0 for unknown/unmapped keycodes.
static inline uint32_t tb_mac_keycode_to_hid_usage(uint16_t mac_keycode) {
    switch (mac_keycode) {
        case 0:   return 0x04u; // a
        case 11:  return 0x05u; // b
        case 8:   return 0x06u; // c
        case 2:   return 0x07u; // d
        case 14:  return 0x08u; // e
        case 3:   return 0x09u; // f
        case 5:   return 0x0au; // g
        case 4:   return 0x0bu; // h
        case 34:  return 0x0cu; // i
        case 38:  return 0x0du; // j
        case 40:  return 0x0eu; // k
        case 37:  return 0x0fu; // l
        case 46:  return 0x10u; // m
        case 45:  return 0x11u; // n
        case 31:  return 0x12u; // o
        case 35:  return 0x13u; // p
        case 12:  return 0x14u; // q
        case 15:  return 0x15u; // r
        case 1:   return 0x16u; // s
        case 17:  return 0x17u; // t
        case 32:  return 0x18u; // u
        case 9:   return 0x19u; // v
        case 13:  return 0x1au; // w
        case 7:   return 0x1bu; // x
        case 16:  return 0x1cu; // y
        case 6:   return 0x1du; // z
        case 18:  return 0x1eu; // 1
        case 19:  return 0x1fu; // 2
        case 20:  return 0x20u; // 3
        case 21:  return 0x21u; // 4
        case 23:  return 0x22u; // 5
        case 22:  return 0x23u; // 6
        case 26:  return 0x24u; // 7
        case 28:  return 0x25u; // 8
        case 25:  return 0x26u; // 9
        case 29:  return 0x27u; // 0
        case 36:  return 0x28u; // Return
        case 53:  return 0x29u; // Escape
        case 51:  return 0x2au; // Backspace / Delete
        case 48:  return 0x2bu; // Tab
        case 49:  return 0x2cu; // Space
        case 27:  return 0x2du; // -
        case 24:  return 0x2eu; // =
        case 33:  return 0x2fu; // [
        case 30:  return 0x30u; // ]
        case 42:  return 0x31u; // backslash
        case 41:  return 0x33u; // ;
        case 39:  return 0x34u; // '
        case 50:  return 0x35u; // `
        case 43:  return 0x36u; // ,
        case 47:  return 0x37u; // .
        case 44:  return 0x38u; // /
        case 57:  return 0x39u; // Caps Lock
        case 124: return 0x4fu; // Right Arrow
        case 123: return 0x50u; // Left Arrow
        case 125: return 0x51u; // Down Arrow
        case 126: return 0x52u; // Up Arrow
        case 59:  return 0xe0u; // Left Control
        case 56:  return 0xe1u; // Left Shift
        case 58:  return 0xe2u; // Left Option
        case 55:  return 0xe3u; // Left Command
        case 60:  return 0xe5u; // Right Shift
        case 54:  return 0xe7u; // Right Command
        default:  return 0u;
    }
}

// Convert Apple CGEventFlags modifier mask to USB HID Boot Keyboard modifier byte:
// bit 0 = Left Ctrl, bit 1 = Left Shift, bit 2 = Left Alt/Opt, bit 3 = Left GUI/Cmd.
static inline uint8_t tb_mac_flags_to_hid_modifiers(uint64_t cg_flags) {
    uint8_t mod = 0u;
    if (cg_flags & 0x00040000ULL) mod |= 0x01u; // kCGEventFlagMaskControl
    if (cg_flags & 0x00020000ULL) mod |= 0x02u; // kCGEventFlagMaskShift
    if (cg_flags & 0x00080000ULL) mod |= 0x04u; // kCGEventFlagMaskAlternate
    if (cg_flags & 0x00100000ULL) mod |= 0x08u; // kCGEventFlagMaskCommand
    return mod;
}

#ifdef __cplusplus
}
#endif

#endif // TB321FU_LOCK_KBD_POLICY_H
