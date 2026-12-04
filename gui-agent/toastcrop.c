/*
 * toastcrop - measure the visible card inside a Windows shell toast window.
 * See toastcrop.h for what this exists to fix and why UIA is the only instrument.
 */

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <wchar.h>

// The MIDL-generated UIA client interfaces are used through their C vtable macros, like
// the DXGI/D3D11 ones in capture.h.
#define COBJMACROS
#include <uiautomation.h>

// Property / control-type ids as uiautomationclient.h defines them (midl emits them as macros; the
// guards only matter for an SDK header that spells them differently). Used by TcReadCardTexts.
#ifndef UIA_ControlTypePropertyId
#define UIA_ControlTypePropertyId 30003
#endif
#ifndef UIA_NamePropertyId
#define UIA_NamePropertyId 30005
#endif
#ifndef UIA_AutomationIdPropertyId
#define UIA_AutomationIdPropertyId 30011
#endif
#ifndef UIA_TextControlTypeId
#define UIA_TextControlTypeId 50020
#endif
#ifndef UIA_EditControlTypeId
#define UIA_EditControlTypeId 50004
#endif

#include "main.h"
#include "toastcrop.h"
#include "toastcrop-pick.h"
#include "toasthold.h"   // ToastHoldApplyIdentity: identity reads ride this module's UIA worker
#include "toastident.h"  // the card's AutomationId predicates (TiIsSenderAutomationId & co.), pure, no linkage
#include "qga-lifecycle.h"   // QgaCardRuleForSurface: which card rule measures which surface kind

#include <log.h>
#include <config.h>

// Registry values (module key: HKLM\Software\Invisible Things Lab\Qubes Tools\gui-agent),
// read exactly as perf.c reads its own.
#define REG_CONFIG_TOASTCROP_DISABLE_VALUE L"ToastCropDisable"
#define REG_CONFIG_TOASTCROP_LEFT_VALUE    L"ToastCropL"
#define REG_CONFIG_TOASTCROP_TOP_VALUE     L"ToastCropT"
#define REG_CONFIG_TOASTCROP_RIGHT_VALUE   L"ToastCropR"
#define REG_CONFIG_TOASTCROP_BOTTOM_VALUE  L"ToastCropB"

// Absolute floor for a cropped window, used with the SM_CXMIN/SM_CYMIN floor below. The
// XAML card of a real toast is hundreds of px wide; anything this small is a mismeasure.
#define TOAST_CROP_FLOOR_WIDTH  32
#define TOAST_CROP_FLOOR_HEIGHT 24

// A card must keep at least this percentage of each raw dimension. The whole failure mode
// this module must never have is a SILENT OVERCROP that clips the toast's action buttons,
// and a UIA hit on some unrelated inner element would look exactly like a valid crop.
// Measured cards: 364x90 in 396x133 (92% x 68%), 377x287 in 396x332 (95% x 86%).
#define TOAST_CROP_MIN_PERCENT 40

// UIA attempts per (hwnd, raw size) key, and the quiet time between them. The XAML tree
// is not always populated the first time the agent sees the window; the retry budget must
// cover the slide-in animation (~0.5-1 s) end to end. With the async worker an attempt is
// counted when a MEASUREMENT COMPLETES (TcApplyResult), not when a lookup fires - the old
// inline design spent an attempt per lookup and only kept up with the animation because
// the blocking RPC itself stretched the pacing; measured 2026-08-12, the async version
// burned all three attempts in ~450 ms and every surface stayed uncropped. Six completed
// no-card measurements at >=250 ms spacing give ~1.5 s of coverage at worker speed.
#define TOAST_CROP_MAX_ATTEMPTS 6
#define TOAST_CROP_RETRY_MS     250
// Toast card-stability re-read (TcQueryCore, worker thread only, and ONLY after a first read
// that already carries the mid-slide asymmetry - a clean read is accepted with no wait): how
// long to wait before the second walk that says whether the card was moving. The slide-in
// moves the card tens of px per frame, so even one frame apart a travelling card reads
// differently; 50 ms (~3 frames) is enough to be sure and small against the 250 ms pacing.
#define TOAST_CROP_SETTLE_MS    50
// Menus only, LEFT/RIGHT only: back the measured horizontal crop off by this many px per side so
// the dom0 window's outer edge lands on the menu's OUTER rounded frame rather than the item-content
// (control-view) edge - the user wants the menu's own left/right border kept, not shaved, and said
// the vertical crop is already right (2026-09-03), so top/bottom are left exactly as measured.
// Toasts are NOT backed off at all: their card edge IS the visible edge. Clamped at 0.
#define TOAST_CROP_MENU_BORDER 4
// Crop-before-show: how many measurement attempts a toast/menu's map is DEFERRED for while its
// crop resolves (CropPending). Shorter than MAX_ATTEMPTS on purpose - once this many attempts
// have completed without a card the surface maps UNCROPPED (and the remaining attempts, up to
// MAX_ATTEMPTS, still land the crop async), so a slow/unmeasurable surface is hidden briefly,
// never for the full budget. Each attempt pokes a re-examination (TcApplyResult) so the defer
// releases within ~attempts x measurement-time, not the 2 s resync interval.
#define TOAST_CROP_DEFER_ATTEMPTS 3

// XAML depth to search for the card. 4 covers the measured toast tree; Start's card sits
// near its root. Deeper costs cross-process RPC for no gain.
#define TOAST_CROP_MAX_DEPTH 6

#define TOAST_CROP_CACHE_SIZE 16
#define TOAST_PID_CACHE_SIZE  8

extern DWORD g_MinWindowWidth;  // main.c
extern DWORD g_MinWindowHeight; // main.c
BOOL HasFlags(DWORD value, DWORD flags); // main.c

// Delay before the one-shot confirmation re-measure of a resolved toast crop. Long enough for a
// toast to finish laying out (text wrap, late image), short enough that a corrected crop lands
// while the toast is still on screen. It runs AFTER the map, so it costs nothing before show.
#define TOAST_CROP_CONFIRM_MS 500

typedef struct _TOAST_CROP_ENTRY
{
    HWND      Window;
    DWORD     RawWidth;
    DWORD     RawHeight;
    RECT      Insets;
    BOOL      Resolved;   // measured, or retries exhausted - no more UIA for this key
    UINT      Attempts;
    ULONGLONG RetryAt;    // GetTickCount64() before which no further UIA call is made
    LONG      RetryGen;   // g_TcChangeGen when RetryAt was armed; a newer gen releases the pacing
    // CONFIRMATION PASS (owner-observed 2026-09-06: a "back up your pc" toast CUT AT THE BOTTOM).
    // Resolving latches the FIRST non-zero measurement for this (hwnd, size) key and never looks
    // again - so a card still laying out inside an ALREADY-FINAL window rect is latched
    // undersized for the rest of its life. Measured on the rig, same hwnd, two applies:
    //     toast card in 396x272 window, insets l=16 t=30 r=16 b=13   (card 364x229)
    //     toast card in 396x397 window, insets l=16 t=30 r=16 b=125  (card 364x242)
    // the window had reached 397 while the card was still 242 tall, so b=125 cropped ~112 px of
    // finished card away. The existing race guard only rejects a measurement whose WINDOW RECT
    // moved; growth of the CARD inside a stationary window is invisible to it.
    // So: one delayed re-measure per resolved toast, and it may only ever make the card BIGGER
    // (insets element-wise smaller). Cards grow as they lay out; they do not shrink - so an
    // enlarge-only rule cannot introduce new cutting, which is what makes this safe to ship.
    ULONGLONG ConfirmAt;      // when the confirmation re-measure becomes due (0 = none pending)
    BOOL      ConfirmQueued;  // one-shot: the confirmation has been requested
    ULONGLONG LastUse;    // g_TcClock stamp, for eviction when the cache is full
} TOAST_CROP_ENTRY;

typedef struct _TOAST_PID_ENTRY
{
    DWORD     ProcessId;
    SHELL_SURFACE_KIND Kind;   // which g_TcShellHostImages entry matched (None = no match)
    BOOL      SearchApp;       // the match was SearchApp.exe, Windows 10's search host
    ULONGLONG LastUse;
} TOAST_PID_ENTRY;

static INIT_ONCE g_TcInitOnce = INIT_ONCE_STATIC_INIT;

// Guards everything below. GetWindowData() runs on both the window-event thread and the
// main loop, so the module cannot rely on the caller's g_csWatchedWindows; taking our own
// lock inside theirs is safe because nothing here ever calls back into main.c.
static CRITICAL_SECTION g_TcLock;

static BOOL g_TcDisabled = FALSE;
static BOOL g_TcForced = FALSE;         // registry insets replace the UIA measurement
static RECT g_TcForcedInsets;

// LRU clock, shared by the slot cache and the last-good table below.
static ULONGLONG g_TcClock = 0;

// Last-good insets per window (STICKY CROP). A shell surface's card margins are stable
// across moves and minor size changes, but the async UIA measurement is flaky (pre-XAML
// timing, cross-process RPC races) and a fresh measure can spuriously find no card - which
// used to drop an ALREADY-CROPPED, now WM-managed Start back to uncropped, announcing its
// full transparent-shadow-margined window whose margins composite the desktop behind it
// (user-reported 2026-08-12: "a peek into the underlying desktop"). Once we have seen a
// card for a window we keep those insets and fall back to them whenever a later measure
// yields nothing, so a managed shell surface is never announced uncropped. Keyed by hwnd,
// LRU like the slot cache. g_TcLock held.
static struct { HWND Window; RECT Insets; ULONGLONG LastUse; } g_TcLastGood[TOAST_PID_CACHE_SIZE];

// START'S MARGIN CROPS WINDOWS 11'S SEARCH VIEW. The search view has no reliable card of its own (ToastCropLookup's
// no-rule branch: UIA finds a 728x32 sliver), but it is the same flyout as Start - Windows swaps one for the other on
// typing - and draws the same shadow margin. Start's measured margin is 13 on every side on 26300 and 12 on 25H2; the
// search view's own pixels showed 12/13/12/12 on 25H2 (row 29 p51), and on 26300 its raw window IS Start's,
// (2131,502) 858x890 (p53). So the search view takes Start's last resolved insets at creation, cropped before its
// first MAP: cropping it after the MAP (ead299a, reverted 4bd985e) made dom0 jump it 200-285 px. g_TcLock held.
static RECT g_TcStartInsets;
static BOOL g_TcStartInsetsValid;

static void TcRememberLastGood(IN HWND window, IN const RECT* insets)
{
    int victim = 0;
    for (int i = 0; i < (int)RTL_NUMBER_OF(g_TcLastGood); i++)
    {
        if (g_TcLastGood[i].Window == window)  { victim = i; goto set; }
        if (g_TcLastGood[i].LastUse < g_TcLastGood[victim].LastUse) victim = i;
    }
set:
    g_TcLastGood[victim].Window = window;
    g_TcLastGood[victim].Insets = *insets;
    g_TcLastGood[victim].LastUse = ++g_TcClock;
}

// TRUE and fills *insets if we have a remembered card for this window. g_TcLock held.
static BOOL TcRecallLastGood(IN HWND window, OUT RECT* insets)
{
    for (int i = 0; i < (int)RTL_NUMBER_OF(g_TcLastGood); i++)
        if (g_TcLastGood[i].Window == window &&
            (g_TcLastGood[i].Insets.left || g_TcLastGood[i].Insets.top ||
             g_TcLastGood[i].Insets.right || g_TcLastGood[i].Insets.bottom))
        {
            *insets = g_TcLastGood[i].Insets;
            g_TcLastGood[i].LastUse = ++g_TcClock;
            return TRUE;
        }
    return FALSE;
}

static IUIAutomation* g_TcUia = NULL;   // created on first use, kept for the process life
// SIGNAL-DRIVEN RETRY. TOAST_CROP_RETRY_MS paces re-measurement, and that pacing WAS the menu
// latency: a deferred menu absorbed up to two 250 ms ticks doing nothing, and the measured
// held_ms histogram was visibly quantised to that grid (203/250/296/422/500/656...). The pacing
// cannot simply be shortened - the attempt BUDGET exists because the XAML tree is often not
// populated on the first look, and burning all attempts in ~450 ms is the old bug where every
// surface stayed uncropped. So keep the budget, and drive the RETRY off a real signal instead of
// a clock: the agent already receives WinEvents for these windows and bumps this generation, and
// a slot whose last attempt predates the current generation may retry AT ONCE. The timer remains
// only as the no-signal floor.
static volatile LONG g_TcChangeGen = 0;

void CropNoteWindowChanged(void)
{
    InterlockedIncrement(&g_TcChangeGen);
}

static TOAST_CROP_ENTRY g_TcCache[TOAST_CROP_CACHE_SIZE];
static TOAST_PID_ENTRY g_TcPidCache[TOAST_PID_CACHE_SIZE];
// ---- async measurement worker ----
//
// Every UIA call is a synchronous cross-process RPC into a shell host process, bounded
// only by the 500 ms connection timeout - and ToastCropLookup used to make it INLINE on
// the single WatchForEvents thread, which also dispatches MSG_MOTION/MSG_BUTTON/
// MSG_CONFIGURE. One busy shell process therefore stalled input and window tracking for
// hundreds of ms per attempt (adversarially verified 2026-08-12), felt as "all windows
// react weirdly to drag" whenever a toast/Start surface had an unresolved slot. The
// measurement now runs on this dedicated thread, which owns its own IUIAutomation
// instance and holds NO shared lock during the RPC; the tracking path only ever reads
// the cache. Until the worker resolves a slot the window is announced uncropped - the
// same fail-soft the module already had for a failed measurement.
#define TC_QUEUE_SIZE 8
#define TC_REQ_MEASURE  0
#define TC_REQ_IDENTITY 1
#define TC_REQ_FOCUS    2
typedef struct _TC_QUERY_REQ
{
    HWND  Window;
    // Slot identity, which is NOT the window for a menu - see TcCacheKey. Window stays the real
    // HWND because the UIA measurement must run against the actual live window.
    HWND  CacheKey;
    RECT  Raw;
    DWORD RawWidth;
    DWORD RawHeight;
    TC_RULE Rule;    // decided at enqueue time from the crop gate's classification (TcQueryCore)
    // TC_REQ_MEASURE: a crop measurement. TC_REQ_IDENTITY: an identity read for the toast hold (toasthold.c) -
    // the worker hands the read to TcReadCardTexts and the texts to ToastHoldApplyIdentity. TC_REQ_FOCUS: a
    // focused-element read after a click on the banner (ToastCropRequestFocusRead). The last two touch no
    // crop slot; Raw/Rule unused.
    int   Kind;
    LONG  Incarnation;   // identity reads: the requester's incarnation, handed back with the reading
    BOOL  Valid;
} TC_QUERY_REQ;

static TC_QUERY_REQ g_TcQueue[TC_QUEUE_SIZE];   // guarded by g_TcLock
static HANDLE g_TcWorkQueued = NULL;             // auto-reset, signaled on enqueue
static HANDLE g_TcWorkerThread = NULL;
static BOOL   g_TcWorkerOk = FALSE;              // FALSE -> fall back to the inline query

static DWORD WINAPI TcWorkerThread(IN void* param);

// COM is per thread, so this tracks the calling thread, not the module.
static __declspec(thread) BOOL g_TcComReady = FALSE;

// CLSID_CUIAutomation / IID_IUIAutomation live in uuid.lib. Defining them here instead
// keeps the agent's link line free of an ordering assumption about a library it does not
// otherwise need.
static const CLSID g_TcClsidUIAutomation =
    { 0xff48dba4, 0x60ef, 0x4201, { 0xaa, 0x87, 0x54, 0x10, 0x3e, 0xef, 0x59, 0x4e } };
static const IID g_TcIidUIAutomation =
    { 0x30cbe57d, 0xd9d0, 0x452a, { 0xab, 0x13, 0x7a, 0xc5, 0xac, 0x48, 0x25, 0xee } };
// CUIAutomation8 / IUIAutomation2 exist only so the cross-process calls can be given a
// DEADLINE. Every UIA call below is a synchronous RPC into ShellExperienceHost; without a
// timeout a hung or suspended shell process would block the window-tracking pass, turning a
// cosmetic crop into a frozen desktop - the exact failure class the vchan work just removed
// from the send path. Absent on very old builds, hence the fallback to plain CUIAutomation.
static const CLSID g_TcClsidUIAutomation8 =
    { 0xe22ad333, 0xb25f, 0x460c, { 0x83, 0xd0, 0x05, 0x81, 0x10, 0x73, 0x95, 0xc9 } };
static const IID g_TcIidUIAutomation2 =
    { 0x34723aff, 0x0c9d, 0x49d0, { 0x98, 0x96, 0x7a, 0xb5, 0x2d, 0xf8, 0xcd, 0x8a } };

// TOAST_CROP_UIA_TIMEOUT_MS now lives in toastcrop.h: main.c derives the crop-before-show budget
// from it, and the two MUST NOT drift apart (they did, and the budget lost - see the header).

// NOTE: the card is no longer identified by class name. FlexibleToastView/ToastView were the
// names on one build for one surface; TcFindCardRect finds the card geometrically instead, which
// is what makes the same code fix the 25H2 Start menu. The registry escape hatch in toastcrop.h
// remains for the case where even the geometric rule picks wrong on some future shell.

// Every shell surface that draws its own shadow INSIDE its window rect. Measured on the guests
// 2026-08-11: a ShellExperienceHost toast announces 396x332 for a 364x289 card, and on 25H2 a
// StartMenuExperienceHost Start menu announces 858x890 for an 832x874 card (13/3/13/13). On 24H2
// the same Start menu had NO margin - which is the whole reason this cannot be a table of
// constants: the same surface gains a shadow between Windows builds.
static const WCHAR* const g_TcShellHostImages[] = {
    L"ShellExperienceHost.exe",       // notification banners, Action Center
    L"StartMenuExperienceHost.exe",   // Start menu (25H2 shadow margin)
    L"SearchHost.exe",                // search flyout, same XAML shell
    L"SearchApp.exe",                 // Windows 10's search host: the box and results of Start's search view
};
static const WCHAR g_TcToastWindowClass[] = L"Windows.UI.Core.CoreWindow";

static BOOL WINAPI TcInitOnceCallback(PINIT_ONCE initOnce, PVOID parameter, PVOID* context)
{
    UNREFERENCED_PARAMETER(initOnce);
    UNREFERENCED_PARAMETER(parameter);
    UNREFERENCED_PARAMETER(context);

    InitializeCriticalSection(&g_TcLock);

    WCHAR moduleName[CFG_MODULE_MAX];
    DWORD value;

    if (ERROR_SUCCESS == CfgGetModuleName(moduleName, RTL_NUMBER_OF(moduleName)))
    {
        if (ERROR_SUCCESS == CfgReadDword(moduleName, REG_CONFIG_TOASTCROP_DISABLE_VALUE, &value, NULL))
            g_TcDisabled = (value != 0);

        if (ERROR_SUCCESS == CfgReadDword(moduleName, REG_CONFIG_TOASTCROP_LEFT_VALUE, &value, NULL))
        {
            g_TcForcedInsets.left = (LONG)value;
            g_TcForced = TRUE;
        }
        if (ERROR_SUCCESS == CfgReadDword(moduleName, REG_CONFIG_TOASTCROP_TOP_VALUE, &value, NULL))
        {
            g_TcForcedInsets.top = (LONG)value;
            g_TcForced = TRUE;
        }
        if (ERROR_SUCCESS == CfgReadDword(moduleName, REG_CONFIG_TOASTCROP_RIGHT_VALUE, &value, NULL))
        {
            g_TcForcedInsets.right = (LONG)value;
            g_TcForced = TRUE;
        }
        if (ERROR_SUCCESS == CfgReadDword(moduleName, REG_CONFIG_TOASTCROP_BOTTOM_VALUE, &value, NULL))
        {
            g_TcForcedInsets.bottom = (LONG)value;
            g_TcForced = TRUE;
        }
    }

    // Logged unconditionally: a captured log must state which condition produced it, the
    // same reason perf.c logs its switches whether or not they are on.
    if (g_TcDisabled)
        LogInfo("QGATOASTCROP off (ToastCropDisable)");
    else if (g_TcForced)
        LogInfo("QGATOASTCROP on, forced insets l=%d t=%d r=%d b=%d",
            g_TcForcedInsets.left, g_TcForcedInsets.top, g_TcForcedInsets.right, g_TcForcedInsets.bottom);
    else
        LogInfo("QGATOASTCROP on, measuring with UIA (toast rule=raw-union, menu rule=control-union, start rule=raw-union)");

    // The async measurement worker. If it cannot start, lookups fall back to the inline
    // synchronous query - the crop still works, only with the old stall risk, and the log
    // says so once.
    if (!g_TcDisabled && !g_TcForced)
    {
        g_TcWorkQueued = CreateEvent(NULL, FALSE, FALSE, NULL);
        if (g_TcWorkQueued)
            g_TcWorkerThread = CreateThread(NULL, 0, TcWorkerThread, NULL, 0, NULL);
        g_TcWorkerOk = (g_TcWorkerThread != NULL);
        if (!g_TcWorkerOk)
            LogWarning("QGATOASTCROP worker unavailable (%lu) - measurements stay inline",
                GetLastError());
    }

    return TRUE;
}

// Warm the crop subsystem up front. It used to initialise lazily ON THE FIRST MENU - the log
// shows TcInitOnceCallback and TcCreateAutomation (~130 ms of COM/UIA setup) running right when
// the user opens their first menu, which is precisely the one the owner reported as mapped
// before render and before crop while later menus were fine. Paying it at startup costs nothing
// visible and takes the cold path off the first menu.
static void TcInit(void);

void CropWarmUp(void)
{
    TcInit();
}

static void TcInit(void)
{
    InitOnceExecuteOnce(&g_TcInitOnce, TcInitOnceCallback, NULL, NULL);
}

// COM is per thread and the agent's threads never initialize it for themselves, so the
// first UIA call on each thread does. Never uninitialized: the automation object outlives
// any single query.
static BOOL TcEnsureCom(void)
{
    if (g_TcComReady)
        return TRUE;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    // RPC_E_CHANGED_MODE means the thread already lives in an STA - COM is usable, it is
    // just not ours to configure.
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE)
    {
        LogWarning("CoInitializeEx failed: 0x%x, no toast crop on this thread", hr);
        return FALSE;
    }

    g_TcComReady = TRUE;
    return TRUE;
}

// Creates a fresh automation object for the calling thread. No shared state touched, so
// no lock is needed; the worker owns its instance outright.
static IUIAutomation* TcCreateAutomation(void)
{
    IUIAutomation* uia = NULL;

    // Preferred path: CUIAutomation8 gives an IUIAutomation2 whose connection/transaction
    // timeouts bound every later call. If anything about it fails, fall through to the plain
    // object rather than losing the crop entirely.
    IUIAutomation2* uia2 = NULL;
    HRESULT hr = CoCreateInstance(&g_TcClsidUIAutomation8, NULL, CLSCTX_INPROC_SERVER,
        &g_TcIidUIAutomation2, (void**)&uia2);
    if (SUCCEEDED(hr) && uia2)
    {
        // Best-effort: a build that rejects the property still gives a usable object.
        HRESULT hrConn = IUIAutomation2_put_ConnectionTimeout(uia2, TOAST_CROP_UIA_TIMEOUT_MS);
        HRESULT hrTx = IUIAutomation2_put_TransactionTimeout(uia2, TOAST_CROP_UIA_TIMEOUT_MS);

        hr = IUIAutomation2_QueryInterface(uia2, &g_TcIidUIAutomation, (void**)&uia);
        IUIAutomation2_Release(uia2);

        if (SUCCEEDED(hr) && uia)
        {
            LogInfo("TOASTCROP UIA ready with %u ms timeouts (conn=0x%x, tx=0x%x)",
                (unsigned)TOAST_CROP_UIA_TIMEOUT_MS, hrConn, hrTx);
            return uia;
        }

        uia = NULL;
        LogWarning("TOASTCROP QueryInterface(IUIAutomation) failed: 0x%x, retrying untimed", hr);
    }

    // Fallback: no deadline available. Still bounded in practice by the retry cap, and a crop
    // that never happens is better than a toast that never appears.
    LogWarning("TOASTCROP CUIAutomation8 unavailable (0x%x) - falling back to untimed UIA", hr);
    hr = CoCreateInstance(&g_TcClsidUIAutomation, NULL, CLSCTX_INPROC_SERVER,
        &g_TcIidUIAutomation, (void**)&uia);
    if (FAILED(hr) || !uia)
    {
        // Not an error for the agent: without UIA the toast is announced uncropped, which
        // is what it does today.
        LogWarning("CoCreateInstance(CUIAutomation) failed: 0x%x, toasts stay uncropped", hr);
        uia = NULL;
    }

    return uia;
}

// g_TcLock must be held.
static IUIAutomation* TcGetAutomation(void)
{
    if (!g_TcUia)
        g_TcUia = TcCreateAutomation();
    return g_TcUia;
}

// Zeroes *insets unless they describe a plausible card inside a rawWidth x rawHeight
// window. Zero insets are the module's fail-soft output, never a rejection.
static void TcValidateInsets(IN HWND window, IN LONG rawWidth, IN LONG rawHeight, IN OUT RECT* insets)
{
    if (insets->left < 0 || insets->top < 0 || insets->right < 0 || insets->bottom < 0)
    {
        ZeroMemory(insets, sizeof(*insets));
        return;
    }

    LONG width = rawWidth - insets->left - insets->right;
    LONG height = rawHeight - insets->top - insets->bottom;

    if (rawWidth <= 0 || rawHeight <= 0 || width <= 0 || height <= 0)
    {
        ZeroMemory(insets, sizeof(*insets));
        return;
    }

    // FLOOR GUARD. AddWindow drops an override-redirect window below g_MinWindow* on
    // purpose (Win11 Alt-nav keytip badges - main.c:1282-1295, "not appearing beats
    // appearing wrong"). That drop must stay exactly as it is and must stay UNREACHABLE
    // from here: a crop may never turn a visible toast into a dropped one.
    LONG floorWidth = (LONG)g_MinWindowWidth;
    LONG floorHeight = (LONG)g_MinWindowHeight;
    if (floorWidth < TOAST_CROP_FLOOR_WIDTH)
        floorWidth = TOAST_CROP_FLOOR_WIDTH;
    if (floorHeight < TOAST_CROP_FLOOR_HEIGHT)
        floorHeight = TOAST_CROP_FLOOR_HEIGHT;

    if (width < floorWidth || height < floorHeight)
    {
        LogWarning("0x%x: cropped size %dx%d below the %dx%d floor, leaving the toast uncropped",
            window, width, height, floorWidth, floorHeight);
        ZeroMemory(insets, sizeof(*insets));
        return;
    }

    // The ratio guard protects NORMAL-SIZE hosts (a toast banner whose UIA hit was some
    // inner element). It must NOT apply to a workarea-sized host: 25H2's Start card is
    // 858x874 inside a 5120x1384 window - 17% of the width - and rejecting that re-creates
    // the fullscreen white Start window (measured 2026-08-12). For oversize hosts (>=90%
    // of the guest screen in either dimension) the protection is the absolute floor above
    // plus a stricter one: a card that small inside a huge host would be a mismeasure.
    BOOL oversizeHost = (g_ScreenWidth > 0 && g_ScreenHeight > 0 &&
        ((ULONG)rawWidth * 100 >= g_ScreenWidth * 90UL ||
         (ULONG)rawHeight * 100 >= g_ScreenHeight * 90UL));

    if (oversizeHost)
    {
        if (width < 300 || height < 200)
        {
            LogWarning("0x%x: card %dx%d too small for a %dx%d host - mismeasure, leaving uncropped",
                window, width, height, rawWidth, rawHeight);
            ZeroMemory(insets, sizeof(*insets));
        }
        return;
    }

    if (width * 100 < rawWidth * TOAST_CROP_MIN_PERCENT ||
        height * 100 < rawHeight * TOAST_CROP_MIN_PERCENT)
    {
        // The continuation literal carries its own L, like the split formats in perf.c:
        // the log macro only prefixes the first one.
        LogWarning("0x%x: cropped size %dx%d is under %d%% of the %dx%d window - measured the "
            L"wrong element, leaving the toast uncropped",
            window, width, height, TOAST_CROP_MIN_PERCENT, rawWidth, rawHeight);
        ZeroMemory(insets, sizeof(*insets));
        return;
    }
}

// Depth-limited walk that feeds every descendant's bounding rect into `acc` (toastcrop-pick.h),
// which keeps the union of the qualifiers ("fully inside `raw` and strictly smaller than it in
// both dimensions") - the card - and, for the log only, the single largest one. The caller
// picks the view per surface (TcQueryCore). Returns TRUE iff at least one element qualified.
//
// Why the union and not the largest (all measured live):
//   * WinUI MENU body (Microsoft.UI.Content.PopupWindowSiteBridge, 2026-09-03): no single
//     element is the card - its MenuFlyoutPresenter spans the full window HEIGHT, so it is not
//     strictly smaller and is excluded, and the largest element that IS strictly smaller is one
//     menu ROW (a card 90% wide but 10% tall, an absurd bottom inset the guard rejected, so the
//     body stayed uncropped and its transparent bottom shadow rendered as a black band in dom0:
//     single B=287 rejected, union B=22 accepted). The UNION of the rows is the drawn extent.
//   * Shell TOAST (Windows.UI.Core.CoreWindow): one card is one element, 364x157 (insets
//     16/30/16/13), containing all its content, so the union is that card; a STACK is several
//     equal cards in the one window (win11r 26300, 2026-11-24: 3 cards, union 364x495), where the
//     largest tied and kept the oldest card and cut the newest toast off (TOASTSTACKNOTSHOWN).
//     The ~214-wide cut of 2026-09-06 was the CONTROL view's union, without the card element.
// The shadow contains no elements so it never qualifies, and a full-window-spanning container
// is excluded by the strict-smaller test, so the union can never wash out to the whole window.
//
// Depth is capped because this walks a live XAML tree over cross-process RPC: the toast tree is
// 4 levels deep, Start's is deeper but its card is near the root, and an unbounded walk on a
// pathological tree would cost exactly the per-frame stall the timeouts exist to prevent.
// `cardsOnly` (the toast rule): only an element whose AutomationId is a card id (TiIsCardAutomationId:
// NormalToastView*, PriorityToastView*) is accumulated, and every other qualifying element is counted
// in *others. Without it a walk that reached the card's children before the card itself qualified -
// 49 ms after the window was created, run 45353589359 10:32:27.515 - returned their union
// (32/33/23/29, the card being 16/30/16/13): a rect the plausibility guard passes, mapped overcropped
// until the confirmation re-measure grew it 3.4 s later (TOASTUNIONOFCHILDREN).
static BOOL TcFindCardRect(IN IUIAutomationTreeWalker* walker, IN IUIAutomationElement* element,
    IN RECT raw, IN int depth, IN ULONGLONG deadline, IN BOOL cardsOnly, IN OUT int* others, IN OUT TC_CARD_ACC* acc)
{
    IUIAutomationElement* child = NULL;
    BOOL found = FALSE;

    // The walker is CALLER-OWNED (control view preferred, raw view as fallback - see
    // TcQueryCore). Passing it in, rather than creating a RawViewWalker here at every node,
    // is what lets the caller pick the view: the raw view includes a structural padding
    // container ~5 px outside the drawn card, which left a thin black strip along the crop.
    if (!walker || depth > TOAST_CROP_MAX_DEPTH)
        return FALSE;

    // Whole-walk deadline: the depth cap bounds the tree SHAPE but not the RPC time - a
    // busy shell host can take the full per-call timeout at every node. Past the deadline
    // the walk stops taking new RPCs and reports whatever it has; the attempt then counts
    // against the retry cap like any other miss.
    if (GetTickCount64() > deadline)
        return FALSE;

    if (FAILED(IUIAutomationTreeWalker_GetFirstChildElement(walker, element, &child)) || !child)
        return FALSE;

    while (child)
    {
        IUIAutomationElement* next = NULL;
        RECT r;

        if (SUCCEEDED(IUIAutomationElement_get_CurrentBoundingRectangle(child, &r)))
        {
            // Qualification and both accumulations live in toastcrop-pick.h so the rule is
            // unit-tested offline; this loop only supplies rects in walk order (a node
            // before its children, which is what makes the largest-on-tie the container).
            if (!cardsOnly)
            {
                if (TcCardAccumulate(raw, r, acc))
                    found = TRUE;
            }
            else if (TcCardQualifies(raw, r))
            {
                BSTR aid = NULL;
                if (SUCCEEDED(IUIAutomationElement_get_CurrentAutomationId(child, &aid)) && TiIsCardAutomationId(aid))
                {
                    if (TcCardAccumulate(raw, r, acc))
                        found = TRUE;
                }
                else if (others)
                {
                    (*others)++;
                }
                if (aid)
                    SysFreeString(aid);
            }
        }

        if (TcFindCardRect(walker, child, raw, depth + 1, deadline, cardsOnly, others, acc))
            found = TRUE;

        if (FAILED(IUIAutomationTreeWalker_GetNextSiblingElement(walker, child, &next)))
            next = NULL;
        IUIAutomationElement_Release(child);
        child = next;
    }

    return found;
}

// The measurement itself, against a CALLER-OWNED automation object. Holds no module lock:
// every call in here is a synchronous cross-process RPC that can take up to the UIA
// timeout, and holding g_TcLock across it would stall the tracking path's cache reads for
// exactly as long - the main-thread stall this module must never cause.
//
// `menu` selects the card rule PER SURFACE (the whole reason this parameter exists):
//   menu  -> CONTROL view first (raw view fallback) + UNION of the qualifiers. Byte-for-byte the
//            2026-09-03 behaviour that removed the WinUI menu edge strips (windowing.md); a menu
//            body has no single card element (TcFindCardRect header), and the raw view carries a
//            structural padding container ~5 px outside the drawn menu card (measured 2026-09-03:
//            raw union L=11 R=11 B=19 vs control L=16 R=16 B=22 = the visible card).
//   toast -> RAW view + the UNION of every qualifier (2026-11-24; the single LARGEST before). A
//            banner STACKS toasts as several equal cards in one window, which is normal and
//            required (owner 2026-11-24, docs/ADR-toasts.md 13): the union is every card (measured
//            win11r 26300: 3 cards 364x157 at x=4740, union 364x495), where the largest tied and kept
//            the oldest card. On one card the union is that card (every child ends inside it). The
//            CONTROL view's union cut a toast to ~214 wide (2026-09-06) because the card element is
//            absent there - hence the raw view, which also carries no padding container on a toast.
//   start -> RAW view + the UNION of every qualifier. On 26H2 (26300, measured 2026-11-19) no
//            element spans the card: the largest is an inner pane whose rect changes per opening
//            (insets t=77 b=77, then t=72 b=13) and cut off the search box and the account bar,
//            while the raw union was 13/29/13/13 against a card whose pixels start 13 px in on
//            every side (16 px of padding above the search box is the only part still cropped).
//            The union contains the largest, so where the largest is the card (25H2, 2026-08-11)
//            the union cannot crop more than the largest did.
//
// `settle`: TRUE on the worker thread, where the toast path may SLEEP briefly and re-walk to
// confirm the card is at rest (the slide-in race, see below); FALSE on the inline fallback,
// which runs on the tracking thread and must never wait.
static ULONG TcQueryCore(IN IUIAutomation* uia, IN HWND window, IN RECT raw, IN TC_RULE rule, IN BOOL settle,
    OUT RECT* insets)
{
    IUIAutomationElement* windowElement = NULL;
    ULONG status = ERROR_NOT_FOUND;
    HRESULT hr;
    RECT cardRect = { 0, 0, 0, 0 };   // written by TcCardPick when the walk found a qualifier;
                                      // seeded explicitly so the compiler's flow analysis does not
                                      // see a maybe-uninitialized read on the two-walk path.

    ZeroMemory(insets, sizeof(*insets));

    hr = IUIAutomation_ElementFromHandle(uia, window, &windowElement);
    if (FAILED(hr) || !windowElement)
    {
        LogDebug("0x%x: ElementFromHandle failed: 0x%x", window, hr);
        status = ERROR_NOT_FOUND;
        goto end;
    }

    // Find the card GEOMETRICALLY, not by class name. Class names are undocumented XAML
    // internals that Microsoft renames and restructures between builds - keying on
    // FlexibleToastView worked for a notification banner and would never have matched the 25H2
    // Start menu, whose card has the identical problem (announced 858x890 for an 832x874 card,
    // measured 2026-08-11; on 24H2 the same menu had no margin at all). The qualifier ("fully
    // inside the window, strictly smaller in both dimensions") and the two selection rules are
    // in toastcrop-pick.h, where they are unit-tested offline (toastcrop_pick_test.c).
    // The TOAST rule adds one key that is not a class name: the element's AutomationId must be a card id
    // (TiIsCardAutomationId) - the non-localized id the identity read keys on as well (ADR-toasts 10,
    // measured on 10 and 11), so a walk that sees the card's children but not yet the card measures nothing.
    // Rule and view, decided once so the stability re-walk below mirrors the first walk exactly.
    BOOL useMenuRule = (rule == TcRuleMenu);
    BOOL usedControlView = FALSE;   // which view the accepted first walk came from
    {
        TC_CARD_ACC acc;
        const WCHAR* ruleName = (rule == TcRuleMenu) ? L"menu:control-union"
                              : (rule == TcRuleStart ? L"start:raw-union" : L"toast:raw-union");
        const WCHAR* view = L"raw";
        // 2 s covers a healthy walk (4-6 levels, tens of RPCs) many times over while
        // bounding a pathological one to a small multiple of the per-call timeout.
        ULONGLONG deadline = GetTickCount64() + 2000;
        IUIAutomationTreeWalker* walker = NULL;
        BOOL found = FALSE;
        int others = 0;   // toast rule: qualifying elements that are not a card

        TcCardAccInit(&acc);

        if (useMenuRule)
        {
            // MENU RULE: control view first, raw view only if the control view finds nothing
            // (a surface whose card is raw-only still crops - the pre-2026-09-03 behaviour, so
            // nothing can regress below what it cropped to then).
            if (SUCCEEDED(IUIAutomation_get_ControlViewWalker(uia, &walker)) && walker)
            {
                found = TcFindCardRect(walker, windowElement, raw, 0, deadline, FALSE, NULL, &acc);
                IUIAutomationTreeWalker_Release(walker);
                walker = NULL;
                view = L"control";
                usedControlView = found;
            }
            if (!found)
            {
                TcCardAccInit(&acc);
                deadline = GetTickCount64() + 2000;
                view = L"raw";
                usedControlView = FALSE;
                if (SUCCEEDED(IUIAutomation_get_RawViewWalker(uia, &walker)) && walker)
                {
                    found = TcFindCardRect(walker, windowElement, raw, 0, deadline, FALSE, NULL, &acc);
                    IUIAutomationTreeWalker_Release(walker);
                    walker = NULL;
                }
            }
        }
        else
        {
            // TOAST and START RULES: the raw view and the union; the rule name is the log's. The
            // toast rule unions CARD elements only (see TcFindCardRect).
            if (SUCCEEDED(IUIAutomation_get_RawViewWalker(uia, &walker)) && walker)
            {
                found = TcFindCardRect(walker, windowElement, raw, 0, deadline, rule == TcRuleToast, &others, &acc);
                IUIAutomationTreeWalker_Release(walker);
                walker = NULL;
            }
        }

        if (!found || !TcCardPick(&acc, &cardRect))
        {
            // Expected while the XAML tree is still being built; the caller retries a bounded
            // number of times and then leaves the window uncropped.
            if (others > 0)
                LogInfo("QGATOASTNOCARD 0x%x: %d element(s) inside the %dx%d window, no card (NormalToastView*/PriorityToastView*) yet - not measured, retried",
                    window, others, raw.right - raw.left, raw.bottom - raw.top);
            else
                LogDebug("0x%x: no card element yet (rule=%s view=%s)", window, ruleName, view);
            status = ERROR_NOT_FOUND;
            goto end;
        }

        // One line per completed walk that found something, carrying BOTH candidates: a field
        // log then shows which rule picked what and what the other rule would have picked,
        // without a second build. Debug: per measurement, not per frame, shell surfaces only.
        LogDebug("0x%x: card walk rule=%s view=%s qualifiers=%d largest=(%d,%d) %dx%d union=(%d,%d) %dx%d in raw (%d,%d) %dx%d",
            window, ruleName, view, acc.Count,
            acc.Largest.left, acc.Largest.top,
            acc.Largest.right - acc.Largest.left, acc.Largest.bottom - acc.Largest.top,
            acc.Union.left, acc.Union.top,
            acc.Union.right - acc.Union.left, acc.Union.bottom - acc.Union.top,
            raw.left, raw.top, raw.right - raw.left, raw.bottom - raw.top);
    }

    // NOTE: cardRect is filled by TcCardPick above. There is deliberately no
    // get_CurrentBoundingRectangle call here: `card` is never assigned any more, and calling
    // through it crashed the agent with an access violation at address 0 on every startup
    // (measured on win11-fresh 2026-08-11 - the guest crash-looped, one agent log every ~6 s,
    // and dom0 lost every window of the qube). It compiled cleanly, which is precisely why an
    // artefact must be run on a guest before it is called working.

    // The card rect and `raw` were sampled at DIFFERENT times, and the toast slide-in is a
    // POSITION-ONLY animation - so the window may have moved between the two reads, and the
    // difference would then be latched as a permanent inset keyed by (hwnd, size), silently
    // cropping the wrong part of the card for the rest of its life. Re-read the window rect
    // and discard the measurement unless it is unchanged; a discarded attempt just becomes
    // another bounded retry, and the toast stays uncropped in the meantime.
    {
        // GetRealWindowRect, not GetWindowRect: `raw` is built by the caller from the tracked
        // X/Y/Width/Height, which come from GetRealWindowRect. Comparing against a different
        // rect source would mismatch on every window that has a DWM frame trim and turn the
        // race guard into a permanent "never crop".
        RECT recheck;
        if (ERROR_SUCCESS != GetRealWindowRect(window, &recheck))
        {
            LogDebug("0x%x: GetRealWindowRect recheck failed", window);
            status = ERROR_NOT_FOUND;
            goto end;
        }
        if (recheck.left != raw.left || recheck.top != raw.top ||
            recheck.right != raw.right || recheck.bottom != raw.bottom)
        {
            LogDebug("0x%x: window moved during measurement ((%d,%d)-(%d,%d) -> (%d,%d)-(%d,%d)) - retrying",
                window, raw.left, raw.top, raw.right, raw.bottom,
                recheck.left, recheck.top, recheck.right, recheck.bottom);
            status = ERROR_NOT_FOUND;
            goto end;
        }
    }

    // UIA reports physical screen pixels while `raw` is the DPI-adjusted rect from
    // GetRealWindowRect. The two coincide at 100% scaling, which is what QWT guests run:
    // the agent drives the guest resolution to dom0's viewport, it does not scale it. At
    // any other scale the insets are off by that factor - bounded, and still filtered by
    // the plausibility guard below, so the failure mode stays "uncropped", never "clipped".
    insets->left = cardRect.left - raw.left;
    insets->top = cardRect.top - raw.top;
    insets->right = raw.right - cardRect.right;
    insets->bottom = raw.bottom - cardRect.bottom;

    // A card edge outside the window edge is not a crop, it is nothing to do on that side.
    if (insets->left < 0)
        insets->left = 0;
    if (insets->top < 0)
        insets->top = 0;
    if (insets->right < 0)
        insets->right = 0;
    if (insets->bottom < 0)
        insets->bottom = 0;

    // START'S MARGIN IS THE SAME ON EVERY SIDE, and UIA cannot see the card's own padding above its first child. On
    // 26300 the union starts at the search box: card at (2144,531) in an 858x890 window at (2131,502), insets
    // l=13 t=29 r=13, while the guest's own screen shows the card beginning 13 px in on the left, top and right - so
    // t=29 cut 16 px off the top of the card. Neither the top nor the bottom inset may exceed the larger side inset.
    if (rule == TcRuleStart)
    {
        const LONG side = insets->left > insets->right ? insets->left : insets->right;
        if (insets->top > side)
            insets->top = side;
        if (insets->bottom > side)
            insets->bottom = side;
    }

    // MID-SLIDE SIGNATURE (toasts, every path). The slide-in is a XAML translate of the card
    // INSIDE a window that does not move, so the window recheck above cannot see it - but a
    // single read can: a card caught sliding in from the right has its right margin already at
    // rest and its left margin far larger (l=209 r=1, l=53 r=1, l=105 r=1 measured 2026-09-06;
    // at rest 16/16). Such a read is REJECTED and retried, never latched - the rule and its
    // threshold live in toastcrop-pick.h, where the offline suite proves it fires on the
    // measured shapes and stays quiet on every resting card ever measured. Applies BEFORE the
    // plausibility guard on purpose: a mid-slide 186x173 passes the 40% floor, which is how it
    // shipped.
    //
    // FAST PATH FIRST. A clean, symmetric read is accepted HERE, with no wait and no second
    // walk: with client-area animation off (main.c SetShadowsMain) that is every toast, and the
    // crop must land as fast as it ever did - a toast is mapped uncropped first (its transparent
    // margin renders BLACK until the crop re-announces; SliceMapHold, which would hold the map,
    // is default-off), so every millisecond spent here is black border on the owner's screen.
    // An earlier revision re-walked UNCONDITIONALLY (Sleep 50 ms + a full UIA walk on every
    // toast) and measurably lengthened that flash for no benefit (owner, 2026-09-06).
    //
    // Only a read that already LOOKS mid-slide pays for the settle re-walk, and only on the
    // worker thread (`settle`; the inline fallback runs on the tracking thread, where a sleep
    // would stall input). The re-walk does not rescue the read - it is rejected either way -
    // it tells the log WHICH failure it was: a card that moved between the two walks is the
    // slide (expected on a managed image where the animation cannot be turned off); a card
    // that is stable yet asymmetric is a shape no toast has produced at rest, worth a look.
    if (rule != TcRuleMenu && TcInsetsMidSlide(raw.right - raw.left, insets))
    {
        const WCHAR* verdict = L"asymmetric (inline path, no settle read)";

        if (settle)
        {
            TC_CARD_ACC again;
            RECT cardAgain = { 0, 0, 0, 0 };
            IUIAutomationTreeWalker* walker = NULL;
            BOOL foundAgain = FALSE;

            Sleep(TOAST_CROP_SETTLE_MS);
            TcCardAccInit(&again);
            // Same view and rule as the accepted first walk, so only MOTION can make them differ.
            HRESULT hrw = usedControlView ? IUIAutomation_get_ControlViewWalker(uia, &walker)
                                          : IUIAutomation_get_RawViewWalker(uia, &walker);
            if (SUCCEEDED(hrw) && walker)
            {
                foundAgain = TcFindCardRect(walker, windowElement, raw, 0, GetTickCount64() + 2000, rule == TcRuleToast, NULL, &again);
                IUIAutomationTreeWalker_Release(walker);
                walker = NULL;
            }
            BOOL moved = !foundAgain || !TcCardPick(&again, &cardAgain) ||
                cardAgain.left != cardRect.left || cardAgain.top != cardRect.top ||
                cardAgain.right != cardRect.right || cardAgain.bottom != cardRect.bottom;
            verdict = moved ? L"card moved between two reads - SLIDING" : L"card stable yet asymmetric";
        }

        LogDebug("0x%x: insets l=%d r=%d asymmetric beyond %d px in a %dx%d window - %s, retrying",
            window, insets->left, insets->right, TOAST_CROP_MAX_LR_ASYMMETRY,
            raw.right - raw.left, raw.bottom - raw.top, verdict);
        ZeroMemory(insets, sizeof(*insets));
        status = ERROR_NOT_FOUND;
        goto end;
    }

    TcValidateInsets(window, raw.right - raw.left, raw.bottom - raw.top, insets);

    status = (insets->left || insets->top || insets->right || insets->bottom)
        ? ERROR_SUCCESS : ERROR_NOT_FOUND;

end:
    if (windowElement)
        IUIAutomationElement_Release(windowElement);
    return status;
}

// Public synchronous query - the fallback when the worker thread is unavailable, and the
// entry point external callers keep. Uses the shared automation object under g_TcLock.
ULONG ToastCropQuery(IN HWND window, IN RECT raw, IN TC_RULE rule, OUT RECT* insets)
{
    IUIAutomation* uia = NULL;
    ULONG status;

    if (!insets)
        return ERROR_INVALID_PARAMETER;

    ZeroMemory(insets, sizeof(*insets));

    TcInit();

    if (!TcEnsureCom())
        return ERROR_NOT_SUPPORTED;

    EnterCriticalSection(&g_TcLock);
    uia = TcGetAutomation();
    if (!uia)
    {
        LeaveCriticalSection(&g_TcLock);
        return ERROR_NOT_SUPPORTED;
    }
    // Inline = on the caller's (tracking) thread: no settle wait here.
    status = TcQueryCore(uia, window, raw, rule, FALSE, insets);
    LeaveCriticalSection(&g_TcLock);
    return status;
}

// g_TcLock must be held. Find-only counterpart of TcGetSlot: the worker must never
// resurrect a slot that ToastCropEvict cleared while its query was in flight.
// CROP-CACHE IDENTITY. A toast keeps its own window as the key: it is long-lived and its card
// grows as it lays out, so its measurement belongs to that instance.
//
// A MENU MUST NOT be keyed that way. A WinUI context menu is created FRESH on every open, so its
// HWND is new every time, every cache lookup missed, and every menu paid a full UIA measurement
// that cannot finish inside CROP_BEFORE_SHOW_TIMEOUT_MS. Measured on the rig 2026-09-11 (8 opens,
// instrumented build): every menu was released by the TIMEOUT arm at 656-734 ms (median 719) and
// therefore mapped UNCROPPED, with the shadow strip crop-before-show exists to remove. The hold
// cost ~700 ms and bought nothing.
//
// The insets are a property of the menu's CLASS and SIZE, not of the instance. The same run
// measured, identically on every repeat:
//     287x279 -> l=16 t=6 r=16 b=22          287x68 -> l=10 t=2 r=10 b=4
// So menus are keyed by class+size: the first menu of a given shape still measures, and every
// later one is an instant cache HIT - it maps immediately AND cropped, which is strictly better
// than the old behaviour on both axes. The synthetic key sets the top bit so it can never alias
// a real HWND, and size stays part of the key, so a different-shaped menu measures on its own.
static HWND TcCacheKey(IN const WINDOW_DATA* data)
{
    if (!data)
        return NULL;
    if (!IsMenuPopupWindow(data))
        return data->Handle;

    ULONGLONG h = 1469598103934665603ULL;             // FNV-1a over the class name
    for (const WCHAR* p = data->Class; *p; p++)
    {
        h ^= (ULONGLONG)*p;
        h *= 1099511628211ULL;
    }
    return (HWND)(ULONG_PTR)((h & 0x0000FFFFFFFFFFFFULL) | 0x8000000000000000ULL);
}

static TOAST_CROP_ENTRY* TcFindSlotLocked(IN HWND window, IN DWORD rawWidth, IN DWORD rawHeight)
{
    for (int i = 0; i < TOAST_CROP_CACHE_SIZE; i++)
    {
        if (g_TcCache[i].Window == window &&
            g_TcCache[i].RawWidth == rawWidth &&
            g_TcCache[i].RawHeight == rawHeight)
            return &g_TcCache[i];
    }
    return NULL;
}

// Applies one finished measurement to its slot, with exactly the resolution semantics the
// old inline path had. g_TcLock must NOT be held by the caller.
static void TcApplyResult(IN const TC_QUERY_REQ* req, IN const RECT* insets)
{
    BOOL resolvedNonZero = FALSE;
    BOOL attemptDone = FALSE;   // an attempt was processed on THIS call (drives the defer poke)
    BOOL startResolved = FALSE; // a Start card resolved, found or given up, on THIS call

    EnterCriticalSection(&g_TcLock);

    TOAST_CROP_ENTRY* slot = TcFindSlotLocked(req->CacheKey, req->RawWidth, req->RawHeight);
    if (slot && !slot->Resolved)
    {
        slot->Insets = *insets;
        attemptDone = TRUE;

        // The attempt is counted HERE, on a completed measurement - counting at lookup
        // time let event-driven lookups burn the whole budget before the XAML tree
        // could populate (see the constants above).
        slot->Attempts++;

        if (insets->left || insets->top || insets->right || insets->bottom)
        {
            slot->Resolved = TRUE;
            resolvedNonZero = TRUE;
        }
        else if (slot->Attempts >= TOAST_CROP_MAX_ATTEMPTS)
        {
            slot->Resolved = TRUE;
            // Info, not Debug: "measured N times and found no card" is the one line that
            // distinguishes a dead worker from a genuinely card-less surface in a field
            // log at default level.
            LogInfo("0x%x: no card measured for %ux%u after %u attempts, staying uncropped",
                req->Window, req->RawWidth, req->RawHeight, slot->Attempts);
        }
        startResolved = slot->Resolved && req->Rule == TcRuleStart;

        if (resolvedNonZero)
        {
            slot->ConfirmAt = GetTickCount64() + TOAST_CROP_CONFIRM_MS;   // see ConfirmAt
            TcRememberLastGood(req->Window, insets);
            if (req->Rule == TcRuleStart)
            {
                g_TcStartInsets = *insets;
                g_TcStartInsetsValid = TRUE;
            }
            LogInfo("0x%x: toast card in %ux%u window, insets l=%d t=%d r=%d b=%d",
                req->Window, req->RawWidth, req->RawHeight,
                insets->left, insets->top, insets->right, insets->bottom);
        }
    }
    else if (slot && slot->Resolved && slot->ConfirmQueued &&
             (insets->left || insets->top || insets->right || insets->bottom))
    {
        // CONFIRMATION result. ENLARGE-ONLY: accept it only where it reveals more card, never
        // where it would cut more. A confirmation that measures a SMALLER card is either the
        // toast collapsing on dismissal or a bad walk - neither is a reason to crop further.
        RECT n = *insets;
        if (n.left   > slot->Insets.left)   n.left   = slot->Insets.left;
        if (n.top    > slot->Insets.top)    n.top    = slot->Insets.top;
        if (n.right  > slot->Insets.right)  n.right  = slot->Insets.right;
        if (n.bottom > slot->Insets.bottom) n.bottom = slot->Insets.bottom;
        if (n.left != slot->Insets.left || n.top != slot->Insets.top ||
            n.right != slot->Insets.right || n.bottom != slot->Insets.bottom)
        {
            LogInfo("QGATOASTGROW 0x%x: card grew after the first measurement in the %ux%u window "
                L"- insets l=%d t=%d r=%d b=%d -> l=%d t=%d r=%d b=%d (the latched crop would have "
                L"cut the finished card)",
                req->Window, req->RawWidth, req->RawHeight,
                slot->Insets.left, slot->Insets.top, slot->Insets.right, slot->Insets.bottom,
                n.left, n.top, n.right, n.bottom);
            slot->Insets = n;
            TcRememberLastGood(req->Window, &n);
            attemptDone = TRUE;   // poke the tracking pass so the wider crop lands immediately
        }
    }

    LeaveCriticalSection(&g_TcLock);

    // Re-examine the surface after EVERY completed attempt, not just the final verdict. Two
    // reasons: (1) it lands the crop within one pass of a successful measurement rather than one
    // animation frame; (2) while a toast/menu is DEFERRED for crop-before-show, the deferred
    // window is otherwise only re-driven by the 2 s resync - poking here re-runs the tracking
    // pass (and thus the next measurement attempt, paced by RetryAt) so the defer resolves in
    // ~attempts x measurement-time and releases (mapped cropped, or uncropped once the defer
    // budget is spent) instead of stalling for seconds.
    // Queue THIS window, on every guest: a bare poke re-examines nothing unless a resync is due (rest-zero S4), and a
    // shell surface rejected while its card was unmeasured is not tracked at all, so nothing else re-examines it.
    // Measured on Windows 10 (row 29 p56, win10-p46): Start rejected "with no card" at 144428.348, card measured at
    // 144428.515, accepted at the next resync, 144430.482 - two seconds in which Start was on screen but untracked, so
    // its pixels were copied into the window beneath it.
    // A pending search close waits on exactly this Start card, so it is told before the pass that admits Start runs.
    if (startResolved)
        SearchCloseStartMeasured(req->Window);
    if (attemptDone)
        PokeWindowTrackingFor(req->Window);
}

// ---- the toast hold's identity read (toasthold.c owns the decision; THIS file owns every UIA call) ---

// Appends `src` to a bounded WCHAR buffer with a single space before it when non-empty.
static void TcAppendText(IN OUT WCHAR* dst, IN size_t cap, IN OUT size_t* len, IN const WCHAR* src, IN size_t srcLen)
{
    if (!src || srcLen == 0) return;
    if (*len > 0 && *len + 1 < cap) dst[(*len)++] = L' ';
    for (size_t i = 0; i < srcLen && *len + 1 < cap; i++) dst[(*len)++] = src[i];
    dst[*len] = 0;
}

// The RAW view, as the measurement (twprobe.ps1: RawViewWalker) and this module's toast rule use: a cache
// request whose TreeFilter is the raw-view condition drives both finds, so template-part TextBlocks that
// the control view hides are seen. Name + AutomationId are cached: two RPC round trips for the whole read.
// Fills the three raw texts; the hold normalizes and hashes them (toastident.h).
// One card element's texts: every Text control under it, SenderName and Title|TitleText the first
// block each, MessageText blocks joined by ' '. TRUE when the card has a title.
static BOOL TcReadOneCard(IN IUIAutomationElement* card, IN IUIAutomationCondition* condText,
    IN IUIAutomationCacheRequest* cache, OUT TOAST_CARD_ONE* out)
{
    IUIAutomationElementArray* found = NULL;
    int count = 0;
    size_t senderLen = 0, titleLen = 0, messageLen = 0;

    if (FAILED(IUIAutomationElement_FindAllBuildCache(card, TreeScope_Descendants, condText, cache, &found)) || !found)
        return FALSE;
    if (FAILED(IUIAutomationElementArray_get_Length(found, &count))) count = 0;

    for (int i = 0; i < count; i++)
    {
        IUIAutomationElement* el = NULL;
        VARIANT va, vn;
        if (FAILED(IUIAutomationElementArray_GetElement(found, i, &el)) || !el) continue;
        VariantInit(&va); VariantInit(&vn);
        if (SUCCEEDED(IUIAutomationElement_GetCachedPropertyValue(el, UIA_AutomationIdPropertyId, &va)) &&
            SUCCEEDED(IUIAutomationElement_GetCachedPropertyValue(el, UIA_NamePropertyId, &vn)))
        {
            const WCHAR* aid = (V_VT(&va) == VT_BSTR && V_BSTR(&va)) ? V_BSTR(&va) : L"";
            const WCHAR* name = (V_VT(&vn) == VT_BSTR && V_BSTR(&vn)) ? V_BSTR(&vn) : L"";
            const size_t nameLen = (V_VT(&vn) == VT_BSTR && V_BSTR(&vn)) ? SysStringLen(V_BSTR(&vn)) : 0;
            if (TiIsSenderAutomationId(aid) && senderLen == 0)
                TcAppendText(out->Sender, RTL_NUMBER_OF(out->Sender), &senderLen, name, nameLen);
            else if (TiIsTitleAutomationId(aid) && titleLen == 0)
                TcAppendText(out->Title, RTL_NUMBER_OF(out->Title), &titleLen, name, nameLen);
            else if (TiIsMessageAutomationId(aid))
                TcAppendText(out->Message, RTL_NUMBER_OF(out->Message), &messageLen, name, nameLen);   // blocks joined by ' '
        }
        VariantClear(&va); VariantClear(&vn);
        IUIAutomationElement_Release(el);
    }
    IUIAutomationElementArray_Release(found);
    return titleLen != 0;
}

// EVERY card of the window (ADR-toasts 13), each with its rect, in visual order top to bottom. The cards
// are found by AutomationId (TiIsCardAutomationId: NormalToastView*, PriorityToastView* - the reminder
// card and a stack's numbered cards; the same predicate the crop walk keys on), Win10 and Win11 alike.
// ClassName is NOT used: it is FlexibleToastView on 11 only. A card's Name is a localized composite and is
// NOT parsed. One FindAll caches every element's id and rect (one cross-process call), then one FindAll
// per card for its texts. Before this read found only the first element named exactly NormalToastView,
// so a reminder (PriorityToastView) read as "no card", was classed not-a-banner, and a bridged toast that
// stacked into it was shown in dom0 inside the reminder's window: a DOUBLE (run 45353589359 S3iv).
static TOAST_CARD_STATUS TcReadCardTexts(IN IUIAutomation* uia, IN HWND window, OUT TOAST_CARD_TEXTS* texts)
{
    IUIAutomationElement* root = NULL;
    IUIAutomationCondition* condAll = NULL;
    IUIAutomationCondition* condText = NULL;
    IUIAutomationCondition* rawView = NULL;
    IUIAutomationCacheRequest* cache = NULL;
    IUIAutomationElementArray* all = NULL;
    IUIAutomationElement* cards[TOAST_CARDS_MAX] = { 0 };
    VARIANT v;
    HRESULT hr;
    TOAST_CARD_STATUS status = ToastCardUiaFailed;
    int count = 0, kept = 0;
    BOOL bottomTitled = FALSE;
    RECT rawAfter;

    ZeroMemory(texts, sizeof(*texts));
    if (ERROR_SUCCESS != GetRealWindowRect(window, &texts->Raw))
        ZeroMemory(&texts->Raw, sizeof(texts->Raw));

    hr = IUIAutomation_ElementFromHandle(uia, window, &root);
    if (FAILED(hr) || !root) goto end;

    hr = IUIAutomation_CreateCacheRequest(uia, &cache);
    if (FAILED(hr) || !cache) goto end;
    IUIAutomationCacheRequest_AddProperty(cache, UIA_NamePropertyId);
    IUIAutomationCacheRequest_AddProperty(cache, UIA_AutomationIdPropertyId);
    IUIAutomationCacheRequest_AddProperty(cache, UIA_BoundingRectanglePropertyId);
    if (SUCCEEDED(IUIAutomation_get_RawViewCondition(uia, &rawView)) && rawView)
        IUIAutomationCacheRequest_put_TreeFilter(cache, rawView);   // RAW view for every find below

    hr = IUIAutomation_CreateTrueCondition(uia, &condAll);
    if (FAILED(hr) || !condAll) goto end;
    hr = IUIAutomationElement_FindAllBuildCache(root, TreeScope_Descendants, condAll, cache, &all);
    if (FAILED(hr) || !all) goto end;
    if (FAILED(IUIAutomationElementArray_get_Length(all, &count))) count = 0;

    for (int i = 0; i < count; i++)
    {
        IUIAutomationElement* el = NULL;
        VARIANT va;
        BOOL isCard = FALSE;
        if (FAILED(IUIAutomationElementArray_GetElement(all, i, &el)) || !el) continue;
        BOOL stacks = FALSE;
        VariantInit(&va);
        if (SUCCEEDED(IUIAutomationElement_GetCachedPropertyValue(el, UIA_AutomationIdPropertyId, &va)) &&
            V_VT(&va) == VT_BSTR && V_BSTR(&va))
        {
            isCard = TiIsCardAutomationId(V_BSTR(&va));
            stacks = TiUnitsEqualAsciiThenDigits(V_BSTR(&va), "PriorityToastView");
        }
        VariantClear(&va);
        if (isCard)
        {
            RECT r;
            texts->Found++;
            if (kept < TOAST_CARDS_MAX && SUCCEEDED(IUIAutomationElement_get_CachedBoundingRectangle(el, &r)))
            {
                // Insert in visual order (top ascending): Card[kept - 1] ends up the bottom card.
                int at = kept;
                while (at > 0 && texts->Card[at - 1].Rect.top > r.top)
                {
                    texts->Card[at].Rect = texts->Card[at - 1].Rect;
                    texts->Card[at].Stacks = texts->Card[at - 1].Stacks;
                    cards[at] = cards[at - 1];
                    at--;
                }
                texts->Card[at].Rect = r;
                texts->Card[at].Stacks = stacks;
                cards[at] = el;
                kept++;
                continue;   // the reference is kept in cards[]
            }
        }
        IUIAutomationElement_Release(el);
    }
    texts->Count = kept;
    if (texts->Found == 0) { status = ToastCardNoCard; goto end; }

    VariantInit(&v);
    V_VT(&v) = VT_I4;
    V_I4(&v) = UIA_TextControlTypeId;
    hr = IUIAutomation_CreatePropertyCondition(uia, UIA_ControlTypePropertyId, v, &condText);
    VariantClear(&v);
    if (FAILED(hr) || !condText) goto end;

    for (int k = 0; k < kept; k++)
    {
        texts->Card[k].Titled = TcReadOneCard(cards[k], condText, cache, &texts->Card[k]);
        if (k == kept - 1) bottomTitled = texts->Card[k].Titled;
    }
    status = bottomTitled ? ToastCardOk : ToastCardNoTitle;

    texts->RectsValid = (texts->Raw.right > texts->Raw.left &&
                         ERROR_SUCCESS == GetRealWindowRect(window, &rawAfter) &&
                         rawAfter.left == texts->Raw.left && rawAfter.top == texts->Raw.top &&
                         rawAfter.right == texts->Raw.right && rawAfter.bottom == texts->Raw.bottom);

end:
    for (int k = 0; k < TOAST_CARDS_MAX; k++)
        if (cards[k]) IUIAutomationElement_Release(cards[k]);
    if (all) IUIAutomationElementArray_Release(all);
    if (condText) IUIAutomationCondition_Release(condText);
    if (condAll) IUIAutomationCondition_Release(condAll);
    if (rawView) IUIAutomationCondition_Release(rawView);
    if (cache) IUIAutomationCacheRequest_Release(cache);
    if (root) IUIAutomationElement_Release(root);
    return status;
}

// THE CLICK'S TARGET, AS WINDOWS FOCUSED IT (docs/ADR-toasts.md §14: the banner is managed «while the user types
// into a text box in it (Windows focused the box after a dom0 click on the banner)»). TRUE when the element holding
// Windows' keyboard focus is an Edit and `window`'s element is among its ancestors. A button or the body leaves
// focus elsewhere, so a click that only closes the toast never frames it (TOASTFOCUSANYCLICK). Read once per
// click, after the release: if the box has not taken focus yet the read says no, and the next click into it
// promotes - the same as before this banner was ever promoted. *controlType: what held focus, for the log.
static BOOL TcFocusInTextBox(IN IUIAutomation* uia, IN HWND window, OUT LONG* controlType)
{
    IUIAutomationElement* focused = NULL;
    IUIAutomationElement* root = NULL;
    IUIAutomationTreeWalker* walker = NULL;
    IUIAutomationElement* at = NULL;
    BOOL inside = FALSE;
    CONTROLTYPEID ct = 0;

    *controlType = 0;
    if (FAILED(IUIAutomation_GetFocusedElement(uia, &focused)) || !focused) goto end;
    if (FAILED(IUIAutomationElement_get_CurrentControlType(focused, &ct))) goto end;
    *controlType = ct;
    if (ct != UIA_EditControlTypeId) goto end;
    if (FAILED(IUIAutomation_ElementFromHandle(uia, window, &root)) || !root) goto end;
    if (FAILED(IUIAutomation_get_RawViewWalker(uia, &walker)) || !walker) goto end;

    at = focused;
    IUIAutomationElement_AddRef(at);
    for (int depth = 0; at && depth < 32 && !inside; depth++)   // a toast's XAML tree is ~10 deep
    {
        BOOL same = FALSE;
        IUIAutomationElement* parent = NULL;
        if (SUCCEEDED(IUIAutomation_CompareElements(uia, at, root, &same)) && same)
            inside = TRUE;
        else if (FAILED(IUIAutomationTreeWalker_GetParentElement(walker, at, &parent)))
            parent = NULL;
        IUIAutomationElement_Release(at);
        at = inside ? NULL : parent;
    }

end:
    if (at) IUIAutomationElement_Release(at);
    if (walker) IUIAutomationTreeWalker_Release(walker);
    if (root) IUIAutomationElement_Release(root);
    if (focused) IUIAutomationElement_Release(focused);
    return inside;
}

static DWORD WINAPI TcWorkerThread(IN void* param)
{
    UNREFERENCED_PARAMETER(param);
    LogInfo("QGATHREAD role=toastcrop tid=%lu", GetCurrentThreadId());   // M1 instrument (restwatch's per-thread join)
    QgaNameThread(L"gui-agent: toastcrop");

    if (!TcEnsureCom())
        return 0;

    // Worker-owned instance: never shared, so no lock is ever held across an RPC.
    IUIAutomation* uia = TcCreateAutomation();
    if (!uia)
        return 0;

    while (TRUE)
    {
        WaitForSingleObject(g_TcWorkQueued, INFINITE);

        while (TRUE)
        {
            TC_QUERY_REQ req = { 0 };
            BOOL have = FALSE;

            EnterCriticalSection(&g_TcLock);
            for (int i = 0; i < TC_QUEUE_SIZE; i++)
            {
                if (g_TcQueue[i].Valid)
                {
                    req = g_TcQueue[i];
                    g_TcQueue[i].Valid = FALSE;
                    have = TRUE;
                    break;
                }
            }
            LeaveCriticalSection(&g_TcLock);

            if (!have)
                break;

            if (req.Kind == TC_REQ_FOCUS)
            {
                LONG controlType = 0;
                if (TcFocusInTextBox(uia, req.Window, &controlType))
                    ToastFocusOnTextBox(req.Window);
                else
                    LogInfo("QGATOASTFOCUS 0x%x clicked: Windows' keyboard focus is not in a text box of it (control type %ld) - stays override-redirect",
                            req.Window, controlType);
                continue;
            }

            if (req.Kind == TC_REQ_IDENTITY)
            {
                // The toast hold's identity read: same thread, same bounded UIA instance, no crop state. The
                // read happens HERE (the one UIA translation unit); the hold only applies the texts.
                TOAST_CARD_TEXTS texts;
                const TOAST_CARD_STATUS st = TcReadCardTexts(uia, req.Window, &texts);
                ToastHoldApplyIdentity(req.Window, req.Incarnation, st, &texts);
                continue;
            }

            RECT insets;
            TcQueryCore(uia, req.Window, req.Raw, req.Rule, TRUE, &insets); // status is in the insets
            TcApplyResult(&req, &insets);
        }
    }
    // not reached: the worker lives for the process lifetime, like the agent's other threads
}

// g_TcLock must be held. Queues one measurement for the worker; a full queue or an
// already-queued duplicate is dropped silently - the slot's RetryAt pacing re-requests it.
// `identity`: an identity read for the toast hold instead of a measurement (one pending per window).
static BOOL TcEnqueueQueryLocked(IN HWND window, IN HWND cacheKey, IN const RECT* raw, IN DWORD rawWidth, IN DWORD rawHeight,
    IN TC_RULE rule, IN int kind, IN LONG incarnation)
{
    int freeIdx = -1;

    if (!g_TcWorkerOk)
        return FALSE;

    for (int i = 0; i < TC_QUEUE_SIZE; i++)
    {
        if (g_TcQueue[i].Valid)
        {
            if (g_TcQueue[i].Window == window && g_TcQueue[i].Kind == kind &&
                (kind != TC_REQ_MEASURE || (g_TcQueue[i].RawWidth == rawWidth && g_TcQueue[i].RawHeight == rawHeight)))
            {
                if (kind == TC_REQ_IDENTITY)
                    g_TcQueue[i].Incarnation = incarnation;   // the pending read answers for the newest life of the window
                return TRUE; // already pending
            }
        }
        else if (freeIdx < 0)
        {
            freeIdx = i;
        }
    }

    if (freeIdx < 0)
        return FALSE;

    g_TcQueue[freeIdx].Window = window;
    g_TcQueue[freeIdx].CacheKey = cacheKey;
    g_TcQueue[freeIdx].Raw = *raw;
    g_TcQueue[freeIdx].RawWidth = rawWidth;
    g_TcQueue[freeIdx].RawHeight = rawHeight;
    g_TcQueue[freeIdx].Rule = rule;
    g_TcQueue[freeIdx].Kind = kind;
    g_TcQueue[freeIdx].Incarnation = incarnation;
    g_TcQueue[freeIdx].Valid = TRUE;
    SetEvent(g_TcWorkQueued);
    return TRUE;
}

BOOL ToastCropWorkerAvailable(void)
{
    TcInit();
    return g_TcWorkerOk;
}

BOOL ToastCropRequestIdentity(IN HWND window, IN LONG incarnation)
{
    RECT none = { 0, 0, 0, 0 };
    BOOL queued;
    if (!window)
        return FALSE;
    TcInit();
    if (!g_TcWorkerOk)
        return FALSE;
    EnterCriticalSection(&g_TcLock);
    queued = TcEnqueueQueryLocked(window, window, &none, 0, 0, FALSE, TC_REQ_IDENTITY, incarnation);
    LeaveCriticalSection(&g_TcLock);
    return queued;
}

BOOL ToastCropRequestFocusRead(IN HWND window)
{
    RECT none = { 0, 0, 0, 0 };
    BOOL queued;
    if (!window)
        return FALSE;
    TcInit();
    if (!g_TcWorkerOk)
        return FALSE;
    EnterCriticalSection(&g_TcLock);
    queued = TcEnqueueQueryLocked(window, window, &none, 0, 0, FALSE, TC_REQ_FOCUS, 0);
    LeaveCriticalSection(&g_TcLock);
    return queued;
}

// The order of g_TcShellHostImages defines the kind mapping: [0] -> Toast, [1] -> Start, [2] and [3] -> Search.
// Reads the process image NOW (no cache, no shared state - no lock needed).
static SHELL_SURFACE_KIND TcShellHostKindUncached(IN DWORD processId, OUT BOOL* searchApp OPTIONAL)
{
    static const SHELL_SURFACE_KIND kindByImage[] =
        { ShellSurfaceToast, ShellSurfaceStart, ShellSurfaceSearch, ShellSurfaceSearch };
    static const BOOL searchAppByImage[] = { FALSE, FALSE, FALSE, TRUE };
    C_ASSERT(RTL_NUMBER_OF(kindByImage) == RTL_NUMBER_OF(g_TcShellHostImages));
    C_ASSERT(RTL_NUMBER_OF(searchAppByImage) == RTL_NUMBER_OF(g_TcShellHostImages));

    if (searchApp)
        *searchApp = FALSE;
    if (processId == 0)
        return ShellSurfaceNone;

    // MAX_PATH is enough for the shell app's own path (under %WINDIR%\SystemApps); a
    // longer one simply fails the query and the window is left uncropped.
    WCHAR path[MAX_PATH];
    DWORD size = RTL_NUMBER_OF(path);
    SHELL_SURFACE_KIND match = ShellSurfaceNone;

    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (process)
    {
        if (QueryFullProcessImageName(process, 0, path, &size))
        {
            const WCHAR* image = wcsrchr(path, L'\\');
            image = image ? image + 1 : path;
            for (int i = 0; i < (int)RTL_NUMBER_OF(g_TcShellHostImages); i++)
                if (0 == _wcsicmp(image, g_TcShellHostImages[i]))
                {
                    match = kindByImage[i];
                    if (searchApp)
                        *searchApp = searchAppByImage[i];
                    break;
                }
        }
        CloseHandle(process);
    }
    return match;
}

// g_TcLock must be held. TcShellHostKindUncached behind a small pid cache.
static SHELL_SURFACE_KIND TcShellHostKind(IN DWORD processId, OUT BOOL* searchApp OPTIONAL)
{
    if (searchApp)
        *searchApp = FALSE;
    if (processId == 0)
        return ShellSurfaceNone;

    for (int i = 0; i < TOAST_PID_CACHE_SIZE; i++)
    {
        if (g_TcPidCache[i].ProcessId == processId)
        {
            g_TcPidCache[i].LastUse = ++g_TcClock;
            if (searchApp)
                *searchApp = g_TcPidCache[i].SearchApp;
            return g_TcPidCache[i].Kind;
        }
    }

    BOOL isSearchApp = FALSE;
    SHELL_SURFACE_KIND match = TcShellHostKindUncached(processId, &isSearchApp);
    if (searchApp)
        *searchApp = isSearchApp;

    // PIDs are recycled, so a stale hit can misclassify an unrelated process. Harmless by
    // construction: a false positive only asks UIA for a toast card that is not there.
    int victim = 0;
    for (int i = 1; i < TOAST_PID_CACHE_SIZE; i++)
    {
        if (g_TcPidCache[i].LastUse < g_TcPidCache[victim].LastUse)
            victim = i;
    }

    g_TcPidCache[victim].ProcessId = processId;
    g_TcPidCache[victim].Kind = match;
    g_TcPidCache[victim].SearchApp = isSearchApp;
    g_TcPidCache[victim].LastUse = ++g_TcClock;
    return match;
}

BOOL IsShellToastWindow(IN const WINDOW_DATA* data)
{
    return ShellSurfaceKind(data) != ShellSurfaceNone;
}

// A Win11 WinUI windowed popup MENU/flyout (context menus, app menus). Like the shell surfaces
// above, these draw their own drop shadow INSIDE their window rect, so the o-r window is larger
// than the visible menu and the transparent margin shows as black when the menu MATERIALIZES as its
// own dom0 window (i.e. is not composited into an owner by synthesis). The same TcFindCardRect crop
// squares them to the visible card. Identified by CLASS (process-agnostic - any app's WinUI menu):
// classic GDI menus (#32768) are already tight and deliberately excluded (nothing to crop).
BOOL IsMenuPopupWindow(IN const WINDOW_DATA* data)
{
    // Keyed on CLASS + VISIBILITY, deliberately NOT on data->IsOverrideRedirect. This runs from
    // the crop gate in GetWindowData(), which ZeroMemory()s the entry at entry and only assigns
    // IsOverrideRedirect much further down (post-crop, by design - the cropped size has to clear
    // the popup guard). Reading IsOverrideRedirect here therefore always saw FALSE, so the menu
    // crop NEVER ran (found 2026-09-03: no crop measurement was ever logged for a materialized
    // WinUI menu body, black shadow band left uncropped). These two classes are XAML-island
    // windowed-popup hosts - always override-redirect transient popups (context menus / flyouts),
    // never normal top-level windows - so the class alone is a sound and sufficient signal. Both
    // fields ARE populated before the gate (Class at GetClassName, IsVisible just above it).
    // Classic GDI menus (#32768) are already tight and deliberately excluded (nothing to crop).
    if (!data || !data->IsVisible || !data->Class)
        return FALSE;
    return wcsstr(data->Class, L"PopupWindowSiteBridge") != NULL ||   // Microsoft.UI.Content.PopupWindowSiteBridge
           wcsstr(data->Class, L"Xaml_WindowedPopup")   != NULL;      // older WinUI windowed popup class
}

SHELL_SURFACE_KIND ShellSurfaceKind(IN const WINDOW_DATA* data)
{
    if (!data || !data->IsVisible)
        return ShellSurfaceNone;

    // GetWindowData() folds DWM cloaking into IsVisible, so an uncloaked check is implied
    // by the test above.
    if (0 != wcscmp(data->Class, g_TcToastWindowClass))
        return ShellSurfaceNone;

    if (!HasFlags(data->Style, WS_POPUP))
        return ShellSurfaceNone;

    if (!HasFlags(data->ExStyle, WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP))
        return ShellSurfaceNone;

    // Both would make this one of the windows ShouldAcceptWindow() REJECTS (shell drag
    // overlays, Office shadow strips). Requiring their absence is what keeps this
    // classifier provably disjoint from those rules.
    if (data->ExStyle & (WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW))
        return ShellSurfaceNone;

    // The banner belongs to no other window; owned CoreWindows are somebody's real UI.
    if (data->Owner != NULL)
        return ShellSurfaceNone;

    // No size ceiling AT ALL any more. The old 90%-of-screen exclusion assumed an oversize
    // CoreWindow is "not a popup" and safe to leave alone - measured wrong on 25H2 at
    // 5120x1440: StartMenuExperienceHost hosts the Start CARD (858x874, found by the
    // geometric search) inside a WORKAREA-SIZED 5120x1384 window, and leaving that host
    // uncropped mapped an opaque near-fullscreen white window over the whole dom0 screen
    // (fullshot 2026-08-12). The card search plus TcValidateInsets' guards (absolute floor,
    // and the ratio guard for normal-size hosts) are the protection; a fullscreen surface
    // with no card inside simply measures nothing and stays uncropped, as before.

    TcInit();

    EnterCriticalSection(&g_TcLock);
    SHELL_SURFACE_KIND kind = TcShellHostKind(data->ProcessId, NULL);
    LeaveCriticalSection(&g_TcLock);

    return kind;
}

// The caller has already classified the window as a Search surface; this says whether its host is Windows 10's
// SearchApp.exe, whose one window is both the taskbar search box and Start's search view (main.c's frame gate tells
// the two apart by the window region). The cached lookup's recycled-pid tolerance is the one ShellSurfaceKind has.
BOOL ShellSurfaceHostedBySearchApp(IN const WINDOW_DATA* data)
{
    if (!data)
        return FALSE;
    TcInit();
    BOOL searchApp = FALSE;
    EnterCriticalSection(&g_TcLock);
    (void)TcShellHostKind(data->ProcessId, &searchApp);
    LeaveCriticalSection(&g_TcLock);
    return searchApp;
}

// Which shell host a PROCESS is (Start / Search / toast host), by the same image check ShellSurfaceKind uses, read FRESH: the
// cached lookup tolerates a recycled pid (a false positive there only asks UIA for a card that is not there), but this answer
// decides whether the hidden-Start dismissal (main.c) injects an Escape, and a stale hit would send it to an unrelated app.
SHELL_SURFACE_KIND ShellHostKindOfProcess(IN DWORD processId)
{
    return TcShellHostKindUncached(processId, NULL);
}

// g_TcLock must be held.
static TOAST_CROP_ENTRY* TcGetSlot(IN HWND window, IN DWORD rawWidth, IN DWORD rawHeight)
{
    int victim = 0;

    for (int i = 0; i < TOAST_CROP_CACHE_SIZE; i++)
    {
        if (g_TcCache[i].Window == window &&
            g_TcCache[i].RawWidth == rawWidth &&
            g_TcCache[i].RawHeight == rawHeight)
            return &g_TcCache[i];

        if (g_TcCache[i].LastUse < g_TcCache[victim].LastUse)
            victim = i;
    }

    ZeroMemory(&g_TcCache[victim], sizeof(g_TcCache[victim]));
    g_TcCache[victim].Window = window;
    g_TcCache[victim].RawWidth = rawWidth;
    g_TcCache[victim].RawHeight = rawHeight;
    return &g_TcCache[victim];
}

BOOL ToastCropLookup(IN const WINDOW_DATA* data, OUT RECT* insets)
{
    if (!insets)
        return FALSE;

    ZeroMemory(insets, sizeof(*insets));

    if (!data)
        return FALSE;

    TcInit();

    if (g_TcDisabled)
        return FALSE;

    // Shell surfaces (toasts/Start/Search) AND Win11 WinUI menus: all draw a shadow inside the
    // window rect, all measured + cropped by the same generic TcFindCardRect card finder.
    if (!IsShellToastWindow(data) && !IsMenuPopupWindow(data))
        return FALSE;

    // ...EXCEPT A KIND WITH NO RELIABLE CARD. The rule used to be chosen by one BOOL ("is it a menu
    // popup"), so every non-menu surface got the TOAST rule by construction - including a Search
    // flyout, which is not a toast. MEASURED on the German 25H2 guest, the same Search window at
    // its two raw sizes: at 800x798 the walk finds a plausible card (largest 774x724, union
    // 775x777), but at 800x750 BOTH candidates collapse to the same 728x32 sliver - the search
    // input field. A crop from either would clip the flyout, and the sticky last-good crop then
    // carries a wrong one. Jev on those walk lines alone: neither-announce-uncropped 0.72.
    // So no measurement is queued: the window is announced UNCROPPED, which is this module's
    // normal fail-soft. The cost is stated rather than hidden - the flyout shows its ~13 px shadow
    // margin, which is worse pixels than a correct crop and better than a clipped window. It also
    // ends seven "cropped size 728x32 below the floor" warnings per run.
    if (QgaCardRuleForSurface((int)ShellSurfaceKind(data), IsMenuPopupWindow(data)) == QGA_CARD_RULE_NONE)
    {
        // Windows 11's search view takes Start's margin (g_TcStartInsets). Not Windows 10's: its SearchApp box is a
        // different window, and Start's insets there are not a margin (l=0 t=4 r=13 b=0).
        if (ShellSurfaceKind(data) == ShellSurfaceSearch && !ShellSurfaceHostedBySearchApp(data))
        {
            RECT s;
            BOOL have;
            EnterCriticalSection(&g_TcLock);
            have = g_TcStartInsetsValid;
            s = g_TcStartInsets;
            LeaveCriticalSection(&g_TcLock);
            if (have)
            {
                TcValidateInsets(data->Handle, (LONG)data->Width, (LONG)data->Height, &s);
                if (s.left || s.top || s.right || s.bottom)
                {
                    LogDebug("0x%x: search view cropped by Start's margin l=%d t=%d r=%d b=%d", data->Handle,
                        s.left, s.top, s.right, s.bottom);
                    *insets = s;
                    return TRUE;
                }
            }
        }
        LogDebug("0x%x: no crop rule for this surface kind - announced uncropped", data->Handle);
        return FALSE;
    }

    // A WINDOW SMALLER THAN THE CROP FLOOR CAN NEVER YIELD A CARD: a card lies inside its window and TcValidateInsets
    // refuses any crop below the floor (the same floor, computed the same way). So no measurement is queued for it. These
    // are the Win11 Alt-nav key-tip badges (~35-48 x 46 px, Xaml_WindowedPopupClass / PopupWindowSiteBridge): each took up
    // to 6 cross-process UIA card searches ~2 s apart, all "below the floor", and AddWindow then drops it anyway (Paint
    // shows 27 at once). Owner 2026-10-02: the badges are dropped fully - not shown in dom0, and nothing spent on them
    // (Jev: painting them would slow the menu Alt+letter opens 0.80, drop fully 0.93). Result unchanged: uncropped.
    {
        LONG floorW = (LONG)g_MinWindowWidth, floorH = (LONG)g_MinWindowHeight;
        if (floorW < TOAST_CROP_FLOOR_WIDTH)  floorW = TOAST_CROP_FLOOR_WIDTH;
        if (floorH < TOAST_CROP_FLOOR_HEIGHT) floorH = TOAST_CROP_FLOOR_HEIGHT;
        if ((LONG)data->Width < floorW || (LONG)data->Height < floorH)
            return FALSE;
    }

    EnterCriticalSection(&g_TcLock);

    TOAST_CROP_ENTRY* slot = TcGetSlot(TcCacheKey(data), data->Width, data->Height);
    slot->LastUse = ++g_TcClock;

    // One-shot confirmation re-measure of a RESOLVED toast (see ConfirmAt). Toasts only; menus
    // take the broker's pixel-exact opaque bounds and are owner-validated - they are not touched.
    if (slot->Resolved && !slot->ConfirmQueued && slot->ConfirmAt != 0 &&
        GetTickCount64() >= slot->ConfirmAt && !IsMenuPopupWindow(data))
    {
        // data->X/Y/Width/Height are still the RAW rect here: main.c subtracts the insets only
        // AFTER this lookup returns. Passing anything else would fail the worker's window-moved
        // race guard on every confirmation (it rechecks GetRealWindowRect against this rect).
        RECT rawc;
        rawc.left = data->X;
        rawc.top = data->Y;
        rawc.right = data->X + (LONG)data->Width;
        rawc.bottom = data->Y + (LONG)data->Height;
        slot->ConfirmQueued = TRUE;   // one-shot whether or not the enqueue takes
        (void)TcEnqueueQueryLocked(data->Handle, TcCacheKey(data), &rawc, slot->RawWidth, slot->RawHeight, FALSE, TC_REQ_MEASURE, 0);
    }

    if (!slot->Resolved &&
        (GetTickCount64() >= slot->RetryAt || slot->RetryGen != g_TcChangeGen))
    {
        slot->RetryGen = g_TcChangeGen;   // this attempt covers everything seen so far
        // RetryAt paces REQUESTS; Attempts counts completed MEASUREMENTS (worker side,
        // TcApplyResult) so the budget spans real answers, not event bursts.
        slot->RetryAt = GetTickCount64() + TOAST_CROP_RETRY_MS;

        if (g_TcForced)
        {
            slot->Insets = g_TcForcedInsets;
            TcValidateInsets(data->Handle, (LONG)data->Width, (LONG)data->Height, &slot->Insets);
            slot->Resolved = TRUE;

            if (slot->Insets.left || slot->Insets.top || slot->Insets.right || slot->Insets.bottom)
            {
                TcRememberLastGood(data->Handle, &slot->Insets);
                LogInfo("0x%x: toast card in %ux%u window, insets l=%d t=%d r=%d b=%d",
                    data->Handle, data->Width, data->Height,
                    slot->Insets.left, slot->Insets.top, slot->Insets.right, slot->Insets.bottom);
            }
        }
        else
        {
            RECT raw;
            raw.left = data->X;
            raw.top = data->Y;
            raw.right = data->X + (LONG)data->Width;
            raw.bottom = data->Y + (LONG)data->Height;
            // Which card rule the measurement uses (TcQueryCore): decided HERE, from the
            // classification the gate already made, so the worker never re-classifies.
            TC_RULE rule = IsMenuPopupWindow(data) ? TcRuleMenu
                         : (ShellSurfaceKind(data) == ShellSurfaceStart ? TcRuleStart : TcRuleToast);

            // The measurement is a cross-process UIA RPC and this lookup sits on the
            // window-tracking pass of the thread that also dispatches input, so it must
            // never wait for one: hand the request to the worker and answer from the
            // cache. Until the worker resolves the slot the window is announced
            // UNCROPPED (the module's normal fail-soft), and TcApplyResult pokes the
            // tracking pass so the crop lands within one pass of the answer. Attempt
            // pacing (Attempts/RetryAt above) is unchanged: a lost or unanswered request
            // is simply re-queued at the next retry tick.
            if (!TcEnqueueQueryLocked(data->Handle, TcCacheKey(data), &raw, data->Width, data->Height, rule, TC_REQ_MEASURE, 0))
            {
                // Worker unavailable (thread failed to start, or the queue is full with
                // other windows). Fall back to the old inline query rather than never
                // measuring; the stall risk this reintroduces is bounded by the same
                // attempt cap that always bounded it, and the common path never gets
                // here.
                LeaveCriticalSection(&g_TcLock);

                RECT measured;
                ToastCropQuery(data->Handle, raw, rule, &measured);

                EnterCriticalSection(&g_TcLock);
                slot = TcFindSlotLocked(TcCacheKey(data), data->Width, data->Height);
                if (slot && !slot->Resolved)
                {
                    slot->Insets = measured;
                    slot->Attempts++; // inline fallback measures right here, so count here
                    if (measured.left || measured.top || measured.right || measured.bottom)
                    {
                        slot->Resolved = TRUE;
                        TcRememberLastGood(data->Handle, &slot->Insets);
                        LogInfo("0x%x: toast card in %ux%u window, insets l=%d t=%d r=%d b=%d",
                            data->Handle, data->Width, data->Height,
                            measured.left, measured.top, measured.right, measured.bottom);
                    }
                    else if (slot->Attempts >= TOAST_CROP_MAX_ATTEMPTS)
                    {
                        slot->Resolved = TRUE;
                        LogDebug("0x%x: no card measured for %ux%u after %u attempts, staying uncropped",
                            data->Handle, data->Width, data->Height, slot->Attempts);
                    }
                }
                if (!slot)
                {
                    // Evicted while unlocked: report uncropped this pass.
                    LeaveCriticalSection(&g_TcLock);
                    return FALSE;
                }
            }
        }
    }

    *insets = slot->Insets;

    // STICKY CROP: a fresh measure found no card, but we have cropped this window before -
    // reuse the remembered insets rather than announcing a WM-managed shell surface
    // uncropped (which shows the desktop through its transparent margins). Re-validate
    // against the CURRENT size so a genuinely-resized surface cannot get an oversize crop.
    if (!(insets->left || insets->top || insets->right || insets->bottom))
    {
        RECT lastGood;
        if (TcRecallLastGood(data->Handle, &lastGood))
        {
            TcValidateInsets(data->Handle, (LONG)data->Width, (LONG)data->Height, &lastGood);
            if (lastGood.left || lastGood.top || lastGood.right || lastGood.bottom)
            {
                *insets = lastGood;
                LogDebug("0x%x: fresh measure found no card, using last-good insets l=%d t=%d r=%d b=%d",
                    data->Handle, lastGood.left, lastGood.top, lastGood.right, lastGood.bottom);
            }
        }
    }

    LeaveCriticalSection(&g_TcLock);

    // Menus: align the crop to the menu's OUTER frame, not the item-content edge. Back the
    // LEFT/RIGHT insets off by TOAST_CROP_MENU_BORDER (vertical is already right per the user, so
    // top/bottom are untouched). The reduced insets flow on to entry->CropLeft/Right and thus to
    // the broker's ReqCropX, so the sub-rect the broker lifts widens to match - no shift. Toasts
    // are left tight.
    if (IsMenuPopupWindow(data) && (insets->left || insets->right))
    {
        insets->left  = (insets->left  > TOAST_CROP_MENU_BORDER) ? insets->left  - TOAST_CROP_MENU_BORDER : 0;
        insets->right = (insets->right > TOAST_CROP_MENU_BORDER) ? insets->right - TOAST_CROP_MENU_BORDER : 0;
    }

    return (insets->left || insets->top || insets->right || insets->bottom);
}

BOOL ShellSurfaceCardless(IN const WINDOW_DATA* data)
{
    if (!data)
        return FALSE;

    TcInit();
    if (g_TcDisabled || g_TcForced)
        return FALSE;                       // measurement disabled/forced: never gate on it

    // START ONLY. StartMenuExperienceHost keeps a top-level surface alive while Start is
    // CLOSED, and that phantom has no card - announcing it puts a window with no menu in
    // it on the dom0 screen, at whatever rect the surface reports (measured 1201x919, and
    // x=6050 on a 5120-wide screen), which then vanishes: the user's "window at random
    // position, then dead". Gating Start on "we know where its card is" removes the
    // phantom AND the uncropped flash before the crop resolves.
    //
    // TOASTS ARE DELIBERATELY EXEMPT: CLAUDE.md makes notifications REQUIRED-kept, and the
    // module's contract is that any measurement failure yields zero insets and the toast is
    // announced UNCROPPED rather than lost. A toast we cannot measure must still be seen.
    if (ShellSurfaceKind(data) != ShellSurfaceStart)
        return FALSE;

    // PARKED OFF-SCREEN = CLOSED. Windows keeps the Start menu's window alive and parks it
    // OUTSIDE the desktop while it is closed - measured on this guest: announced at
    // x=6063 on a 5120-wide screen (the user's "window at random position"; its content is
    // whatever the slice reads there, i.e. nothing). A surface with no pixel on the desktop
    // is not presenting a menu, whatever its card cache says.
    {
        RECT screen = { 0, 0, (LONG)g_ScreenWidth, (LONG)g_ScreenHeight };
        RECT win = { data->X, data->Y,
                     data->X + (LONG)data->Width, data->Y + (LONG)data->Height };
        RECT hit;
        if (!IntersectRect(&hit, &screen, &win))
            return TRUE;    // entirely off-screen: parked, not open
    }

    // SPANS THE SCREEN = NOT A CARD, whatever card is remembered. On 26H2 the Start host morphs
    // screen-sized when the user types into its search box and when it closes; the sticky card below
    // (TcRecallLastGood) then still said "card known", and the stale insets were applied to the
    // screen-sized rect. Measured 2026-11-19 on st11 (26300, SeamlessStart=1): MAP ovr=1 at 5094x1238
    // and DESTROY 53 ms later, and on another run a WM-managed announce with SendWindowSizeLock
    // 5095x1338 - a screen-sized surface on dom0's screen either way. The size read here is the
    // ANNOUNCED one (GetWindowData has applied the crop), so a 25H2 opening that composes inside a
    // screen-sized host still passes once its crop resolves to the card. 90% of either axis, the
    // same bound QgaShellFrameAllowed uses for a frame.
    if (g_ScreenWidth && g_ScreenHeight &&
        ((ULONGLONG)data->Width * 10ULL >= (ULONGLONG)g_ScreenWidth * 9ULL ||
         (ULONGLONG)data->Height * 10ULL >= (ULONGLONG)g_ScreenHeight * 9ULL))
        return TRUE;

    BOOL noCard = TRUE;
    EnterCriticalSection(&g_TcLock);
    {
        RECT lastGood;
        TOAST_CROP_ENTRY* slot = TcFindSlotLocked(TcCacheKey(data), data->Width, data->Height);
        if (slot && (slot->Insets.left || slot->Insets.top ||
                     slot->Insets.right || slot->Insets.bottom))
            noCard = FALSE;                 // measured, card known
        else if (TcRecallLastGood(data->Handle, &lastGood))
            noCard = FALSE;                 // sticky card from an earlier open
    }
    LeaveCriticalSection(&g_TcLock);
    return noCard;
}

BOOL CropPending(IN const WINDOW_DATA* data)
{
    if (!data)
        return FALSE;

    TcInit();
    if (g_TcDisabled || g_TcForced)
        return FALSE;                       // measurement not the async path: never defer

    // CROP BEFORE SHOW. A TOAST or WinUI MENU popup whose shadow-crop has not resolved yet is
    // NOT mapped, so it appears already cropped instead of flashing its uncropped transparent
    // (black/wallpaper) shadow margin for a frame and then re-announcing at the cropped size.
    // BOUNDED, and DIFFERENT from ShellSurfaceCardless (Start): the moment the measurement
    // RESOLVES - a card found, OR given up after MAX_ATTEMPTS - this returns FALSE and the
    // surface maps (cropped, or uncropped as the required-kept fallback so a toast/menu is
    // NEVER lost). Start/Search keep the opposite policy (suppress the card-less phantom).
    BOOL isToast = (ShellSurfaceKind(data) == ShellSurfaceToast);
    if (!isToast && !IsMenuPopupWindow(data))
        return FALSE;

    // KEY ON THE RAW SIZE, ALWAYS. The cache is keyed on the size, and applying a crop REPLACES
    // data->Width/Height with the CROPPED size (GetWindowData subtracts the insets). So once a
    // window had been cropped, every later lookup here keyed on the cropped size, missed the
    // entry stored under the raw size, and reported the crop as still pending - which kept the
    // map deferred to the ceiling even though the measurement had long since resolved.
    // Measured 2026-09-11: menus deferred at raw 287x328 were released at cropped 267x259 after
    // 343-719 ms, while the ONE window released at its raw size came out in 47 ms. The stored
    // crop is exactly what makes the two differ, so add it back to recover the key.
    const DWORD rawW = data->Width + (DWORD)(data->CropLeft + data->CropRight);
    const DWORD rawH = data->Height + (DWORD)(data->CropTop + data->CropBottom);

    BOOL pending = TRUE;
    EnterCriticalSection(&g_TcLock);
    {
        RECT lastGood;
        TOAST_CROP_ENTRY* slot = TcFindSlotLocked(TcCacheKey(data), rawW, rawH);
        if (slot && (slot->Resolved || slot->Attempts >= TOAST_CROP_DEFER_ATTEMPTS))
            pending = FALSE;                // resolved, or defer budget spent: map it now
        else if (TcRecallLastGood(data->Handle, &lastGood))
            pending = FALSE;                // sticky card from an earlier open of this hwnd
    }
    LeaveCriticalSection(&g_TcLock);
    return pending;
}

void ToastCropEvict(IN HWND window)
{
    TcInit();

    EnterCriticalSection(&g_TcLock);

    for (int i = 0; i < TOAST_CROP_CACHE_SIZE; i++)
    {
        if (g_TcCache[i].Window == window)
            ZeroMemory(&g_TcCache[i], sizeof(g_TcCache[i]));
    }
    for (int i = 0; i < (int)RTL_NUMBER_OF(g_TcLastGood); i++)
    {
        if (g_TcLastGood[i].Window == window)
            ZeroMemory(&g_TcLastGood[i], sizeof(g_TcLastGood[i]));
    }

    // Also drop any not-yet-run measurement request; a query already in flight is
    // harmless (TcApplyResult only writes into a still-matching slot).
    for (int i = 0; i < TC_QUEUE_SIZE; i++)
    {
        if (g_TcQueue[i].Valid && g_TcQueue[i].Window == window)
            g_TcQueue[i].Valid = FALSE;
    }

    LeaveCriticalSection(&g_TcLock);
}
