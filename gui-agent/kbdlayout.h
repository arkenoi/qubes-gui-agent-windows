/*
 * kbdlayout - the guest follows dom0's keyboard layout.
 *
 * Keys arrive from dom0 as physical positions (SynthesizeKeycode sends scancodes), so the character a key makes is
 * decided by the GUEST's active layout. Dom0 publishes its layout in this qube's qubesdb as /keyboard-layout
 * ("layout+variant+options", each list comma-separated: "us++compose:rwin", "us,ru++grp:alt_shift_toggle"; measured on
 * win11r-sct4 2026-12-13: "us++compose:rwin"), the same key the Linux agent's qubes-keymap.sh applies with setxkbmap.
 * This module watches it, maps each layout/variant to a Windows keyboard layout id, loads those layouts and activates
 * the first. The value is dom0's SELECTED layout, one group: qvm_start_daemon's XWatcher writes
 * languages[lockedGroup]+variants[lockedGroup]+options on every switch, and qvm-prefs refuses a list ("Invalid keyboard
 * layout provided", measured 2026-12-13 for "us,ru++"). So a switch in dom0 arrives as a NEW VALUE, and the XKB group
 * in a key event's state (bits 13-14) is not consulted: it indexes dom0's own list, not this one - with dom0 on the
 * second of "us,ru" the value is "ru++" and the keys carry group 1.
 *
 * The map (kbdlayout-map.h) is GENERATED from xkeyboard-config and the Windows layouts' own tables
 * (tools/kbdmap/gen-kbdlayout-map.py): exact, AltGr extras differing, symbol keys differing, or up to 8 letter keys
 * differing - the keys are logged on apply. A variant further from every Windows layout is logged and left alone;
 * those need generated Windows layouts (owner 2026-12-14: «map them all»). XKB options (compose,
 * the group-switch key) have no Windows counterpart and are logged once per value.
 */
#pragma once
#include <windows.h>

// Start the qubesdb watch thread (idempotent; safe to call at every vchan connect).
void KbdLayoutInit(void);

// Called for every key press from dom0, before it is injected. Delivers a switch that has not reached a window yet (no
// window was in front when the value arrived - the boot case - or the one in front refused it) to the window in front
// now. Cheap when nothing is pending.
void KbdLayoutOnKeyPress(void);
