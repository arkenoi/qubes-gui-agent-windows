/*
 * The Qubes OS Project, http://www.qubes-os.org
 *
 * Copyright (c) Invisible Things Lab
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
 *
 */

#pragma once
#include <windef.h>

// Rolling quiet-period before a dom0-requested resolution is applied. 500 ms fired
// mid-drag on every hesitation, so a window drag produced a stream of mode changes -
// each one display-topology churn implicated in the guest livelock (FINDINGS
// 2026-08-05). 1200 ms keeps single deliberate resizes responsive while riding out
// drag hesitations.
#define RESOLUTION_CHANGE_TIMEOUT 1200

// 'source' tags where the request originated (dom0, xconf, lastapplied,
// seamless-force) for the RESREQ/RESSNAP/RESAPPLIED instrumentation log lines.
// src=dom0 requests are exact-follow: the requested size is applied verbatim or
// not at all (never snapped), obtaining the mode from the Qubes IDD if needed.
// Attach the Qubes IddCx monitor and make it the SOLE active display, persisting the
// topology. Must run in the INTERACTIVE session (session 0 gets ERROR_ACCESS_DENIED).
// No-op returning ERROR_SUCCESS when no IDD is present (Basic Display Adapter guests).
// Returns ERROR_INVALID_STATE if readback shows the IDD is not solo-primary.
ULONG EnsureQubesIddSolo(void);
// Same, retrying while the IddCx monitor is still arriving (ERROR_NOT_READY). Use at startup.
ULONG EnsureQubesIddSoloWaiting(IN DWORD timeoutMs);
// Ask for a debounced solo re-assert, off the caller's thread. Call on WM_DISPLAYCHANGE: a
// display attached after the agent started (the IddCx monitor during install) otherwise stays
// attached until the next reboot, and Windows places windows where dom0 cannot see them.
void ResolutionRequestIddSoloReassert(void);

// TRUE when the currently applied desktop size was requested by dom0 (the user sizing or
// maximizing the qube's window) rather than by the guest itself. See the non-seamless guard.
extern BOOL g_ResolutionFromDom0;

DWORD RequestResolutionChange(IN LONG width, IN LONG height, IN const WCHAR* source);
ULONG SetVideoMode(IN ULONG width, IN ULONG height, IN const WCHAR* source);
// qubes.SetMonitorLayout signalled (guest/set-monitor-layout.ps1): re-apply the desktop from dom0's layout.
void ResolutionMonitorLayoutChanged(void);
// A window of w x h covers the guest desktop or one of dom0's monitors (>= pct% of each side).
BOOL ResolutionCoversMonitor(IN LONG w, IN LONG h, IN ULONG pct);
BOOL ResolutionIsMonitorSize(IN LONG w, IN LONG h);

// Re-read the actual current display mode and adopt it into g_ScreenWidth/Height if the
// belief drifted (out-of-band mode reversion - see RESDRIFT). Safe from the display-change
// listener and the main loop; no display request is ever made.
void ResolutionAdoptCurrent(void);
// TRUE while an exact-obtain (replug+apply) is in flight on the resolution thread;
// the recovery path must not tell the daemon about transitional geometries then.
BOOL ResolutionExactObtainInFlight(void);
// FALSE while a non-target geometry must not be announced to the daemon
// (exact-obtain in flight OR settle window open).
BOOL ResolutionShouldAnnounceGeometry(IN ULONG width, IN ULONG height);
// Recovery path records desktop-transit sizes here; they become echo suspects.
void ResolutionNoteTransitSize(IN ULONG width, IN ULONG height);
// M6 one-shot: publish the computed IDD mode set (target + recent sizes + fallback),
// live on the next obtain. Non-fatal on failure.
void ResolutionPublishBootModeSet(void);
// M6: seamless mode changed (the set carries the host size only while seamless is
// active) - rewrite the registry set if it differs from the last written one.
// Registry only, NO reload (no blink); called from SetSeamlessMode after it commits the mode.
void ResolutionRecomputeIddModeSet(void);
void InitVideoModes();
// M0BLINK instrumentation: GetTickCount64 stamp of the current novel-size
// obtain's start (set before the registry write in SetVideoModeExact).
// The A6ACKREPAINT site (vchan-handlers.c) InterlockedExchange64s it to 0 and
// logs "M0BLINK repaint-sent ... sinceobtain=" when nonzero.
extern volatile LONG64 g_M0BlinkObtainStart;

// M0BLINK: same stamp, consumed by the FIRST (optimistic, post-dump) repaint in
// main.c instead of by the ack-gated one. Two variables, not one, because both
// repaints happen and each must get exactly one line per obtain - the ack-gated
// A6ACKREPAINT is NOT the moment the user sees pixels, it is one vchan round
// trip later, and reporting only it overstates the blink.
extern volatile LONG64 g_M0BlinkFirstPaintStart;

// M0BLINK: non-consuming read of the obtain-start stamp, for the intermediate
// phase markers on the applied->repaint tail (capture.c). 0 = no obtain in
// flight, marker stays silent.
LONG64 ResolutionM0BlinkObtainStart(void);

// WAS THE MODE WE JUST GAVE UP ON THE ONE THAT TURNED UP? When SetVideoModeExact's wait expires it
// returns having applied NOTHING - and the mode can still go live afterwards, because giving up
// cancels nothing. The desktop duplication then sees the geometry change and, until 2026-10-08,
// reported it as the trigger of the OPEN P2 (win11-24H2 resolution-change capture freeze). That
// attribution points maintainers at someone else's defect for an event we caused ourselves; Jev:
// misattribution_is_a_real_harm 0.86. TRUE when a wait for exactly these dimensions expired within
// the last few seconds; *agoMs, when given, gets how long ago.
// This says nothing about WHY the wait expired - that is unresolved (Jev: root_cause
// insufficient-evidence 0.70, chain_established 0.24) - only that WE were the ones waiting.
BOOL ResolutionWaitExpiredFor(IN ULONG width, IN ULONG height, OUT ULONGLONG* agoMs);
