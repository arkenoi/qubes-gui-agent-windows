/*
 * toastcrop - measure the visible card inside a Windows shell toast window.
 *
 * Windows Action Center toasts (ShellExperienceHost) draw their drop shadow INSIDE the
 * window: probed on the guest, GetWindowRect equals DWMWA_EXTENDED_FRAME_BOUNDS with a
 * delta of ZERO, so no Win32 or DWM API can tell the agent where the card actually is.
 * The margin around the card is transparent XAML, and the window is slice-fed from the
 * composited desktop, so dom0 announces - and borders - a rectangle whose margin shows
 * the wallpaper behind the toast.
 *
 * Measured live 2026-08-11: a 396x332 "Turn On Windows Backup" toast carried a 377x287
 * card, i.e. ~2 left / 31 top / 17 right / 14 bottom of dead margin. An earlier 396x133
 * collapsed toast measured 16/30/16/13. The insets are PER TOAST - they must be measured,
 * never assumed - and UI Automation is the only API that sees the card (the XAML element
 * FlexibleToastView / ToastView). The same run measured the Start menu at exactly 858x890
 * announced with the card filling it, which is why the crop is classifier-gated and never
 * applied to popups in general.
 *
 * Toasts are REQUIRED-KEPT (CLAUDE.md 2A-chrome 3c). This module only ever SHRINKS the
 * geometry of a window the agent has already accepted; it never feeds a rejection. Every
 * failure path - not a toast, COM/UIA unavailable, element not found, implausible
 * measurement, cropped size below the AddWindow floor - yields ZERO insets, which is
 * exactly today's uncropped-but-visible behaviour.
 *
 * Cost: this runs in the per-frame tracking pass, so UIA is touched only on a cache miss,
 * keyed by (hwnd, raw size) - one call when the card is found, at most three spaced apart
 * when it is not, per size the toast takes. Once an entry is resolved a lookup is an array
 * scan under a private lock: no allocation, no COM.
 *
 * Registry (module key HKLM\Software\Invisible Things Lab\Qubes Tools\gui-agent, read
 * exactly like perf.c reads its own):
 *   ToastCropDisable  DWORD 0/1 - bypass the module entirely (escape hatch: undocumented
 *                     XAML class names are field-fragile).
 *   ToastCropL/T/R/B  DWORD px  - force these insets instead of measuring. Still subject
 *                     to the plausibility and floor guards.
 *
 * Card rules (toastcrop-pick.h, unit-tested offline by toastcrop_pick_test.c): a toast's
 * card is ONE element nesting all content, so it is the LARGEST descendant strictly inside
 * the window; a WinUI menu body has no such element (its presenter spans the full window
 * height), so its card is the UNION of the rows. The Start card is the union in the RAW view:
 * on 26H2 (26300, measured 2026-11-19) no element spans it - the largest is an inner pane
 * whose rect changes per opening (insets t=77 b=77, then t=72 b=13) and cuts off the search
 * box and the account bar - while the raw union is 13/29/13/13 against a card whose pixels
 * start at 13 on every side. The union contains the largest element, so where the largest
 * IS the card (25H2, measured 2026-08-11) the union cannot crop more than it did. The rule is
 * chosen per surface at enqueue time from the same classification the crop gate made.
 *
 * THE SLIDE-IN RACE (root-caused 2026-09-06 from the agent's own log). A toast slides in
 * from the right as a XAML translate of the card INSIDE a window that does not move, so a
 * UIA read mid-slide sees the card's right strip only: the same toast measured l=209/53/105
 * r=1 while sliding (cropped to 186 px, action buttons cut) and l=16 r=16 at rest. Two
 * layers fix it: (1) the agent's session helper (main.c SetShadowsMain) turns client-area
 * animation OFF for the user, persistently, so there is no slide to race; (2) toast
 * measurements are rejected and retried when the card moves between two walks 50 ms apart
 * (worker path) or when the insets carry the mid-slide left/right asymmetry
 * (TcInsetsMidSlide, every path) - through the retry budget, then last-good, then uncropped.
 */

#pragma once
#include <windows.h>
#include "main.h"

// TRUE for a SHELL SURFACE of the toast class: the signature from the guest probe (class
// Windows.UI.Core.CoreWindow, WS_POPUP, TOPMOST|NOREDIRECTIONBITMAP, NOT TRANSPARENT,
// NOT TOOLWINDOW, unowned, visible/uncloaked, owned by one of the shell host processes -
// ShellExperienceHost, StartMenuExperienceHost, SearchHost; ShellSurfaceKind says which).
// THERE IS NO SIZE CEILING (removed 2026-08-12 for the 25H2 Start host, see ShellSurfaceKind):
// the Action Center / Notification Center, Quick Settings and every ShellExperienceHost flyout
// pass this too, not only the toast banner. Callers that need THE BANNER (the toast hold,
// toasthold.c) narrow further: kind == ShellSurfaceToast, a size ceiling, and a card readable
// as NormalToastView. Deliberately disjoint from the shell-overlay and Office-shadow REJECT
// rules in ShouldAcceptWindow(), which all require WS_EX_TRANSPARENT and/or WS_EX_TOOLWINDOW.
BOOL IsShellToastWindow(
    IN const WINDOW_DATA* data
    );

// TRUE for a Win11 WinUI windowed popup menu/flyout, keyed on CLASS (*PopupWindowSiteBridge /
// *Xaml_WindowedPopup*) + visibility - NOT on IsOverrideRedirect, which the crop gate's caller has
// not yet assigned (see the .c). Those classes are XAML-island popup hosts, inherently
// override-redirect. Same "shadow inside the window" shape as toasts, so the same UIA card crop
// squares off the transparent (black-when-materialized) margin. Classic GDI menus (#32768) are
// already tight and excluded.
BOOL IsMenuPopupWindow(
    IN const WINDOW_DATA* data
    );

// Which shell-host process a classified surface belongs to. The per-surface ShellManaged
// policy needs the distinction: the GWeck goal state makes START WM-managed (movable,
// size-locked) while toasts stay override-redirect corner popups (user spec 2026-08-12).
typedef enum _SHELL_SURFACE_KIND
{
    ShellSurfaceNone = 0,
    ShellSurfaceToast,    // ShellExperienceHost.exe (banners, Action Center)
    ShellSurfaceStart,    // StartMenuExperienceHost.exe
    ShellSurfaceSearch,   // SearchHost.exe
} SHELL_SURFACE_KIND;

// ShellSurfaceNone unless the window passes the full toast-window classifier; then the
// kind of the owning shell host. IsShellToastWindow(data) == (kind != None).
SHELL_SURFACE_KIND ShellSurfaceKind(
    IN const WINDOW_DATA* data
    );

// The shell host kind of a process (toastcrop.c).
SHELL_SURFACE_KIND ShellHostKindOfProcess(IN DWORD processId);

// For a window already classified ShellSurfaceSearch: TRUE when its host is Windows 10's SearchApp.exe.
BOOL ShellSurfaceHostedBySearchApp(IN const WINDOW_DATA* data);

// TRUE when this window is the START surface and we do NOT know where its card is
// (never measured, or the measurement finished finding nothing, and no sticky last-good).
// StartMenuExperienceHost keeps a top-level surface alive while Start is CLOSED; announcing
// that phantom puts a menu-less window on the dom0 screen at whatever rect it reports
// (measured 1201x919, and x=6050 on a 5120-wide screen), which then vanishes - the
// user-reported "window at random position, then dead". Callers refuse to map it.
// TOASTS ARE EXEMPT BY DESIGN: notifications are REQUIRED-kept, so a toast whose card
// cannot be measured is still announced, just uncropped.
BOOL ShellSurfaceCardless(
    IN const WINDOW_DATA* data
    );

// TRUE while a TOAST or WinUI MENU popup's shadow-crop is still being measured, so the caller
// DEFERS its first map until the crop resolves ("crop before show") - the surface then appears
// already cropped rather than flashing its uncropped transparent margin and re-announcing.
// Bounded: once the measurement resolves (card found, or given up after the attempt cap) this
// returns FALSE and the surface maps - cropped, or uncropped as the required-kept fallback so a
// toast/menu is never lost. START/Search are NOT gated here (see ShellSurfaceCardless, which
// SUPPRESSES their card-less phantom instead). No-op when crop is disabled or forced.
// Tell the crop module that a tracked window actually CHANGED, so a paced retry may fire now
// instead of waiting out TOAST_CROP_RETRY_MS. Cheap (one interlocked increment); call it from the
// window-event path, not from a timer.
void CropNoteWindowChanged(void);

// Initialise the crop subsystem NOW rather than on the first menu, so the one-time UIA/COM
// setup is not paid on the first surface the user opens. Safe to call more than once.
void CropWarmUp(void);

BOOL CropPending(
    IN const WINDOW_DATA* data
    );

// Insets to subtract from this window's raw rect, from the (hwnd, raw size) cache;
// measures via UIA on a miss. Always writes *insets (all zero = do not crop) and returns
// TRUE only when a nonzero, validated crop applies. Safe to call for any window.
BOOL ToastCropLookup(
    IN const WINDOW_DATA* data,
    OUT RECT* insets
    );

// One UIA measurement of `window`'s card against its raw rect, no caching. Always writes
// *insets; zeroes them on any failure. Returns ERROR_SUCCESS when a nonzero crop was
// measured, otherwise a status that the caller is expected to IGNORE (the zeroed insets
// are the whole contract). `rule` selects the card rule - see the .c.
typedef enum _TC_RULE
{
    TcRuleToast = 0,    // a shell toast: raw view, largest qualifying element
    TcRuleMenu,         // a WinUI menu popup: control view first, union of the rows
    TcRuleStart         // the Start card: raw view, union of every qualifying element
} TC_RULE;

ULONG ToastCropQuery(
    IN HWND window,
    IN RECT raw,
    IN TC_RULE rule,
    OUT RECT* insets
    );

// How long a single UIA operation may take. Generous enough that a merely busy shell still
// answers, short enough that a dead one cannot stall a frame for a human-visible time.
//
// IT IS ALSO THE FLOOR FOR THE CROP-BEFORE-SHOW BUDGET, which is why it is declared here rather
// than in toastcrop.c. Until 2026-09-09 the budget (CROP_BEFORE_SHOW_TIMEOUT_MS, main.c) was 400 ms
// while this was 500 ms: the window a measurement is held for was SHORTER than the measurement's
// own worst case, so any slow measurement was structurally guaranteed to miss it and the window was
// then mapped UNCROPPED - the shadow strip showing, then snapping when the insets landed.
// Measured on win11-ne, agent 4.3.22, 2026-09-09: of four held windows in one boot the holds were
// 188, 407, 484 and 1843 ms - three of four over the 400 ms budget. The design comment claimed
// "typical ~100-150 ms, 400 ms is the worst case, not the norm"; the timeout arm was the norm.
// main.c derives its budget from this constant, so the invariant "the budget outlasts one UIA
// operation" cannot be broken by editing one file.
#define TOAST_CROP_UIA_TIMEOUT_MS 500

// Drop this window's cache slot. Windows recycles HWND values, so a stale hit would apply
// one window's insets to an unrelated popup; called from RemoveWindow.
void ToastCropEvict(
    IN HWND window
    );

// IDENTITY READS FOR THE TOAST HOLD (toasthold.c). Queue a bounded UIA read of `window`'s toast card
// on the SAME worker thread the crop measurements run on - with the worker's own IUIAutomation and its
// 500 ms connection/transaction timeouts, never inline on the tracking thread (the 2026-08-12 input
// stall). One pending identity request per window: duplicates coalesce. Returns FALSE when the worker
// is not running (crop disabled or forced, or the thread failed to start); the caller then cannot learn
// the identity and must fail open on its own bound. The worker hands the read to
// ToastHoldReadIdentity() with `incarnation` (the requester's id for this life of the window, so a
// reading about a window removed and re-added meanwhile is dropped) and never touches the crop cache.
BOOL ToastCropRequestIdentity(
    IN HWND window,
    IN LONG incarnation
    );

// FOCUS ON CLICK (main.c ToastFocusOnClick, docs/ADR-toasts.md §14). Queue a read of Windows' focused element on
// the same worker, after a dom0 click on the toast banner `window`; the worker calls ToastFocusOnTextBox(window)
// when focus is in a text box of it. One pending per window. FALSE when the worker is not running: the banner then
// stays override-redirect, as a toast did before §14.
BOOL ToastCropRequestFocusRead(
    IN HWND window
    );

// Whether that worker exists on this run - decided at init like everything else here, so a caller can
// settle its own capability at start instead of discovering it on the first toast.
BOOL ToastCropWorkerAvailable(void);

// THE READ'S RESULT, handed to the hold (ToastHoldApplyIdentity) by the worker. EVERY UI Automation call
// of the agent lives in toastcrop.c: in C the SDK's UIAutomationClient.h defines its UIA_*Id /
// AnnotationType_* ids as `const long` objects with EXTERNAL linkage, so a second .c file including it
// duplicates hundreds of symbols at link time (LNK2005, CI run 37474444216). The hold therefore never
// includes the UIA headers; it gets the card's three RAW texts (SenderName, Title|TitleText, MessageText
// blocks joined by ' ') through this contract and normalizes/hashes them itself (toastident.h).
#define TOAST_CARD_TEXT_UNITS 512   // == TI_NORM_MAX (toastident.h); toasthold.c asserts it at compile time
// EVERY CARD of the window (ADR-toasts 13: stacking is normal). A stacked banner is one window holding
// several card elements, newest on top (win11r 26300, 2026-11-24: three reminders PriorityToastView,
// PriorityToastView2, PriorityToastView3; a reminder with a bridged toast stacked on it, NormalToastView
// on top). Card[] is in visual order, top to bottom, so Card[Count - 1] is the bottom card - the oldest.
#define TOAST_CARDS_MAX 4   // kept per read; 3 measured. Found > Count says more were there.
typedef struct _TOAST_CARD_ONE
{
    WCHAR Sender[TOAST_CARD_TEXT_UNITS + 1];
    WCHAR Title[TOAST_CARD_TEXT_UNITS + 1];
    WCHAR Message[TOAST_CARD_TEXT_UNITS + 1];
    RECT  Rect;               // the card element's bounding rectangle, screen coordinates
    BOOL  Titled;             // a Title|TitleText block was found
    BOOL  Stacks;             // PriorityToastView*: a card the shell stacks the next toast ONTO (measured,
                              // win11r 26300: reminder+reminder and reminder+toast stack; toast+toast swaps in place)
} TOAST_CARD_ONE;
typedef struct _TOAST_CARD_TEXTS
{
    int   Count;              // cards kept in Card[]
    int   Found;              // card elements found
    RECT  Raw;                // the window rect (GetRealWindowRect) the card rects belong to
    BOOL  RectsValid;         // the window rect was the same before and after the read
    TOAST_CARD_ONE Card[TOAST_CARDS_MAX];
} TOAST_CARD_TEXTS;
typedef enum _TOAST_CARD_STATUS
{
    ToastCardOk = 0,         // the bottom card has a title (sender/message may be empty)
    ToastCardNoCard = 1,     // no card element (TiIsCardAutomationId) under the window: not built yet, or not a banner
    ToastCardNoTitle = 2,    // cards, but the bottom one has no Title/TitleText block (tree still populating)
    ToastCardUiaFailed = 3   // ElementFromHandle/Find failed (a busy or closing shell host)
} TOAST_CARD_STATUS;
