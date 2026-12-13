/*
 * kbdlayout - the guest follows dom0's keyboard layout. See kbdlayout.h.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kbdlayout.h"

#include <log.h>
#include <qubesdb-client.h>

#define QDB_KBD_LAYOUT_PATH "/keyboard-layout"
#define KL_MAX_GROUPS 4                 // XKB has at most four groups
#define KL_QDB_RETRY_MIN_MS 1000
#define KL_QDB_RETRY_MAX_MS 30000
#define KL_ACTIVATE_TIMEOUT_MS 200      // a hung foreground window aborts at once (SMTO_ABORTIFHUNG)

// XKB layout (+ variant) -> Windows keyboard layout id (KLID). Only pairs that are the same layout on both sides; a pair
// that is not here is logged and left alone (kbdlayout.h). An empty variant means the layout's basic variant. Every id is
// from Learn's "Keyboard identifiers and input method editors for Windows" (checked 2026-12-13). Left out on purpose:
// layouts whose Windows id brings an IME (jp, kr, cn - «no guest-specific input methods», owner 2026-12-13), and ca,
// whose XKB default is not one Windows layout.
static const struct { const char *layout; const char *variant; const WCHAR *klid; } g_KlMap[] = {
    { "us", "",       L"00000409" }, { "us", "intl",   L"00020409" }, { "us", "dvorak", L"00010409" },
    { "gb", "",       L"00000809" }, { "de", "",       L"00000407" }, { "fr", "",       L"0000040C" },
    { "ch", "",       L"00000807" }, { "ch", "fr",     L"0000100C" }, { "it", "",       L"00000410" },
    { "es", "",       L"0000040A" }, { "pt", "",       L"00000816" }, { "br", "",       L"00010416" },
    { "latam", "",    L"0000080A" }, { "ru", "",       L"00000419" }, { "ua", "",       L"00000422" },
    { "by", "",       L"00000423" }, { "pl", "",       L"00000415" }, { "cz", "",       L"00000405" },
    { "cz", "qwerty", L"00010405" }, { "sk", "",       L"0000041B" }, { "hu", "",       L"0000040E" },
    { "se", "",       L"0000041D" }, { "no", "",       L"00000414" }, { "dk", "",       L"00000406" },
    { "fi", "",       L"0000040B" }, { "is", "",       L"0000040F" }, { "nl", "",       L"00000413" },
    { "tr", "",       L"0000041F" }, { "tr", "f",      L"0001041F" }, { "gr", "",       L"00000408" },
    { "il", "",       L"0000040D" }, { "ee", "",       L"00000425" }, { "si", "",       L"00000424" },
    { "hr", "",       L"0000041A" }, { "rs", "",       L"00000C1A" },
};

static SRWLOCK g_KlLock = SRWLOCK_INIT;
static HKL g_KlHkl[KL_MAX_GROUPS];      // NULL: that group has no Windows layout (or the value has fewer groups)
static unsigned g_KlGroups;
static LONG g_KlActiveGroup = -1;       // the group last activated; -1 until the first value arrives
static BOOL g_KlPending;                // the last ask did not reach a window (under g_KlLock) ...
static HWND g_KlPendingFg;              // ... this one: tried again only once the foreground window is another
static LONG g_KlStarted;

static const WCHAR *KlKlidFor(const char *layout, const char *variant)
{
    for (size_t i = 0; i < ARRAYSIZE(g_KlMap); i++)
        if (strcmp(g_KlMap[i].layout, layout) == 0 && strcmp(g_KlMap[i].variant, variant) == 0)
            return g_KlMap[i].klid;
    return NULL;
}

// Make the group's layout the foreground window's. Sent, not posted, so that on the key path the target thread has
// switched before the key that follows is injected. With Windows' default (one input method for all app windows) the
// switch applies to the user's whole session. A send that does not reach the window (hung, or one this process may not
// message) is logged ONCE and not repeated for that window: the key path must not pay the timeout on every key.
static void KlActivateGroup(unsigned group, const char *why)
{
    HKL hkl = NULL;
    AcquireSRWLockExclusive(&g_KlLock);
    if (group < g_KlGroups)
        hkl = g_KlHkl[group];
    g_KlPending = FALSE;
    ReleaseSRWLockExclusive(&g_KlLock);
    InterlockedExchange(&g_KlActiveGroup, (LONG)group);
    if (!hkl)
        return; // no Windows layout for this group: logged when the value was read
    HWND fg = GetForegroundWindow();
    DWORD_PTR res = 0;
    if (!fg || !SendMessageTimeoutW(fg, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)hkl, SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                    KL_ACTIVATE_TIMEOUT_MS, &res))
    {
        if (fg)
            LogWarning("keyboard layout: group %u (hkl %p) not delivered to the foreground window 0x%p (%S): error %lu - "
                       "tried again when another window is in front", group, (void *)hkl, (void *)fg, why, GetLastError());
        AcquireSRWLockExclusive(&g_KlLock);
        g_KlPending = TRUE;
        g_KlPendingFg = fg;
        ReleaseSRWLockExclusive(&g_KlLock);
        return;
    }
    DWORD tid = GetWindowThreadProcessId(fg, NULL);
    HKL now = GetKeyboardLayout(tid);
    LogInfo("keyboard layout: group %u -> hkl %p (%S); the foreground window's thread reads %p", group, (void *)hkl, why,
            (void *)now);
}

// The key's XKB group is deliberately not an argument (kbdlayout.h): following it cleared the pending boot switch and
// sent nothing whenever dom0 was on a layout other than its first - the group was past this one-group value's end.
void KbdLayoutOnKeyPress(void)
{
    AcquireSRWLockShared(&g_KlLock);
    BOOL pending = g_KlPending;
    HWND pendingFg = g_KlPendingFg;
    ReleaseSRWLockShared(&g_KlLock);
    if (pending && GetForegroundWindow() != pendingFg)
    {
        LONG cur = InterlockedCompareExchange(&g_KlActiveGroup, 0, 0);
        KlActivateGroup(cur >= 0 ? (unsigned)cur : 0, "another window in front after an undelivered switch");
    }
}

// Split s in place at sep into at most max fields and return the count. EMPTY fields are kept - "us++compose:rwin" has
// an empty variant - which is why this is not strtok_s (it skips them).
static unsigned KlSplit(char *s, char sep, char **out, unsigned max)
{
    unsigned n = 0;
    while (n < max)
    {
        out[n++] = s;
        char *p = strchr(s, sep);
        if (!p)
            break;
        *p = '\0';
        s = p + 1;
    }
    return n;
}

// Apply one /keyboard-layout value: load every group's Windows layout, then activate the current group.
static void KlApplyValue(const char *value)
{
    char buf[256];
    if (strlen(value) >= sizeof(buf))
    {
        LogWarning("keyboard layout: %S value of %u bytes is too long - left as it is", QDB_KBD_LAYOUT_PATH,
                   (unsigned)strlen(value));
        return;
    }
    strcpy_s(buf, sizeof(buf), value);
    char *field[3] = { "", "", "" };
    KlSplit(buf, '+', field, 3);
    char *layouts[KL_MAX_GROUPS] = { 0 }, *variants[KL_MAX_GROUPS] = { 0 };
    unsigned nl = field[0][0] ? KlSplit(field[0], ',', layouts, KL_MAX_GROUPS) : 0;
    unsigned nv = field[1][0] ? KlSplit(field[1], ',', variants, KL_MAX_GROUPS) : 0;
    if (nl == 0)
    {
        LogWarning("keyboard layout: %S value '%S' names no layout - left as it is", QDB_KBD_LAYOUT_PATH, value);
        return;
    }

    HKL hkl[KL_MAX_GROUPS] = { 0 };
    for (unsigned g = 0; g < nl; g++)
    {
        const char *variant = (g < nv && variants[g]) ? variants[g] : "";
        const WCHAR *klid = KlKlidFor(layouts[g], variant);
        if (!klid)
        {
            LogWarning("keyboard layout: dom0 group %u '%S%S%S' has no Windows equivalent here - that group is left as "
                       "Windows has it", g, layouts[g], variant[0] ? "/" : "", variant);
            continue;
        }
        hkl[g] = LoadKeyboardLayoutW(klid, KLF_SUBSTITUTE_OK);
        if (!hkl[g])
            LogWarning("keyboard layout: LoadKeyboardLayout(%s) for dom0 group %u '%S' failed: error %lu", klid, g,
                       layouts[g], GetLastError());
        else
            LogInfo("keyboard layout: dom0 group %u '%S%S%S' -> Windows %s (hkl %p)", g, layouts[g],
                    variant[0] ? "/" : "", variant, klid, (void *)hkl[g]);
    }
    if (field[2][0])
        LogInfo("keyboard layout: XKB options '%S' have no Windows counterpart - not applied", field[2]);

    AcquireSRWLockExclusive(&g_KlLock);
    memcpy(g_KlHkl, hkl, sizeof(g_KlHkl));
    g_KlGroups = nl;
    ReleaseSRWLockExclusive(&g_KlLock);

    LONG cur = InterlockedCompareExchange(&g_KlActiveGroup, 0, 0);
    KlActivateGroup(cur >= 0 && (unsigned)cur < nl ? (unsigned)cur : 0, "dom0 layout value");
}

// One read of /keyboard-layout; applies it when it differs from the last value applied.
static void KlReadAndApply(qdb_handle_t h, char **last)
{
    unsigned len = 0;
    char *v = qdb_read(h, QDB_KBD_LAYOUT_PATH, &len);
    if (!v)
    {
        if (*last)
            LogInfo("keyboard layout: %S is gone - the guest keeps its current layout", QDB_KBD_LAYOUT_PATH);
        free(*last);
        *last = NULL;
        return;
    }
    if (*last && strcmp(*last, v) == 0)
    {
        free(v);
        return;
    }
    LogInfo("keyboard layout: dom0 publishes '%S'", v);
    KlApplyValue(v);
    free(*last);
    *last = v;
}

// Watch thread, the work-area feed's shape (workarea.c WaWatchThread): read, watch, reconnect with a doubling backoff
// if qubesdb-daemon goes away. Runs for the life of the process.
static DWORD WINAPI KlWatchThread(PVOID param)
{
    UNREFERENCED_PARAMETER(param);
    char *last = NULL;
    DWORD retryMs = KL_QDB_RETRY_MIN_MS;
    unsigned failures = 0;
    for (;;)
    {
        qdb_handle_t h = qdb_open(NULL);
        if (!h)
        {
            if (++failures == 1)
                LogWarning("keyboard layout: qdb_open failed - dom0's layout is not followed until qubesdb answers");
            Sleep(retryMs);
            retryMs = retryMs * 2 > KL_QDB_RETRY_MAX_MS ? KL_QDB_RETRY_MAX_MS : retryMs * 2;
            continue;
        }
        if (failures)
            LogInfo("keyboard layout: qubesdb connection re-established after %u failed attempts", failures);
        failures = 0;
        retryMs = KL_QDB_RETRY_MIN_MS;

        KlReadAndApply(h, &last);
        if (qdb_watch(h, QDB_KBD_LAYOUT_PATH))
        {
            char *ev;
            while ((ev = qdb_read_watch(h)) != NULL)
            {
                free(ev);
                KlReadAndApply(h, &last);
            }
        }
        else
        {
            LogWarning("keyboard layout: qdb_watch(%S) failed - layout changes in dom0 are not followed until reconnect",
                       QDB_KBD_LAYOUT_PATH);
        }
        qdb_close(h);
        LogWarning("keyboard layout: qubesdb connection lost, reconnecting in %u ms", (unsigned)retryMs);
        Sleep(retryMs);
    }
}

void KbdLayoutInit(void)
{
    if (InterlockedCompareExchange(&g_KlStarted, 1, 0) != 0)
        return;
    HANDLE t = CreateThread(NULL, 0, KlWatchThread, NULL, 0, NULL);
    if (!t)
    {
        LogWarning("keyboard layout: CreateThread failed (%lu) - dom0's layout is not followed", GetLastError());
        InterlockedExchange(&g_KlStarted, 0);
        return;
    }
    CloseHandle(t);
}
