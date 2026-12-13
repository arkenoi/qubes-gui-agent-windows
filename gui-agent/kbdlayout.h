/*
 * kbdlayout - the guest follows dom0's keyboard layout.
 *
 * Keys arrive from dom0 as physical positions (SynthesizeKeycode sends scancodes), so the character a key makes is
 * decided by the GUEST's active layout. Dom0 publishes its layout in this qube's qubesdb as /keyboard-layout
 * ("layout+variant+options", each list comma-separated: "us++compose:rwin", "us,ru++grp:alt_shift_toggle"; measured on
 * win11r-sct4 2026-12-13: "us++compose:rwin"), the same key the Linux agent's qubes-keymap.sh applies with setxkbmap.
 * This module watches it, maps each layout/variant to a Windows keyboard layout id, loads those layouts and activates
 * the one of the XKB group dom0 is in: the group rides in bits 13-14 of every key event's state (the daemon copies the
 * X event's state, xside.c), so a layout switch in dom0 reaches the guest with the next key.
 *
 * A layout or variant with no Windows equivalent is logged and left alone - never approximated. XKB options (compose,
 * the group-switch key) have no Windows counterpart and are logged once per value.
 */
#pragma once
#include <windows.h>

// Start the qubesdb watch thread (idempotent; safe to call at every vchan connect).
void KbdLayoutInit(void);

// Called for every key event from dom0 with the XKB group from its state ((state >> 13) & 3). Activates that group's
// layout when the group differs from the one last activated. Cheap when nothing changed.
void KbdLayoutFollowGroup(unsigned group);
