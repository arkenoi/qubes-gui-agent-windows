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

#include <list.h>

extern BOOL g_UseDirtyBits;
extern BOOL g_SeamlessMode;
// dom0's window-0 position as last reported by the daemon (MSG_CONFIGURE);
// echoed back in our own w0 configures so the daemon never repositions.
extern LONG g_ScreenWinX;
extern LONG g_ScreenWinY;
extern DWORD g_ScreenHeight;
extern DWORD g_ScreenWidth;
extern BOOL g_LocalScreenDestroyed;
extern DWORD g_HostScreenWidth;
extern DWORD g_HostScreenHeight;
extern BOOL g_VchanClientConnected;
extern BOOL g_StagingGrant;
extern BOOL g_NoScreenGrant;
// Input messages RECEIVED from dom0 (vchan-handlers.c). Reported by QGAINPUT so the
// dom0 -> vchan -> agent hop can be proven with a single keystroke instead of argued.
extern volatile LONG g_InKeypress, g_InButton, g_InMotion, g_InFocus;
// TRUE while the desktop grant must stay suppressed: P2 is armed AND the desktop monitor is not
// plugged (we are seamless and not on our way out of it). Callers use this, never g_NoScreenGrant
// directly - the flag is the policy, this is the policy applied to the current mode.
BOOL NoScreenGrantActive(void);
extern HWND g_DesktopWindow;

/* THE WINDOW dom0 LAST SAID WAS FOCUSED, written by HandleFocus as dom0's decisions arrive and read
 * by the hidden-Start dismissal, which hands activation back to it. NULL means dom0 has not named
 * one in this session, or named the desktop (window 0). It is a record of dom0's choice: the agent
 * does not pick a window to focus on dom0's behalf (owner: "i do not want it to intercept focus").
 * Written on the vchan thread, read on the window-tracking thread, so interlocked at both ends -
 * and the handle may have DIED between the two, which the reader must check. */
extern HWND volatile g_Dom0FocusWindow;

/* Is a third-party Start replacement running in the console session? Tri-state, latched, refreshed
 * on the tracking pass - the input path reads it and never enumerates. KNOWN=false means we could
 * not look, and the menu key is then FORWARDED: a silently dead key on the user's own menu is worse
 * than a suppressed surface holding focus, which is reported. See QgaMenuKeyPolicy. */
BOOL StartReplacementKnown(void);
BOOL StartReplacementPresent(void);

/* TRUE when a Start or Search host holds the foreground; *fgPid is the foreground window's process (0 if none). */
BOOL StartOrSearchHoldsForeground(OUT DWORD* fgPid);

/* Posts the taskbar's Start command (SC_TASKLIST to Shell_TrayWnd), which toggles Start, only while a Start or Search host
 * holds the foreground and no Start replacement is known present (it may own that command). TRUE when posted; the outputs
 * say which condition refused it. */
BOOL PostStartToggle(OUT BOOL* startHolds, OUT BOOL* replacement, OUT HWND* tray);

/* dom0's close on the search view Start turns into posts that toggle, which turns the view back into Start, and arms the close
 * for the search window: FALSE while a close armed within the deferred map's ceiling is under way. DisarmSearchClose undoes an
 * arm whose toggle was not posted. The card measurement calls SearchCloseStartMeasured when a Start card resolves: within the
 * ceiling of the arm, that Start is the one the toggle brought back, and a second toggle closes both. */
BOOL ArmSearchClose(IN HWND search);
void DisarmSearchClose(IN HWND search);
void SearchCloseStartMeasured(IN HWND start);
extern volatile BOOL g_OnSecureDesktop;
// Window currently being dragged with a held mouse button (input path); NULL when none.
// Suppresses per-window PrintWindow recapture for that window - see its definition.
extern volatile HWND g_InputDragWindow;
// Tick of the last input event for the latched window; the pump sweep disarms a latch that
// has seen no input for INPUT_DRAG_STUCK_MS (a lost Button1 release must not freeze a
// window's announces and content indefinitely).
extern DWORD g_InputDragLastEventTick;
// Translation origin FROZEN at the Button1 press that armed the latch (drag-wobble
// fix; see the definitions in main.c). Valid only while g_InputDragWindow is set and
// the press found the window tracked.
extern int g_InputDragOriginX;
extern int g_InputDragOriginY;
extern BOOL g_InputDragOriginValid;
// Live-feedback drag servo (D1, second iteration; mechanism comment at g_DragAnnounces
// in main.c): grab offset captured at the Button1 press, plus the timestamped ring of
// position announces sent for the latched window from which the input path reconstructs
// dom0's applied origin. Pump-thread-only, like the frozen-origin state above.
extern int g_DragLastRelX;
extern int g_DragLastRelY;
extern int g_DragLastInjectedX;
extern int g_DragLastInjectedY;
extern int g_InputDragGrabX;
extern int g_InputDragGrabY;
void DragAnnounceReset(IN int x, IN int y);
void DragAnnounceClear(void);
void DragAnnounceRecord(IN int x, IN int y);
BOOL DragAnnounceMoved(void);
// Newest announce dom0 has certainly applied (see main.c): the exact-origin drag mode.
BOOL DragAnnounceAppliedOrigin(IN DWORD adoptMs, OUT int* x, OUT int* y);

BOOL DragAnnounceOriginAt(IN DWORD atTick, OUT int* x, OUT int* y);
extern char g_DomainName[256];
extern USHORT g_GuiDomainId;
extern CRITICAL_SECTION g_csWatchedWindows;
// The watched-window list itself. Walk it ONLY under g_csWatchedWindows: RemoveWindow free()s
// entries from the tracking thread.
extern LIST_ENTRY g_WatchedWindowsList;

// Why a window is, or is not, eligible for its own per-window capture. This is the ROUTER's own
// answer: PwWindowEligible derives its BOOL from PwWindowClassify, so the provenance ledger and
// the routing decision cannot disagree. Re-implementing the same style tests beside the router is
// how a ledger silently drifts from the thing it claims to describe.
// Stage-1 provenance ledger: emit one line for a window. Defined in main.c; declared here because
// RemoveWindow (main.c, earlier in the file) emits before teardown.
struct _WINDOW_DATA;
void PwLedgerEmit(IN const struct _WINDOW_DATA* entry, IN const WCHAR* reason);
extern volatile LONG64 g_PwLedgerEngineDamage;   // engine deliveries, all windows
// C8: control logic that currently runs on the capture tick. A zero is the useful answer - it
// means stage 4 need not re-home that item before the capture can be deleted.
// Main-loop liveness tick (main.c). Read by the capture wedge to tell a BLOCKED main loop
// from a merely slow one; see CAPTURE_READY_WEDGE_MS in capture.h.
extern volatile LONG64 g_MainLoopTick;

extern volatile LONG64 g_C8DrainVchanInput;
extern volatile LONG64 g_C8WorkAreaApplied;
extern volatile LONG64 g_C8InputDesktop;
extern volatile LONG64 g_C8NonSeamlessDone;
extern volatile LONG64 g_C8MapHoldRelease;

typedef enum _PW_WINDOW_CLASS {
    PWC_ELIGIBLE = 0,   // has a usable redirection surface: gets its own buffer
    PWC_OR,             // override-redirect: menus, tooltips, bubbles, splash overlays
    PWC_NRB,            // WS_EX_NOREDIRECTIONBITMAP: DirectComposition-only, no GDI surface
    PWC_ULW,            // layered, UpdateLayeredWindow style (GetLayeredWindowAttributes fails)
    PWC_COLORKEY        // layered with LWA_COLORKEY
} PW_WINDOW_CLASS;

typedef struct _WINDOW_DATA
{
    HWND Handle;
    DWORD Style;
    DWORD ExStyle;
    BOOL IsIconic;
    BOOL IsVisible;
    BOOL DeletePending;
    WCHAR Caption[256];
    WCHAR Class[256];

    // These coords are a minimal bounding rectangle for the visible portion of the window.
    // This may be different than the real RECT of the window.
    int X;
    int Y;
    DWORD Width;
    DWORD Height;

    // Insets already SUBTRACTED from the raw rect above (toastcrop.c): X/Y/Width/Height
    // stay the single geometry source of truth and hold post-crop values, these record by
    // how much, for the consumers that must reconstruct the raw rect (HandleConfigure) or
    // re-apply the same crop to a freshly sampled one (the frame-loop refresh). All zero
    // means the window is uncropped, which is every window but a shell toast banner.
    int CropLeft;
    int CropTop;
    int CropRight;
    int CropBottom;

    // Crop-before-show: a toast/menu is CREATE'd and buffer-attached immediately, but its MAP is
    // HELD until its shadow-crop resolves, so it appears already cropped instead of flashing
    // uncropped for a frame and then tightening. UpdateWindowData maps it once CropReadyForMap()
    // OR CROP_BEFORE_SHOW_TIMEOUT_MS elapses (the timeout means it can never stay hidden - unlike
    // the reverted reject-in-ShouldAcceptWindow attempt). MapDeferSince is GetTickCount64 at defer.
    BOOL MapDeferred;
    ULONGLONG MapDeferSince;
    // Rest-zero S4 (DirectRequired guests): the ONE deadline armed for this held window - its crop ceiling, then the
    // declaration of a window that never got a frame; MAXULONGLONG = nothing more is armed for it (see MapDeferWakeSweep).
    ULONGLONG MapDeferDue;
    // The TOAST HOLD (toasthold.c, docs/ADR-toasts.md 10) owns this window's map right now: held for its verdict,
    // suppressed (forwarded to dom0) or pre-empted. Such a window is NOT re-checked by MapDeferWakeSweep's tick - the
    // hold wakes it through its own events and deadlines - and no map site may map it (ToastBannerWithheld). Set and
    // cleared by ToastHeldByBridge on every evaluation.
    BOOL ToastHoldOwned;
    // The toast hold UNMAPPED this window after it had been mapped (a banner whose content changed in place, or a pre-empted
    // one). dom0 released its mapping of the per-window buffer on that MSG_UNMAP (gui-daemon xside.c: MSG_UNMAP ->
    // release_mapped_mfns), so the re-map must re-announce the buffer first, as ToggleMap does, or the banner comes back with
    // no image. Set at that unmap, cleared when the buffer is re-announced.
    BOOL ToastHoldUnmapped;
    // Windows 11's search view while Start covers it (main.c SearchViewCoveredByStart): the broker frame id it held when
    // Start mapped over it and it was unmapped; 0 when not covered. ToastHoldUnmapped is set with it, for the re-announce.
    UINT64 CoveredFrameId;
    // QGACOMPOSITECOPY said for this window (M4: a composite copy on a DirectRequired guest is an error, said once).
    BOOL PwCompositeLogged;

    // Position as of the frame currently being processed. Dirty rects come from a frame
    // captured BEFORE this frame's tracking update ran, so converting them to
    // window-relative coordinates with the freshly-updated X/Y mis-registers the damage by
    // however far the window moved in between - which dom0 renders as the content sliding
    // inside the frame while dragging. Snapshotted before TrackWindows(), used for damage.

    LIST_ENTRY ListEntry;

    BOOL IsOverrideRedirect;
    // Position in the guest's z-order, 0 = topmost. Recomputed per frame; used to clip damage
    // so a window never receives the pixels of a window stacked above it.
    int ZOrder;
    HWND ModalParent; // if nonzero, this window is modal in relation to window pointed by this field

    // Owner (GW_OWNER), not parent: every top-level window is parented to the desktop, but
    // compound-window chrome (Office 2013+ shadow strips, menus, tooltips) is OWNED by the
    // frame it decorates. Only sampled when the window is visible, which is all
    // ShouldAcceptWindow() needs: it rejects invisible windows before looking at this.
    HWND Owner;
    // Creator process. Win11 XAML windowed popups (Xaml_WindowedPopupClass "PopupHost":
    // teaching bubbles, WinUI menus/flyouts) carry no usable GW_OWNER link to the window
    // they belong to, so synthesis falls back to "topmost same-process window whose
    // granted buffer contains the popup" - which needs this. Sampled with Owner.
    DWORD ProcessId;

    // Uniform alpha of a layered window; 255 (opaque) for everything we cannot ask about.

    // Per-window capture state (perwindow.c). All zero while the window is on the
    // legacy screen-slice path; PwDumpSent is the "attached" flag.
    void* PwBuffer;        // page-aligned BGRA framebuffer granted to the gui domain
    ULONG PwPageCount;
    ULONG* PwGrantRefs;
    void* PwGrantHandle;   // sharedAddress from XcGnttabPermitForeignAccess2
    BOOL PwDumpSent;
    // Geometry the CURRENT buffer/dump was built for. The live Width/Height can move
    // ahead of it (tracking, dom0-initiated resize); any divergence triggers a rebuild
    // in UpdateWindowData, and remap re-announces THESE dims, never the live ones - a
    // dump claiming more pixels than the granted pages makes gui-daemon exit(1).
    ULONG PwWidth;
    ULONG PwHeight;
    // Screen position the CURRENT buffer was attached at (entry->X/Y at attach time). The
    // buffer is indexed window-relative to it, so this is what makes the old and new buffers
    // of a rebuild comparable IN SCREEN SPACE - which is what PwResizeWindow's content
    // carry-over needs to place the surviving pixels exactly instead of guessing an offset.
    int PwOriginX;
    int PwOriginY;

    // Last MSG_CONFIGURE sent for this window: byte-identical repeats are suppressed
    // (bursts of 4+ duplicates were measured during drags), and geometry the daemon
    // itself just dictated is recorded here so it is not echoed back at it.
    BOOL CfgSentValid;
    int LastCfgX;
    int LastCfgY;
    int LastCfgW;
    int LastCfgH;
    BOOL LastCfgOvr;

    // Rate limit for position-only announces (see SendWindowConfigureIfChanged): tick of the
    // last one sent, and the coordinates withheld by the limiter so the FINAL position is
    // always flushed when motion stops.
    DWORD CfgLastSentTick;
    BOOL  CfgPendingPos;
    int   CfgPendingX;
    int   CfgPendingY;

    // Daemon-driven geometry (HandleConfigure). During a dom0 title-bar drag the daemon
    // streams MSG_CONFIGURE at input rate; applying each one as its own async SetWindowPos
    // queued dozens of moves the guest window then played back over seconds (the window
    // applies them at frame cadence), and the frame path re-announced every lagging step -
    // dom0 replayed the whole trajectory after release (user-reproduced 2026-08-12, trace:
    // the same walk re-sent at ~10 Hz offset by the DWM border delta). Latest-wins instead:
    // the newest daemon geometry is stashed here and at most ONE async SetWindowPos is in
    // flight per window (ApplyPendingDaemonMove).
    BOOL  DaemonMovePending;   // a daemon-dictated geometry is waiting to be applied
    int   DaemonMoveX;         // latest daemon geometry, announce space
    int   DaemonMoveY;
    int   DaemonMoveW;
    int   DaemonMoveH;
    BOOL  DaemonMoveNoMove;    // position unchanged at receive time (SWP_NOMOVE)
    BOOL  DaemonMoveNoSize;    // size unchanged at receive time (SWP_NOSIZE)
    BOOL  DaemonPostedValid;   // an async SetWindowPos was posted and may still be in flight
    int   DaemonPostedX;       // its target, SetWindowPos (GetWindowRect) space
    int   DaemonPostedY;
    DWORD DaemonPostedTick;
    // ...whether that post moved and/or resized the window, the size it asked for, and the window's rect when it was made (all
    // GetWindowRect space). A RESIZE is in flight too (ADR-gui 2): an edge drag used to post one resize per configure, ungated.
    BOOL  DaemonPostedMoved;
    BOOL  DaemonPostedSized;
    int   DaemonPostedW;
    int   DaemonPostedH;
    RECT  DaemonPostedFrom;
    // Announce space (GetRealWindowRect: DWM extended frame bounds) minus SetWindowPos space
    // (GetWindowRect): the invisible-border delta, +7px for a themed Win11 window. The old
    // code passed daemon coords (announce space) straight to SetWindowPos, so every applied
    // move landed off by this delta, the frame path announced the shifted position, and the
    // daemon treated it as a real move - one guaranteed post-drop hop, and during a drag a
    // continuous fight with the dom0 WM. Cached per window; refreshed at most every 500 ms
    // (95492ed recomputed per configure - three DWM/display calls at input rate - and was
    // reverted for making the symptom worse).
    BOOL  DaemonOffValid;
    int   DaemonOffX;
    int   DaemonOffY;
    // ...and the SIZE delta, GetWindowRect size minus announce size (ADR-gui 2): the invisible borders a dictated size must be
    // given back, 14x7 on a themed Win11 frame. Without it every dom0 resize left the window that much smaller than dom0's
    // frame, the agent announced the smaller size and dom0's border stepped in by itself. 0 when the measurement is implausible.
    int   DaemonOffW;
    int   DaemonOffH;
    DWORD DaemonOffTick;
    // Tick of the last daemon MSG_CONFIGURE for this window (DriveTick), and of the last
    // one that had a predecessor within DAEMON_DRIVE_ACTIVE_MS (StreamTick - i.e. a dom0
    // WM drag arriving at input rate, vs a LONE placement configure when a window is first
    // mapped). While the STREAM is recent, the daemon is dictating this window's geometry:
    // position-only announces from the tracking/frame paths are withheld
    // (SendWindowConfigureIfChanged) - dom0 already knows where its own window is, and
    // echoing the guest's lagging position back is what made the dom0 window fight the WM
    // and replay the drag path. A lone configure must NOT suppress or hold anything: that
    // would delay a freshly-placed window's first paint by the whole hold window.
    DWORD DaemonDriveTick;
    DWORD DaemonStreamTick;
    // Damage for this window was withheld during a daemon drive (the announced origin is
    // the daemon's framebuffer read origin for slice-fed windows, and it is frozen while
    // announces are suppressed - sending damage against it would paint pixels from the
    // window's OLD screen region). Cleared by the one full-window settle repaint that
    // fires when the drive ends.
    BOOL  DaemonDamageHeld;
    // One full repaint owed to dom0 because the toast frame gate held this window's frames and dom0 is
    // still holding a frame from before the hold (toasthold.c, ADR-toasts 10). Paid only by region-aware
    // sends - ToastPayRepaintNow (UpdateWindowData's exit, and ToastDebtWakeSweep's retries inside the
    // hold bound) and the release in ProcessNewFrame, which repaints rgnVisible - never by the
    // drive-end settle's whole-window send. A full-window send would hand this window the pixels of
    // anything stacked above it, which is the bleed that corrupts a menu's host window on hover.
    BOOL  ToastRepaintOwed;
    /* When ToastRepaintOwed was recorded, so the payment below can state how long dom0 held the
     * PRE-HOLD frame. A slice-fed banner's repaint waits for the next capture frame, which on a
     * direct-capable guest at rest may never come (ADR-toasts 10), and that wait was unmeasured. */
    ULONGLONG ToastRepaintOwedAt;
    /* Whether any capture frame reached this window while that repaint was still owed. Without it an
     * unpaid debt cannot say WHY: no frame ever arrived (the at-rest case main.c records at the payment
     * site) and a frame that arrived while something else withheld the repaint look identical. */
    BOOL  ToastRepaintFrameSeen;
    /* One-shot latch for the overdue notice. The debt is retried on every tracking pass, so without
     * this the notice would repeat for as long as the window lives. */
    BOOL  ToastRepaintOverdueLogged;
    /* The guard in ToastPayRepaintNow that last declined this debt (a literal; NULL = none) and how many
     * declines it took, printed on the paid= and owed=overdue lines. A debt that waited seconds before it
     * was paid left no trace of what held it (findings/issues.md TOASTSWAPBLACKINDOM0). */
    const WCHAR* ToastRepaintWhy;
    ULONG ToastRepaintDeclines;
    /* What the frame gate kept from dom0 besides damage (ToastGateHoldsGeometry, main.c): configures withheld and
     * tracking passes whose buffer rebuild was withheld. Printed on the paid= line and reset there, so a swap the
     * shell reshaped under the gate is told from one it did not. */
    ULONG ToastGateCfgHeld;
    ULONG ToastGateRebuildHeld;

    // FROZEN ANCHOR (WM-managed shell surfaces, ShellManaged != none). dom0 owns this
    // window's PLACEMENT: the guest HWND is never moved (it must keep painting at its
    // natural anchor, which is the only place a DirectComposition shell surface renders),
    // and the agent stops announcing position so dom0 cannot be snapped back to the
    // anchor. Correctness rests on slice-fed surfaces being copied into a PER-WINDOW
    // buffer (PwSliceCopyAndDamage): what dom0 displays is position-independent, so the
    // card renders correctly wherever the user drags the frame. Input stays correct too -
    // HandleButton/HandleMotion translate dom0's window-RELATIVE coords against the
    // tracked anchor, which is where the surface really is.
    BOOL  DaemonOwnsPos;
    // Restart placement (P3, owner 2026-10-01): when the window was re-created in dom0 by a bulk enumeration (agent start,
    // seamless re-entry), the GetTickCount64() of that create; 0 = none pending. See HandleConfigure.
    ULONGLONG RestartPlacementTick;
    // GetTickCount64() of dom0's last restore-from-minimized request (HandleWindowFlags); 0 = none. A restore dom0
    // asked for is mapped by dom0 itself, so UpdateWindowData does not UNMAP+MAP it.
    ULONGLONG Dom0RestoreTick;

    // Card size the dom0 size-lock hint was last sent for (WM-managed shell surfaces only).
    // -1 = never sent; re-sent when the announced card size changes.
    int SizeLockW;
    int SizeLockH;

    // Size the dom0 WM settled on for this window while maximized (from the daemon's
    // MSG_CONFIGURE): its decorations eat into the screen, so it can display slightly
    // less than the guest work area. While maximized, the reported/granted geometry is
    // capped to this so the dump matches the dom0 window exactly (no cut-off band).
    BOOL DaemonMaxValid;
    DWORD DaemonMaxW;
    DWORD DaemonMaxH;

    // DOM0 DOES THE MAXIMIZE (docs/ADR-windows.md 18; owner, ADR 17: «let dom0 do the maximize if needed, it is none
    // of guest business»). A maximize made inside the guest - its own button, a title double-click, Win+Up - spans
    // every dom0 monitor, because the guest has one display the size of the whole dom0 screen (GitHub issue 9). It
    // is handed to dom0 instead: WasZoomed is the WS_MAXIMIZE state the last pass saw (seeded at AddWindow, so a
    // window adopted maximized is left as it is); Dom0Maximized is dom0's FULLSCREEN ack (the daemon's maximize
    // stand-in); Dom0MaxPending is a request sent whose answering configure has not arrived.
    BOOL WasZoomed;
    BOOL Dom0Maximized;
    BOOL Dom0MaxPending;

    // A popup-state flip re-creates the window in dom0 (UpdateWindowData): managed -> override-redirect always, and
    // override-redirect -> managed when the window also moves. RecreatePending: DESTROY went out and dom0 has no
    // window for this hwnd, so nothing may be sent for it. RecreateConfirmed: dom0's confirming MSG_DESTROY arrived
    // (HandleDestroy), so every message dom0 sent about the old window is behind us; the next tracking pass sends
    // CREATE (the flag, size and origin the flip recorded) and MAP.
    BOOL RecreatePending;
    BOOL RecreateConfirmed;

    // The origin this window's CREATE announced. dom0 holds it until its window manager moves the window and can send
    // it back (a refused configure is answered with the geometry dom0 holds), so it is no sample of dom0's placement.
    int CreateX;
    int CreateY;

    // Slice-fed per-window buffer: content is copied from the composited DDA screen
    // framebuffer (agent-side slice) instead of PrintWindow. Used for windows PrintWindow
    // cannot capture (ULW / WS_EX_NOREDIRECTIONBITMAP overlays). Content stays
    // window-relative, so dom0 renders it correctly wherever it places the window - unlike
    // the daemon-side legacy slice, which sources by the DAEMON's window position and
    // misregisters as soon as dom0 moves the window (e.g. force_on_screen pushing a
    // fullscreen overlay below its panel).
    BOOL PwSliceFed;
    BOOL PwSliceNeedsFull; // one full-window copy pending (fresh attach/remap)
    // The slab was (re)built by an attach and no full frame has been copied into it since: it holds the rows
    // PwCarryContent carried and zeros. Set by PwAttachWindowCarry for a slice-fed window, cleared only where a frame
    // lands (the broker consume, the composite full copy). NOT PwSliceNeedsFull, which a MOVE also sets over a slab
    // that holds a good frame. Read by BrokerRetarget (a request owed a frame) and ToastPayRepaintNow (nothing to
    // repay with) - findings/issues.md TOASTSWAPBLACKINDOM0.
    BOOL PwSlabUnfed;

    // WGC broker (25H2+): this sliceFed window's pixels come from the user-session broker's
    // per-HWND WGC capture instead of the composited-desktop slice. See BrokerRegister/
    // BrokerFreshFrame in main.c. IT DOES NOT FALL BACK TO THE SLICE WHERE DirectRequired():
    // this said "falls back to the slice whenever no fresh broker frame" until 2026-10-31, which
    // has been false since the grant de-slice - ProcessNewFrame's sliceFed chain takes the
    // `else if (DirectRequired())` arm ABOVE both composite-copy arms and HOLDS the window's last
    // content instead (owner 2026-09-06: "no fallback on a system that supports the direct path"),
    // and PwNoteCompositeCopy makes a composite copy there a per-window ERROR. The fallback is
    // real only where the direct path is not eligible: win10, below the broker floor (25H2), WgcBroker=0.
    // Set for the duration of a RESIZE rebuild when the broker slot can be kept and merely
    // retargeted instead of released and re-acquired. A Win11 menu resizes repeatedly while it
    // opens, and every resize used to release the slot: the broker's Reconcile then CLOSED the
    // WGC capture session (it closes whenever the slot's Hwnd goes to 0) and reopened it on the
    // next registration, so the menu paid a fresh CreateForWindow + frame-pool + first-frame for
    // each one. Measured 2026-09-24: first-content latency tracked the registration count -
    // 5 registrations 484 ms, 4 -> 328 ms, 1 -> 109 ms. See BrokerCanKeepSlot/BrokerRetarget.
    BOOL   PwBrokerKeep;
    BOOL   PwBrokerSourced;   // registered with the broker (any sliceFed window)
    LONG   PwBrokerSlot;      // index into WGCBRK_SLOTS(g_WgcBase); -1 if none
    UINT64 PwBrokerLastId;    // last WGCBRK_SLOT.FrameId consumed (change detection)
    UINT64 PwBrokerArenaOff;  // this window's ring[0] arena offset (for release); 0 if none

    // One-shot BROKERHOLD diagnostic emitted: broker active but no per-window frame consumable
    // this pass - the window HOLDS its last content (never the DDA slice) until one arrives.
    BOOL     PwHoldLogged;
    // THE STARVATION CLOCK (QgaHoldStarveDue). PwHoldSince is GetTickCount64 when this window's
    // CURRENT run of holds began, 0 when it is not holding; painted content arriving clears it.
    // PwStarveReported is the one-shot for QGAHOLDSTARVED and is cleared by the same frame, so a
    // window that starves, recovers and starves again is reported BOTH times - which the one-shot
    // BROKERHOLD warning this replaces could not do.
    ULONGLONG PwHoldSince;
    BOOL      PwStarveReported;
    // One-shot BROKERDIMS diagnostic emitted: the broker published a frame for this window
    // whose dimensions do not match the slab, so BrokerFreshFrame rejects every such frame
    // (the window then sits in the hold arm with whatever its slab holds - a feed loss, not a
    // transient). Re-armed on every BrokerRegister.
    BOOL     PwDimsLogged;
    // One-shot QGACROPFALLBACK diagnostic emitted: the broker did NOT use the crop the card's
    // screen position implies, i.e. its live-rect derivation refused and it kept the agent's inset
    // instead (the card lies outside the captured texture - the 1392-vs-1440 case). That is a
    // fallback, and this project logs a fallback loudly rather than shipping a quietly wrong
    // rectangle: the user sees the empty corner of a screen, which is indistinguishable from a
    // dead capture. Compared against the broker's own CropUsedX/Y and CropWinX/Y (ABI 26), so it
    // reports what was ACTUALLY cropped, not what was asked for. Re-armed on every BrokerRegister.
    BOOL     PwCropFallbackLogged;
    // BROKERDIMS repair state. PwDimsSince: tick of the FIRST rejected-for-dims frame in the
    // current run of them (0 = none outstanding; cleared on every accepted frame). PwDimsStuck:
    // the mismatch outlived BROKER_DIMS_STUCK_MS, i.e. it is a desync and not a resize in
    // flight, so the tracking pass must re-register the slot. With no composite fallback on an
    // eligible guest (DirectRequired) a permanent mismatch is a permanently frozen window, so
    // this path has to REPAIR, not merely log.
    ULONGLONG PwDimsSince;
    BOOL      PwDimsStuck;
    // DIRECT-REQUIRED SUPPRESSION (owner 2026-09-06: "not appearing and error message aloud").
    // Set when the crop-before-show timeout would have mapped this window while it has no pixels
    // at all - direct path required, slice-fed, not one per-window frame ever consumed. Mapping
    // then shows a BLACK card, so the window is NOT mapped and the failure is said out loud
    // (QGADIRECTSUPPRESS + the DirectSuppressed counter). Cleared when a frame finally arrives
    // (the window maps normally then) and on every fresh broker registration.
    BOOL      PwDirectSuppressed;
    BOOL      PwDirectWaitLogged;   // QGADIRECTWAIT said once: held while the broker starts
    // Tick at which this window first became eligible for the direct path (slice-fed and
    // registered with the broker). A window is only ever DECLARED a display fault once it
    // has been eligible this long without a painted frame - before that it is simply young,
    // which is a defined state, not a defect. 0 = not eligible yet.
    ULONGLONG PwDirectSince;
    // On a direct-required guest the window's own buffer could not be attached (a gui-daemon too old for
    // per-window buffers, say): nothing else can show it, so it is withheld and reported like a window with no
    // frame (ADR-capture 33). Cleared by a successful attach.
    BOOL      PwAttachRefused;
    ULONG     PwAttachStatus;
    // Also LOAD-BEARING for a log LEVEL: BROKERLATEREG reads it to tell an active broker's refusal
    // (a fault) from a broker that had not started (normal). Changing when this is set changes that
    // level - the lifecycle selftest's main_latereg_level shape check pins the pair together.
    BOOL      PwRegFailLogged;   // QGABROKERREGFAIL said once for this window (cleared by a successful registration)
    // This window has HELD a broker slot at some point in its life. Never cleared, not even by a
    // re-attach: it is what tells a late registration after the broker DIED (loud - a working
    // component stopped) from the cold-boot one where the broker had simply not started yet
    // (quiet - the designed path). See QgaLateRegIsStartup.
    // IT SURVIVES THE RESYNC PASS because UpdateWindowData measures into a LOCAL scratch
    // WINDOW_DATA (GetWindowData ZeroMemory's whatever it is handed) and then copies named fields
    // onto the tracked entry one at a time. Adding this field to that copy list, or replacing it
    // with a struct assignment, would zero this bit every pass and make BROKERLATEREG loud again
    // on every cold boot.
    BOOL      PwBrokerEverSourced;

    // One-shot log: the raise-on-foreground corrective was skipped for this window because it has
    // its own per-window buffer (the corrective is a slice-era stacking workaround).
    BOOL      RaiseSkipLogged;
    // Distinct per-window broker frames consumed since the last registration. Used by the
    // suppression guard to tell "the feed is dead" from "the surface is genuinely dark": one
    // frame proves nothing (a broker that just came back publishes a black first frame), which
    // is exactly how a black toast reached the owner's screen on 2026-09-06.
    DWORD     PwBrokerFrames;
    // One-shot QGASLICEBLACK diagnostic emitted: a copy landed in this window's buffer but the
    // buffer still fails SlicePainted (slicepaint.h) - the hold stays. Re-armed on attach.
    BOOL     PwSliceBlackLogged;
    // One-shot QGATOASTGAP diagnostic: this toast's transparent inter-card gap has been
    // filled from the card above at least once (ToastFillGapRows runs per frame; the line
    // must not).
    BOOL     ToastGapLogged;
    // Last background this window's buffer was seen to have (BGRA, 0 = never). Fed to the
    // rebuild carry-over so a rebuild whose OUTGOING buffer is momentarily dark - a broker
    // re-registration publishes a black first frame - still paints the surface instead of
    // handing dom0 a zeroed slab.
    unsigned PwLastBg;

    // Slice-content map-hold (SliceMapHold gate) + flash instrumentation (always on).
    // PwSliceContentTick: GetTickCount64 when PAINTED content first landed in this slice-fed
    // window's per-window buffer - a copy (consumed broker frame, or a composite slice copy
    // backed by screen damage intersecting the window) after which the buffer passes
    // SlicePainted (slicepaint.h: sampled non-black test). A copy that leaves the buffer
    // black - the zeroed slab, a transparent WGC first frame - does NOT set it (rig
    // 2026-09-06: that was the black toast). 0 = never. Set ONCE per window lifetime,
    // deliberately never reset on buffer re-attach - it answers "has this window ever
    // shown content", which is all the FIRST-map hold and the one-shot timing log need.
    // PwSliceMapTick: GetTickCount64 when the window's FIRST map was issued; 0 = not
    // mapped yet. The QGASLICEMAP/QGASLICECONTENT log pair derives map->first-content (the
    // visible black flash) or content->map (hold lead) from these two.
    ULONGLONG PwSliceContentTick;
    ULONGLONG PwSliceMapTick;
    // QGATOASTFEED (one INFO line per broker registration of a window the toast hold ever owned): what this
    // registration's feed delivered. TOASTBANNERLOSTONDIRECTPATH, 3 losses: a bridge-suppressed banner reused in place
    // for a window-verdict toast reached QGADIRECTSUPPRESS with PwSliceContentTick==0 - never painted from CREATE - and
    // nothing at INFO says whether the broker delivered no frame (refused every pass) or delivered only frames that
    // fail SlicePainted. Those have different fixes. ToastFeedHeld is sticky for the entry's life (set by
    // ToastHeldByBridge); the rest are re-armed per registration in BrokerRegister. Field stores only per frame;
    // the one line is emitted at paint, at the NOT SHOWN declaration, or when the registration ends.
    BOOL      ToastFeedHeld;
    BOOL      ToastFeedLogged;
    ULONGLONG ToastFeedRegTick;      // GetTickCount64 at this registration
    ULONGLONG ToastFeedFirstTick;    // first broker frame consumed under it; 0 = none
    DWORD     ToastFeedHeldFrames;   // broker frames consumed while ToastHoldOwned
    const WCHAR* ToastFeedWhy;       // last BrokerFreshFrame refusal (points at a BFF_NO literal); NULL = none

    // Move-only drag fast path (ProcessNewFrame, PrintWindow-fed branch): a pure
    // position change does not alter the window's own content - the per-window buffer
    // is position-invariant and dom0 repositions it from MSG_CONFIGURE alone - so the
    // screen-dirty-rect recapture trigger is suppressed while the window is moving.
    // PwFrameX/Y is the position the previous processed frame saw; PwLastMoveTick is
    // when a position change was last observed (motion counts as over only after
    // PW_MOVE_SETTLE_MS of quiet - single frames with no applied LOCATIONCHANGE
    // happen mid-drag); PwSettleDue arms one unconditional recapture for when motion
    // ends; PwLastMoveCapTick rate-limits mid-motion content refreshes. All accessed
    // under g_csWatchedWindows; all reset on channel attach/detach.
    BOOL PwFrameXYValid;
    int PwFrameX;
    int PwFrameY;
    BOOL PwSettleDue;
    BOOL PwCropStale;      // a move invalidated the WGC visible-rect offset; fixed at settle
    DWORD PwLastMoveTick;
    DWORD PwLastMoveCapTick;

    // DIAGNOSTIC (ProtoTrace only, 2026-09-23). The intended event-driven producer for a
    // direct-captured window is ProcessNewFrame -> PwScreenUnchanged -> WcMarkDirty. When a
    // window goes visibly stale the question is which of two things happened: the frame loop
    // never ran, or it ran and judged the window unchanged every pass. They have different
    // fixes, and a plain per-frame log cannot be left on to tell them apart. So only DECISION
    // FLIPS are logged, each carrying how many consecutive frames the previous decision held
    // (PwDecideRun) and how many frames this window has ever been considered in
    // (PwDecideSeen) - which distinguishes the two at a cost of a few lines per window.
    // TRUE when this window was discovered by an ENUMERATION pass rather than by its own
    // creation event - i.e. it already existed, and already has content, when the agent first
    // attached to it (agent restart, mode transition, or a resync catching a missed window).
    // Such a window needs the synchronous prefill: its pixels exist and the slab is zeroed, so
    // going async would briefly announce it empty. A genuinely new window has nothing to
    // preserve and takes the fast path. See PwAttachWindowCarry.
    // DIAGNOSTIC (ProtoTrace only, 2026-09-23). A deferred MAP ends when CropReadyForMap turns
    // true, but that is a conjunction of three sub-conditions and the log only ever said the
    // hold ended, never WHICH one was last to arrive. Measured menu holds vary 234-516 ms, so
    // the question is which term the wait is actually spent on. Each field is the tick at which
    // that term FIRST became true (0 = never); reported as offsets from MapDeferSince.
    ULONGLONG HoldInsetsAt;    // BrokerOpaqueInsets available
    ULONGLONG HoldNoPendAt;    // crop no longer pending
    ULONGLONG HoldChromeAt;    // SliceChromeContentReady
    ULONG HoldChecks;          // how many times the hold was re-examined
    BOOL PwPreExisting;
    BOOL PwDecideValid;
    BOOL PwDecideLast;
    ULONG PwDecideRun;
    ULONG PwDecideSeen;

    // INPUT-DRAG SLICE MODE (InputDragSlice knob; ProcessNewFrame moving branch). While
    // the user drags this window, its content is refreshed by a row-diffed copy out of
    // the composited desktop framebuffer instead of PrintWindow. WHY: PrintWindow is a
    // synchronous cross-process render (WM_PRINT-class) that executes on the DRAGGED
    // APP'S UI THREAD - the very thread running the modal move loop - measured p50
    // 49.4 ms per call at 2.6 Mpx and 150-250 ms under concurrent DWM compositing at
    // 5120x1440. The in-guest sampler showed the injected cursor travelling up to 221 px
    // while the window stayed frozen 193-211 ms at drag start (30-40 ms warm), and the
    // whole drag advanced in metronomic 193-277 ms stair-steps: one window step per
    // PrintWindow block. The drag-slice removes every cross-process call from the drag
    // path. While TRUE the frame loop owns the engine buffer (WcSetDdaOwned, same
    // contract as PwDdaActive); cleared by the settle branch (which drops ownership so
    // the settle WcMarkDirty can reach the engine - the D2 lesson) and on channel
    // attach/detach. Accessed under g_csWatchedWindows.
    BOOL PwDragSlice;
    // Frames this drag spent HOLDING content because the slice was ineligible (a TOPMOST
    // surface overlapped the window). Reported in the settle line so a hold is visible at
    // the shipped LogLevel=3 - an invisible content hold is the defect that shipped today.
    UINT PwDragHoldFrames;
    // Content was frozen for this window during a drag (InputDragFreezeContent): the
    // settle recapture is then mandatory and must repaint the WHOLE window, because
    // dom0 has been showing a pre-drag bitmap the whole time.
    BOOL PwDragFrozen;

    // Hash of the SCREEN pixels over this window's rect at the last recapture trigger.
    // Windows 11 presents ~1.9x more frames than Windows 10 for identical input (measured
    // with agent, display path and resolution held constant: 488 vs 259 frames over the same
    // 20 s workload), and every present whose dirty rect touches a window triggers a
    // PrintWindow recapture. The surplus captures are byte-identical, so the row-diff sends
    // nothing - the cost is the capture itself, ~15-18 ms on a WARP guest, and it is not
    // detectable from the dirty rects. Comparing the screen bytes first turns that into a
    // memcmp-class hash (~0.2 ms). Valid ONLY while the window is unoccluded; see
    // PwScreenUnchanged.
    BOOL  PwDdaActive;       // serving this window from the composited desktop
    // The granted buffer holds DDA copies from the composited desktop made since its last PrintWindow render. They can
    // carry a window that was above this one before it was tracked, so the first frame it is not eligible re-renders
    // it once (main.c, the DDA gate's else arm). PwDdaActive cannot stand in: a DDA frame that copies nothing clears it.
    BOOL  PwCompositeCopied;
    ULONGLONG PwScreenHash;
    BOOL PwScreenHashValid;

    // Composite synthesis (CLAUDE.md 2A-chrome, taken further): an override-redirect
    // window fully contained in its owner's rect is NOT announced to dom0 at all -
    // no CREATE/MAP/CONFIGURE/DAMAGE/UNMAP/DESTROY ever names it. Instead the frame
    // loop patches its region from the composited desktop into the OWNER's buffer,
    // and the owner's capture masks that region so it cannot overwrite it. Result:
    // menus/tooltips/bubbles appear inside their window, with no floating bordered
    // rectangles in dom0.
    // TRUE once MSG_CREATE has been sent for this window. The daemon exit(1)s on any
    // message naming a window it has no CREATE for, so UNMAP/DESTROY at teardown must
    // be gated on this - a window that was synthesized (or whose announce failed) must
    // die silently.
    BOOL CaptionHidden;    // caption decision made for this window; do not re-measure every pass
    // ...and whether that decision was an actual STRIP. CaptionHidden is also set for a window we
    // deliberately LEFT ALONE (an own-frame app: Chromium, Explorer's ribbon, a UWP frame), so it
    // cannot drive the restore - putting WS_CAPTION on an app that draws its own header would be
    // a new defect, not a repair. Only a window we really stripped gets its caption back.
    BOOL CaptionWasStripped;
    BOOL CreateSent;
    BOOL Synthesized;      // this window is composited into SynthOwner, never announced
    HWND SynthOwner;       // owner hwnd at synthesis time
    UINT SynthChildCount;  // (owners) number of active synthesized children
    DWORD SynthLastFullPatch; // (owners) GetTickCount() of the last full-rect child re-copy
    // Deferred capture-mask update (owners): the geometry-change paths never push the
    // mask directly - owner and child positions are refreshed by SEPARATE
    // UpdateWindowData interrogations, so a mid-pass push publishes a mixed-state
    // (fresh owner + stale child, or vice versa) mask and the later interrogation
    // pushes again to restore it, each push forcing a full recapture. They set this
    // flag instead, and TrackWindows flushes ONCE per tracking pass after all
    // interrogations completed (SynthFlushMasks), when every position is from the
    // same consistent snapshot.
    BOOL SynthMaskPending;
    // Last mask pushed to this owner's capture channel (SynthUpdateMask): WcSetMask
    // takes the engine lock EXCLUSIVELY (stalls behind an in-flight PrintWindow) and
    // forces a full recapture, so a byte-identical mask is never re-pushed. Rect
    // order is stable across passes because g_WatchedWindowsList is insertion-ordered
    // (InsertTailList only, never reordered in place). Zeroed at entry creation
    // (ZeroMemory) and on channel attach/detach - a fresh channel has no mask.
    int SynthMaskLastCount;
    RECT SynthMaskLast[8]; // == WC_MAX_MASK; C_ASSERTed in main.c

    // ---- STAGE 1: PIXEL-PROVENANCE LEDGER (instrument only) --------------------------------
    // WHY. Nobody can say what the in-guest desktop capture is still load-bearing for, and the
    // whole de-slice programme's scope depends on that answer. Source reading produced a list of
    // candidate consumers; three of them were then verified in source (the drag-slice feeding the
    // DRAGGED eligible window from the composite, the DDA-owned foreground channel, and the
    // damage poke being unreachable for broker slots). The rest are still hypotheses. These
    // counters replace the reading with a count taken AT THE SITE THAT COPIES PIXELS, not at the
    // site that decides to.
    //
    // The invariant is the point: PwLedgerFramesSeen must equal the sum of the source counters
    // plus PwLedgerNone. A copy site nobody instrumented shows up as PwLedgerUnattributed, which
    // is a LOUD failure naming a real window - rather than as a zero in some row that cannot be
    // told apart from "this consumer never fires". Jev rated the missed-copy-site hazard 0.82 and
    // named this invariant as the thing the plan was missing (0.78).
    PW_WINDOW_CLASS PwLedgerClass;       // as the ROUTER decided it, never recomputed here
    ULONG64 PwLedgerFramesSeen;          // passes over this window while mapped
    ULONG64 PwLedgerBrokerWgc;           // broker frame consumed
    ULONG64 PwLedgerBrokerPw;            // always 0: the broker has no PrintWindow route (ADR-capture 36); QGALEDGER keeps the column
    ULONG64 PwLedgerDdaSlice;            // C1: PwSliceCopyAndDamage out of the framebuffer
    ULONG64 PwLedgerDdaOwned;            // C4: the DDA-owned foreground channel
    ULONG64 PwLedgerDragSlice;           // C3: PwDragSliceRefresh during an input drag
    // EnginePw and Legacy are DELIBERATELY ABSENT rather than present-and-always-zero. A counter
    // that can never be set is worse than a missing one: its zero is indistinguishable from "this
    // consumer never fired", which is the exact ambiguity this ledger exists to remove.
    //   - the per-window ENGINE contribution cannot be attributed at PwOnDamage without taking the
    //     window-list lock on the capture thread, which that callback avoids by design. It is
    //     counted globally (g_PwLedgerEngineDamage) and flagged per window (PwLedgerEngineFed).
    //   - LEGACY windows are not PwIsAttached, so the pass loop this ledger instruments never runs
    //     for them. They are OUT OF SCOPE for stage 1 and the scope statement says so, rather than
    //     being represented by a zero.
    ULONG64 PwLedgerSynth;               // C6: synth composite patched into the owner's buffer
    // C7: the primitive was ENTERED and refused by its own precondition - no pixels moved.
    // Not a source: it is the difference between an attempt and a copy, and without it every
    // refusal read as an uninstrumented copy site (QGALEDGERGAP on a toast, 2026-10-25).
    ULONG64 PwLedgerRefused;
    ULONG64 PwLedgerNone;                // mapped, pass ran, nothing filled it
    ULONG64 PwLedgerUnattributed;        // INVARIANT BREACH: a copy site is not instrumented
    BOOL    PwLedgerUnattributedLogged;  // one loud line per window, not a flood
    // THE DISCRIMINATOR. Incremented by the copy PRIMITIVE itself (PwSliceCopyAndDamageSrc), so it
    // counts copies that happened regardless of whether any call site was instrumented. Without it
    // the ledger cannot tell "this pass legitimately copied nothing" from "a copy happened that no
    // counter claimed", and every idle window would trip the invariant - the defect Jev rated 1.00
    // on the first build of this stage.
    ULONG64 PwLedgerCopies;
    ULONG64 PwLedgerCopiesPrev;          // value at the previous pass, to detect a quiet pass
    // Engine-fed windows get their pixels on the CAPTURE THREAD, not in this pass, so a quiet pass
    // is their normal state and must not read as a missing copy site. PwOnDamage deliberately takes
    // no window-list lock, so per-window engine attribution is not available there; the engine's
    // contribution is counted globally instead and this flag keeps the per-window line honest.
    BOOL    PwLedgerEngineFed;
} WINDOW_DATA;

BOOL ShouldAcceptWindow(
    IN const WINDOW_DATA* data
    );

// Visible window rect as managed by DWM (GetWindowRect includes invisible resize grips), DPI
// adjusted. This is the geometry announced to the daemon, so dom0's frame hugs the window.
// How long after the last daemon MSG_CONFIGURE *stream* the daemon is considered to be
// actively dictating a window's geometry (dom0 WM drag). Shared with HandleConfigure,
// which uses it to tell a stream (two configures this close together) from a lone
// placement configure.
#define DAEMON_DRIVE_ACTIVE_MS 300

ULONG GetRealWindowRect(IN HWND window, OUT RECT* rect);

// Invalidate GetRealWindowRect's per-HMONITOR monitor/display-mode cache (R1,
// "MonInfoCache"). Called from the WM_DISPLAYCHANGE listener (workarea.c) - the one
// event on which the cached values can actually change. Safe from any thread.
void MonitorCacheInvalidate(void);

// Apply the newest daemon-dictated geometry for this window if no earlier async
// SetWindowPos is still in flight (latest-wins; see DaemonMove* in WINDOW_DATA).
// Call with g_csWatchedWindows held.
void ApplyPendingDaemonMove(IN OUT WINDOW_DATA* entry);

// WGC broker (main.c): register/deregister a sliceFed window with the user-session broker.
// Called from perwindow.c PwAttachWindow/PwDetachWindow. No-ops unless the broker is active
// and the window is the eligible class (NRB, non-o-r, non-topmost app window).
BOOL WgcBrokerActive(void);
// Eligibility (not availability) for the per-window broker path: on a guest where it is TRUE
// the whole-desktop composite is NOT an allowed source for a per-window window. See main.c.
BOOL DirectRequired(void);
// TRUE while the toast hold (toasthold.c) keeps this banner unmapped - held for its verdict, suppressed, or
// pre-empted. Every site that would MAP a window outside the tracking pass's release arm (a resize re-attach,
// a popup-state toggle, the foreground raise) asks this first. No side effects; cheap.
BOOL ToastBannerWithheld(IN const WINDOW_DATA* entry);
// rest-zero M1 attribution: name the calling thread (SetThreadDescription, looked up at run time - Windows 10 1607+), so
// a per-thread wake count can be read against a name instead of a start address; logged as QGATHREAD as well.
void QgaNameThread(IN const WCHAR* name);
// Is the whole-desktop image anyone's to show? FALSE on a direct-required guest in seamless mode, where every window
// is broker-fed: the capture thread then copies nothing out of the desktop (rest-zero S2). Read racily by that thread.
BOOL DesktopImageWanted(void);
BOOL BrokerRegister(IN OUT WINDOW_DATA* entry);
// TRUE when a resize can keep this window's existing broker slot: it is registered, the slot is
// still ours, and the new size still fits the arena buffers the slot already owns.
BOOL BrokerCanKeepSlot(IN const WINDOW_DATA* entry, IN ULONG newWidth, IN ULONG newHeight);
// Point the kept slot at the new geometry WITHOUT releasing it - no arena churn, no Hwnd change
// (so the broker never closes the capture session), and the frame counters are preserved.
BOOL BrokerRetarget(IN OUT WINDOW_DATA* entry);
void BrokerUnregister(IN OUT WINDOW_DATA* entry);

// ApplyPendingDaemonMove for every watched window; takes g_csWatchedWindows itself.
// Called after a vchan drain so a configure flood collapses to one move per window.
void ApplyAllPendingDaemonMoves(void);

// TRUE while any window owes daemon-settle work (withheld announce, unapplied daemon
// move, held damage) - the pump then bounds its wait instead of sleeping forever.
BOOL DaemonSettleWorkPending(void);

// The left button's release settles the window its press froze (ADR-capture 4: driven by the event, never a timer).
// Takes g_csWatchedWindows itself; pump thread only.
void PwSettleOnRelease(HWND window);

// Timer-driven settle for the no-frames case (static desktop after a drag): flush,
// apply, and release held damage for every window. Takes g_csWatchedWindows itself.
void DaemonSettleSweep(void);

WINDOW_DATA *FindWindowByHandle(
    IN HWND window
    );

ULONG AddWindow(
    IN WINDOW_DATA* entry
    );

ULONG RemoveWindow(
    IN OUT WINDOW_DATA *entry
    );

// This (re)initializes watched windows, hooks etc.
ULONG SetSeamlessMode(
    IN BOOL seamlessMode,
    IN BOOL forceUpdate
    );

// Drop the desktop image published for composite synthesis. The capture layer must call this
// under ctx->frame.lock whenever the mapped desktop surface is released (duplication recreate
// or teardown): synthesis paints from the window-event thread and would otherwise read a
// pointer into an unmapped surface.
void PwInvalidateFramebuffer(void);

// Wake the main loop's window-tracking pass (thread-safe; used by the toastcrop worker
// when an async crop measurement resolves).
void PokeWindowTracking(void);
void PokeWindowTrackingFor(IN HWND window);

// FOCUS ON CLICK (owner 2026-12-04: prototyped, then «ok lets accept it»; docs/ADR-toasts.md). dom0 never gives keyboard focus to an override-redirect
// window (gui-daemon's one XSetInputFocus is for docked windows, xside.c:1697), so a toast's text box gets keys only while
// another window of this VM holds dom0 focus. A click released on a toast (ToastFocusOnClick) asks the toastcrop worker
// where Windows put keyboard focus; only when it is a text box of that toast (ToastFocusOnTextBox) is the toast announced
// WM-managed (UNMAP+MAP ovr=0). The dom0 WM focuses the new managed window, and it returns to override-redirect when
// dom0 focus leaves it. A click on a button or the body never frames it (TOASTFOCUSANYCLICK).
extern HWND volatile g_ToastFocusWindow;
void ToastFocusOnClick(IN HWND window);
void ToastFocusOnTextBox(IN HWND window);
void ToastFocusRelease(IN HWND window, IN const WCHAR* why);
