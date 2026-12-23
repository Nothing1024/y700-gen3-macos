// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU (SM8650P / kirby) Single-DWC3 Dual Type-C Concurrent Arbitration State Machine.
//
// Hardware topology (verified against TB321FU dtbo_36.dts & live.dts):
//   - Single shared USB controller: dwc3@0a600000 (Apps SMMU CB4 0x15084000, SID 0x40, SPI 133)
//   - Port select mux GPIO: TLMM GPIO 29 (usb3phy_portselect_gpio; 0 = Port A, 1 = Port B)
//   - Shared QUP I2C bus qupv3_se6_i2c@00a98000 (qcom,shared):
//       * redriver_ps5169@30 (SS USB3/DP redriver)
//       * fsa4480@43         (Port A DP AUX / SBU switch, wired to sde_dp)
//       * fsa4480_sub@42     (Port B switch)
//
// Non-negotiable concurrency invariants:
//   1. When Port A holds active Data (Host/Device) or DP Alt-Mode, plugging, re-negotiating,
//      or unplugging a PD charger (POWER_ONLY) on Port B MUST NOT toggle GPIO 29, touch
//      ps5169@30, or reset dwc3@0a600000.
//   2. Symmetrically, when Port B holds active Data, a PD charger on Port A stays strictly
//      PD-only without disturbing Port B.
//   3. Only Port A is wired to sde_dp@0af54000 via fsa4480@43; DP Alt-Mode on Port B is
//      never granted on the mux.
//   4. Ownership handoff of GPIO 29 only occurs once the active owner detaches (NONE or
//      POWER_ONLY) and the controller is quiesced.
//
// Zero kernel dependencies: compiles identically in XNU kernel and host ASan+UBSan tests.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace tb_dualc {

enum PortId : uint32_t {
    PORT_A = 0u, // Primary Type-C (DP Alt-Mode capable via fsa4480@43)
    PORT_B = 1u, // Secondary Type-C (USB data + PD charging via fsa4480_sub@42)
};

enum PortRole : uint32_t {
    ROLE_NONE        = 0u,
    ROLE_POWER_ONLY  = 1u, // PD/BC1.2 charger only (no USB data / no DP)
    ROLE_DATA_DEVICE = 2u, // Connected to Mac/PC host (CDC-NCM / XDCI peripheral)
    ROLE_DATA_HOST   = 3u, // External USB hub / drive / HID (xHCI host)
    ROLE_DP_ALTMODE  = 4u, // DisplayPort Alt-Mode only (4-lane)
    ROLE_DP_PLUS_USB = 5u, // DisplayPort Alt-Mode + USB3/USB2 hub (2-lane DP + USB)
};

enum UsbControllerMode : uint32_t {
    CTRL_DEVICE = 0u, // AppleUSBXDCI (CDC-NCM / dev-diagd)
    CTRL_HOST   = 1u, // AppleUSBXHCI (usb-mode=host)
};

enum ActionKind : uint32_t {
    ACT_NONE            = 0u, // Preserve live mux/controller untouched
    ACT_UPDATE_PD_ONLY  = 1u, // Charger state changed on non-owner port; ZERO mux/DWC3 impact
    ACT_SWITCH_MUX_PORT = 2u, // Quiesced handoff: toggle GPIO 29 to new owner port
    ACT_ACTIVATE_DP     = 3u, // Enable Port A DP Alt-Mode path (fsa4480@43 + sde_dp)
    ACT_DEACTIVATE_DP   = 4u, // Quiesce & tear down DP Alt-Mode on Port A detach
    ACT_REJECT_PORTB_DP = 5u, // Port B cannot drive sde_dp; downgraded safely
};

struct StepResult {
    ActionKind action;
    uint32_t   targetPort;
    uint32_t   gpio29Level;   // 0 = Port A, 1 = Port B
    bool       resetDwc3;
    bool       dpAllowed;
    bool       preservedActiveSession;
};

struct ArbiterState {
    uint32_t          ownerPort;                 // PORT_A or PORT_B currently wired to DWC3
    uint32_t          gpio29Level;               // Physical mux state (0 = Port A, 1 = Port B)
    PortRole          role[2];                   // Current negotiated role per port
    UsbControllerMode ctrlMode;                  // Requested DWC3 controller mode
    bool              dpActive;                  // True iff Port A DP Alt-Mode is active
    bool              controllerQuiesced;        // True when DWC3 is halted / safe for role switch
    uint32_t          gpio29Toggles;             // Telemetry: number of GPIO 29 switches
    uint32_t          dwc3Resets;                // Telemetry: number of controller resets
    uint32_t          concurrentChargePreserved; // Telemetry: charger events that preserved live Data/DP
    uint32_t          dpRejections;              // Telemetry: Port B DP requests safely downgraded
};

static inline bool roleNeedsMux(PortRole r) {
    return r == ROLE_DATA_DEVICE || r == ROLE_DATA_HOST ||
           r == ROLE_DP_ALTMODE  || r == ROLE_DP_PLUS_USB;
}

static inline bool roleHasDp(PortRole r) {
    return r == ROLE_DP_ALTMODE || r == ROLE_DP_PLUS_USB;
}

static inline void init(ArbiterState &st, uint32_t bootGpio29Level, UsbControllerMode mode) {
    st.ownerPort = (bootGpio29Level != 0u) ? PORT_B : PORT_A;
    st.gpio29Level = st.ownerPort;
    st.role[PORT_A] = ROLE_NONE;
    st.role[PORT_B] = ROLE_NONE;
    st.ctrlMode = mode;
    st.dpActive = false;
    st.controllerQuiesced = true;
    st.gpio29Toggles = 0u;
    st.dwc3Resets = 0u;
    st.concurrentChargePreserved = 0u;
    st.dpRejections = 0u;
}

// Feed a port role change event (from UCSI / PMIC GLINK / control sysctl) into the arbiter.
static inline StepResult onPortEvent(ArbiterState &st, uint32_t port, PortRole incoming) {
    StepResult res{};
    res.action = ACT_NONE;
    res.targetPort = st.ownerPort;
    res.gpio29Level = st.gpio29Level;
    res.resetDwc3 = false;
    res.dpAllowed = st.dpActive;
    res.preservedActiveSession = false;

    if (port > PORT_B) {
        return res;
    }

    const uint32_t other = (port == PORT_A) ? PORT_B : PORT_A;
    const PortRole prevSelf = st.role[port];
    const PortRole otherRole = st.role[other];

    // Hardware invariant 3: Only Port A has fsa4480@43 wired to sde_dp.
    PortRole effective = incoming;
    if (port == PORT_B && roleHasDp(incoming)) {
        st.dpRejections++;
        effective = (incoming == ROLE_DP_PLUS_USB) ? ROLE_DATA_HOST : ROLE_POWER_ONLY;
        res.action = ACT_REJECT_PORTB_DP;
    }

    // Hardware invariants 1 & 2: PD charger plug/re-negotiate/unplug on the non-owner port
    // while the owner port holds active Data or DP MUST NEVER disturb GPIO 29 or DWC3.
    if (port != st.ownerPort && roleNeedsMux(otherRole) && !roleNeedsMux(effective)) {
        st.role[port] = effective;
        st.concurrentChargePreserved++;
        res.action = (res.action == ACT_REJECT_PORTB_DP) ? ACT_REJECT_PORTB_DP : ACT_UPDATE_PD_ONLY;
        res.targetPort = st.ownerPort;
        res.gpio29Level = st.gpio29Level;
        res.resetDwc3 = false;
        res.dpAllowed = st.dpActive;
        res.preservedActiveSession = true;
        return res;
    }

    // If the non-owner port asks for Data while the owner port is actively using Data or DP,
    // keep the active owner uninterrupted (no mid-session mux theft!) and record pending role.
    if (port != st.ownerPort && roleNeedsMux(otherRole) && roleNeedsMux(effective)) {
        st.role[port] = effective;
        st.concurrentChargePreserved++;
        res.action = (res.action == ACT_REJECT_PORTB_DP) ? ACT_REJECT_PORTB_DP : ACT_NONE;
        res.targetPort = st.ownerPort;
        res.gpio29Level = st.gpio29Level;
        res.resetDwc3 = false;
        res.dpAllowed = st.dpActive;
        res.preservedActiveSession = true;
        return res;
    }

    // Commit role update for this port.
    st.role[port] = effective;

    // Case A: Event on current owner port.
    if (port == st.ownerPort) {
        const bool wasDp = roleHasDp(prevSelf);
        const bool nowDp = roleHasDp(effective);

        if (wasDp && !nowDp) {
            st.dpActive = false;
            res.action = ACT_DEACTIVATE_DP;
            res.dpAllowed = false;
        } else if (!wasDp && nowDp && port == PORT_A) {
            st.dpActive = true;
            st.controllerQuiesced = false;
            res.action = ACT_ACTIVATE_DP;
            res.dpAllowed = true;
        }

        if (roleNeedsMux(effective)) {
            st.controllerQuiesced = false;
            return res;
        }

        // Current owner released the mux (NONE or POWER_ONLY).
        st.controllerQuiesced = true;
        // If the OTHER port was waiting with an active Data/DP role, perform a clean handoff.
        if (roleNeedsMux(otherRole)) {
            st.ownerPort = other;
            st.gpio29Level = other;
            st.gpio29Toggles++;
            st.dwc3Resets++;
            st.dpActive = (other == PORT_A && roleHasDp(otherRole));
            st.controllerQuiesced = false;
            res.action = ACT_SWITCH_MUX_PORT;
            res.targetPort = other;
            res.gpio29Level = st.gpio29Level;
            res.resetDwc3 = true;
            res.dpAllowed = st.dpActive;
            return res;
        }
        return res;
    }

    // Case B: Event on non-owner port while owner port is idle (NONE or POWER_ONLY).
    if (roleNeedsMux(effective)) {
        st.ownerPort = port;
        if (st.gpio29Level != port) {
            st.gpio29Level = port;
            st.gpio29Toggles++;
        }
        st.dwc3Resets++;
        st.dpActive = (port == PORT_A && roleHasDp(effective));
        st.controllerQuiesced = false;
        res.action = ACT_SWITCH_MUX_PORT;
        res.targetPort = port;
        res.gpio29Level = st.gpio29Level;
        res.resetDwc3 = true;
        res.dpAllowed = st.dpActive;
        return res;
    }

    // Idle charger update on non-owner port while owner is also idle.
    res.action = (res.action == ACT_REJECT_PORTB_DP) ? ACT_REJECT_PORTB_DP : ACT_UPDATE_PD_ONLY;
    return res;
}

// Request switching between USB Device (CDC-NCM) and USB Host (xHCI) controller mode.
// Only permitted when DWC3 is quiesced (or force=true during boot init).
static inline bool requestControllerMode(ArbiterState &st, UsbControllerMode want, bool force) {
    if (st.ctrlMode == want) return true;
    if (!force && !st.controllerQuiesced) return false;
    st.ctrlMode = want;
    st.dwc3Resets++;
    return true;
}

static inline const char *roleName(PortRole r) {
    switch (r) {
    case ROLE_NONE:        return "none";
    case ROLE_POWER_ONLY:  return "pd";
    case ROLE_DATA_DEVICE: return "device";
    case ROLE_DATA_HOST:   return "host";
    case ROLE_DP_ALTMODE:  return "dp";
    case ROLE_DP_PLUS_USB: return "dp+usb";
    default:               return "unknown";
    }
}

} // namespace tb_dualc
