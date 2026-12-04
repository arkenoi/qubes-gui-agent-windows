/*
 * toastident.h - the TOAST IDENTITY contract between the SYSTEM gui-agent (C) and the user-session
 * notification bridge notifhost.exe (C++). Included by both, like wgcbroker_ipc.h / notifyerr.h.
 *
 * WHAT IT DECIDES (docs/ADR-toasts.md 10, accepted 2026-10-04). In seamless mode a guest toast reaches
 * the user only because the agent MAPS the shell's banner window into dom0. The bridge forwards a toast
 * whose verdict is `bridge` to dom0's own notification service; its guest banner must then never be
 * mapped, or the toast shows twice (the owner's P1). The per-application ShowBanner=0 switch that used
 * to do this is retired: it was written only AFTER a toast had forwarded (so the first toast of every
 * app doubled) and stood until the bridge exited (so a later interactive toast of that app was shown
 * nowhere). Now the AGENT holds each banner unmapped until THAT toast's verdict is known.
 *
 * THE PROBLEM THIS HEADER SOLVES: tying a banner to a notification. Measured on retail 26300 and on
 * 19045 (scratchpad/toast-banner-probe, 2026-10-04): ONE ShellExperienceHost CoreWindow 'New
 * notification' serves every toast of the session (same HWND for all), in that probe the shell showed banners
 * one at a time FIFO by arrival (a queued one appears seconds later - 6.9 s measured) - NOT how the shell
 * always behaves: toasts also STACK as several cards in this one window (2026-09-13 win11-up; win11-nfy
 * daily), and a stack is normal and required (owner 2026-11-24, docs/ADR-toasts.md 13). A new banner arrives
 * either as a collapse-and-grow cycle (396x152 -> 396x0 -> 396x43 -> 396x152) or IN PLACE (same rect, a
 * burst of EVENT_OBJECT_LOCATIONCHANGE). So neither the HWND, nor its geometry, nor timing identifies
 * the toast a banner shows. Its CONTENT does: the card's UI Automation tree carries the app display
 * name (AutomationId SenderName), the first text line (Title on 11, TitleText on 10) and the second
 * (MessageText), as unlocalized TextBlocks; the bridge sees the same strings through the listener
 * (AppInfo.DisplayInfo.DisplayName, the ToastGeneric text elements).
 *
 * THE RULE (Jev, 2026-10-04): match by CONTENT identity; use arrival order ONLY to break a tie between
 * notifications with identical text; never match by order alone - a notification that produces no
 * banner (per-app banners off in Windows, do-not-disturb, Notification Center open, an update of an
 * existing toast) would desync an order-based matcher and misroute a window-path toast to nowhere.
 *
 * NORMALIZATION (identical on both sides BY CONSTRUCTION - both compile this code): leading/trailing
 * whitespace trimmed; every run of whitespace (incl. newlines, NBSP) folded to one space - the bridge
 * joins body lines with '\n', the agent joins UIA text blocks with ' '; bidi/format marks dropped;
 * ASCII + Latin-1 letters case-folded; each field cut at TI_NORM_MAX code units. Hashes are FNV-1a 64
 * over the UTF-16 code units of the normalized field; 0 means "absent". The log token is `Combined`:
 * logs carry hashes only, never toast text or window titles (owner rule).
 *
 * SECURITY. The records live in a section the AGENT creates and the interactive user's bridge writes
 * (R/W for IU). Everything bridge-written is UNTRUSTED input to the agent: hashes are opaque, the
 * verdict is range-checked (anything else reads as `window`, the fail-open direction), ids and ticks
 * are only compared and logged, and the ring is read with a seqlock so a torn record is dropped, not
 * used. The worst a hostile user-IL writer can do is keep the user's OWN guest banners unmapped - the
 * same privilege it already has over its own notification settings. Nothing here widens what dom0
 * trusts: the agent never maps anything on the bridge's say-so, it only declines to map.
 *
 * Pure: no allocation, no I/O, no COM. Windows types where <windows.h> exists, shimmed otherwise, so
 * the offline suites (agent/gui-agent/toasthold_test.c, tools/notifhost/toasthold_bridge_test.cpp)
 * build with gcc/g++ as well as MSVC.
 *
 * VERDICT LIFECYCLE (ADR-toasts 13, "Claim, no timer"): PENDING at listing (or WINDOW/BRIDGE when the
 * listing already settles it: window-only app, allowlisted app over a live connection). PENDING leaves by
 * ONE compare-exchange from EITHER side (ThIpcClaimSeq) - the bridge's pending -> bridge|window (the
 * classifier's answer, the listing's pass), the agent's pending -> bridge at its banner's end or pending ->
 * window when it maps with the bridge down - and the winner decides; no side compares a clock. After that
 * the listing's later word on a record it owns: FORWARDED once dom0 acknowledged the forward, WINDOW when
 * the forward is given up. The agent writes Verdict (its claim) and AgentShownSeq. The agent suppresses on BRIDGE and FORWARDED, shows on WINDOW,
 * reopens a suppressed banner whose record turns WINDOW, and reopens one whose record is still BRIDGE
 * (not FORWARDED) when the bridge dies.
 *
 * THE ONE FIELD THE AGENT WRITES INTO A RECORD (docs/ADR-toasts.md 11): AgentShownSeq. When a forwarded
 * toast's dom0 action cannot be carried out in the guest, the bridge turns the record WINDOW (rule 4 of
 * ADR-toasts 10 reopens the banner if it is still displayed) and must then know whether a banner was
 * there to reopen: on every pass in which the agent maps a banner for a record that reads window (the
 * correction, or a banner already visible) it stores THAT RECORD'S SEQUENCE into the field. The bridge
 * reads "shown" only when the field equals the sequence it asks about and the slot still holds that
 * sequence. The mark carries the sequence, not a flag, because the agent's store races the bridge's
 * republish of the slot (find the slot, then store): a flag stored late would land on the NEXT toast's
 * record and read as its banner shown - a failed dom0 action on that toast would then go unreported.
 * A late store of the old sequence can never equal the new one. No mark within the bridge's bound means
 * the banner had already gone - the bridge then tells the user through a dom0 error notice. The field
 * is carved from the record's reserved tail: the layout, size and ABI number are unchanged, an older
 * agent never writes it (the bridge then always falls to the notice), an older bridge never reads it.
 */
#ifndef QWT_TOASTIDENT_H
#define QWT_TOASTIDENT_H

#include <stddef.h>

#ifdef _WIN32
#include <windows.h>
#else
/* Shims for the offline suites on a non-Windows host. WCHAR is a UTF-16 code unit on BOTH sides. */
#include <stdint.h>
typedef uint16_t WCHAR;
typedef int32_t  LONG;
typedef uint32_t ULONG;
typedef unsigned int UINT;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uint64_t ULONGLONG;
typedef int      BOOL;
#ifndef TRUE
#define TRUE  1
#define FALSE 0
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* MSVC's C front end spells inline as __inline; gcc/g++ accept it too. */
#ifndef TI_INLINE
#define TI_INLINE static __inline
#endif

/* --- atomics for the shared ring (one spelling per toolchain) ------------------------------- */
#ifdef _WIN32
#define TI_LOAD32(p)        ((LONG)InterlockedCompareExchange((volatile LONG*)(p), 0, 0))
#define TI_STORE32(p, v)    ((void)InterlockedExchange((volatile LONG*)(p), (LONG)(v)))
#define TI_INC32(p)         ((LONG)InterlockedIncrement((volatile LONG*)(p)))
#define TI_BARRIER()        MemoryBarrier()
#else
#define TI_LOAD32(p)        ((LONG)__atomic_load_n((volatile LONG*)(p), __ATOMIC_SEQ_CST))
#define TI_STORE32(p, v)    __atomic_store_n((volatile LONG*)(p), (LONG)(v), __ATOMIC_SEQ_CST)
#define TI_INC32(p)         ((LONG)__atomic_add_fetch((volatile LONG*)(p), 1, __ATOMIC_SEQ_CST))
#define TI_BARRIER()        __atomic_thread_fence(__ATOMIC_SEQ_CST)
#endif

/* Compare-exchange: returns the value SEEN; the store happened iff that equals `expected`. */
TI_INLINE LONG TiCas32(volatile LONG* p, LONG newv, LONG expected)
{
#ifdef _WIN32
    return InterlockedCompareExchange(p, newv, expected);
#else
    LONG e = expected;
    __atomic_compare_exchange_n(p, &e, newv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return e;
#endif
}

/* --- normalization ----------------------------------------------------------------------- */

/* Code units kept per field AFTER normalization. The same cut on both sides, so a long body hashes
 * identically however it was truncated by the shell's layout (UIA reports the full Text property). */
#define TI_NORM_MAX     512
/* The message prefix hashed separately: the first TI_PREFIX_UNITS normalized units. Tolerates a body
 * the banner renders differently from the listener's text elements (an attribution line appended, a
 * third text line in its own block, an elided tail) without weakening the title+sender key. */
#define TI_PREFIX_UNITS 24

TI_INLINE int TiIsSpace(WCHAR c)
{
    return c == 0x20 || c == 0x09 || c == 0x0A || c == 0x0D || c == 0x0B || c == 0x0C ||
           c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200B) ||
           c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

/* Format controls Windows text stacks insert and UIA may or may not surface: bidi marks/embeddings/
 * isolates, the BOM/ZWNBSP, soft hyphen. Dropped outright on both sides. */
TI_INLINE int TiIsDropped(WCHAR c)
{
    return c == 0x200E || c == 0x200F || (c >= 0x202A && c <= 0x202E) ||
           (c >= 0x2066 && c <= 0x2069) || c == 0xFEFF || c == 0xAD || c == 0x200C || c == 0x200D;
}

TI_INLINE WCHAR TiFold(WCHAR c)
{
    if (c >= 'A' && c <= 'Z') return (WCHAR)(c + 32);
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return (WCHAR)(c + 32);   /* Latin-1 capitals */
    return c;
}

/* Normalizes `in` (NUL-terminated; NULL = empty) into out[cap]; returns the normalized length (never
 * writes a terminator - callers hash by length). Deterministic for both compilers. */
TI_INLINE size_t TiNormalize(const WCHAR* in, WCHAR* out, size_t cap)
{
    size_t n = 0;
    int pendingSpace = 0;
    if (!in || cap == 0) return 0;
    for (; *in; in++)
    {
        WCHAR c = *in;
        if (TiIsDropped(c)) continue;
        if (TiIsSpace(c)) { pendingSpace = (n > 0); continue; }   /* leading space never emitted */
        if (pendingSpace) { if (n < cap) out[n++] = 0x20; pendingSpace = 0; }
        if (n < cap) out[n++] = TiFold(c);
        if (n >= cap) break;
    }
    return n;   /* a trailing run of spaces is never emitted: pendingSpace is dropped at the end */
}

/* FNV-1a 64 over UTF-16 code units, byte-wise little-endian. 0 is reserved for "absent"; a real hash
 * that lands on 0 is mapped to 1 (both sides). */
TI_INLINE UINT64 TiHashUnits(const WCHAR* s, size_t n)
{
    UINT64 h = 1469598103934665603ULL;
    size_t i;
    if (n == 0) return 0;
    for (i = 0; i < n; i++)
    {
        h ^= (UINT64)(s[i] & 0xFF);  h *= 1099511628211ULL;
        h ^= (UINT64)(s[i] >> 8);    h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

/* --- the identity ------------------------------------------------------------------------ */

typedef struct _TOAST_IDENT
{
    UINT64 Sender;         /* app display name; 0 = absent on this side */
    UINT64 Title;          /* first text line;   0 = absent */
    UINT64 Message;        /* remaining text;    0 = absent */
    UINT64 MessagePrefix;  /* first TI_PREFIX_UNITS units of the normalized message; 0 = absent */
    UINT64 Combined;       /* the LOG TOKEN: hash over sender|title|message normalized; 0 = nothing */
} TOAST_IDENT;

/* Builds the identity from three NUL-terminated strings (any may be NULL/empty). The bridge passes
 * (DisplayName, text[0], text[1..] joined by '\n'); the agent passes (SenderName, Title|TitleText,
 * MessageText blocks joined by ' '). TiNormalize makes those two spellings of the body identical. */
TI_INLINE void TiIdentFromTexts(const WCHAR* sender, const WCHAR* title, const WCHAR* message,
                                TOAST_IDENT* out)
{
    WCHAR s[TI_NORM_MAX], t[TI_NORM_MAX], m[TI_NORM_MAX];
    size_t ns = TiNormalize(sender, s, TI_NORM_MAX);
    size_t nt = TiNormalize(title, t, TI_NORM_MAX);
    size_t nm = TiNormalize(message, m, TI_NORM_MAX);
    UINT64 h = 1469598103934665603ULL;
    size_t i;
    out->Sender = TiHashUnits(s, ns);
    out->Title = TiHashUnits(t, nt);
    out->Message = TiHashUnits(m, nm);
    out->MessagePrefix = TiHashUnits(m, nm < TI_PREFIX_UNITS ? nm : TI_PREFIX_UNITS);
    if (ns == 0 && nt == 0 && nm == 0) { out->Combined = 0; return; }
    /* Combined: the three normalized fields with 0x1F between them, hashed as one string. */
    for (i = 0; i < ns; i++) { h ^= (UINT64)(s[i] & 0xFF); h *= 1099511628211ULL; h ^= (UINT64)(s[i] >> 8); h *= 1099511628211ULL; }
    h ^= 0x1F; h *= 1099511628211ULL;
    for (i = 0; i < nt; i++) { h ^= (UINT64)(t[i] & 0xFF); h *= 1099511628211ULL; h ^= (UINT64)(t[i] >> 8); h *= 1099511628211ULL; }
    h ^= 0x1F; h *= 1099511628211ULL;
    for (i = 0; i < nm; i++) { h ^= (UINT64)(m[i] & 0xFF); h *= 1099511628211ULL; h ^= (UINT64)(m[i] >> 8); h *= 1099511628211ULL; }
    out->Combined = h ? h : 1;
}

/* --- the banner's UIA element names (both id sets, measured 2026-10-04) --------------------- */
/* The card: AutomationId NormalToastView on 10 and 11 (its ClassName differs - FlexibleToastView on
 * 11 only - and is NOT keyed on); a reminder/alarm card is PriorityToastView, and the second and third
 * cards of a stack are PriorityToastView2, PriorityToastView3 (win11r 26300, 2026-11-24). The card's
 * Name is a LOCALIZED composite and is NOT parsed. */
TI_INLINE int TiUnitsEqualAscii(const WCHAR* s, const char* ascii)
{
    size_t i;
    if (!s) return 0;
    for (i = 0; ascii[i]; i++) if (s[i] != (WCHAR)(unsigned char)ascii[i]) return 0;
    return s[i] == 0;
}
TI_INLINE int TiUnitsStartWithAscii(const WCHAR* s, const char* ascii)
{
    size_t i;
    if (!s) return 0;
    for (i = 0; ascii[i]; i++) if (s[i] != (WCHAR)(unsigned char)ascii[i]) return 0;
    return 1;
}
/* `ascii` followed by nothing but decimal digits: the card ids a stack numbers from its second card. */
TI_INLINE int TiUnitsEqualAsciiThenDigits(const WCHAR* s, const char* ascii)
{
    size_t i;
    if (!TiUnitsStartWithAscii(s, ascii)) return 0;
    for (i = 0; ascii[i]; i++) {}
    for (; s[i]; i++) if (s[i] < L'0' || s[i] > L'9') return 0;
    return 1;
}
TI_INLINE int TiIsCardAutomationId(const WCHAR* aid)
{
    return TiUnitsEqualAsciiThenDigits(aid, "NormalToastView") || TiUnitsEqualAsciiThenDigits(aid, "PriorityToastView");
}

/* --- a card stack's shown run (ADR-toasts 13) ------------------------------------------------
 * A stacked banner is ONE window holding several cards, newest on top. dom0 must show a card at most
 * once: a card the bridge forwarded is shown by dom0's own notification, so the window must not show
 * it too (no doubles). The window is ONE rectangle in dom0, so what it can show is one contiguous run
 * of cards. TiCardRun takes the window rect and the card rects top to bottom, each with a flag
 * "not shown here", and writes the crop insets of the contiguous run of shown cards that holds the
 * BOTTOM-MOST shown card (the oldest: the one dom0 has been showing longest). *gap counts shown cards
 * outside that run - cards this rectangle cannot show (QGATOASTCARDGAP). Returns 0 when there is
 * nothing to override: every card shown (the crop worker's union stands), none shown (the hold's own
 * decision stands), or a rect outside the window. Measured, win11r 26300, 2026-11-24: window
 * (4724,1071)-(5120,1392), forwarded card (4740,1101) 364x109 on top, reminder (4740,1222) 364x157 at
 * the bottom -> insets l=16 t=151 r=16 b=13, the reminder alone, as it was before the other stacked. */
typedef struct _TI_CARD_BOX { LONG Left, Top, Right, Bottom; } TI_CARD_BOX;
TI_INLINE int TiCardRun(const TI_CARD_BOX* raw, const TI_CARD_BOX* cards, const int* excluded, int n,
                        TI_CARD_BOX* insets, int* runTop, int* runBottom, int* gap)
{
    int k, top, bottom, shown = 0;
    LONG l, r;
    *gap = 0;
    if (!raw || !cards || !excluded || n <= 0) return 0;
    for (k = 0; k < n; k++)
    {
        if (cards[k].Left < raw->Left || cards[k].Top < raw->Top || cards[k].Right > raw->Right ||
            cards[k].Bottom > raw->Bottom || cards[k].Right <= cards[k].Left || cards[k].Bottom <= cards[k].Top)
            return 0;
        if (!excluded[k]) shown++;
    }
    if (shown == 0 || shown == n) return 0;
    for (bottom = n - 1; bottom >= 0 && excluded[bottom]; bottom--) {}
    for (top = bottom; top > 0 && !excluded[top - 1]; top--) {}
    *gap = shown - (bottom - top + 1);
    l = cards[top].Left; r = cards[top].Right;
    for (k = top + 1; k <= bottom; k++)
    {
        if (cards[k].Left < l) l = cards[k].Left;
        if (cards[k].Right > r) r = cards[k].Right;
    }
    insets->Left = l - raw->Left;
    insets->Top = cards[top].Top - raw->Top;
    insets->Right = raw->Right - r;
    insets->Bottom = raw->Bottom - cards[bottom].Bottom;
    *runTop = top;
    *runBottom = bottom;
    return 1;
}
TI_INLINE int TiIsSenderAutomationId(const WCHAR* aid)  { return TiUnitsEqualAscii(aid, "SenderName"); }
TI_INLINE int TiIsTitleAutomationId(const WCHAR* aid)   { return TiUnitsEqualAscii(aid, "Title") || TiUnitsEqualAscii(aid, "TitleText"); }
/* MessageText, and any numbered sibling a build may add (MessageText2...). DismissTextBlock, VerbText
 * (button labels) and the empty-id blocks are not message text. */
TI_INLINE int TiIsMessageAutomationId(const WCHAR* aid) { return TiUnitsStartWithAscii(aid, "MessageText"); }

/* --- matching ---------------------------------------------------------------------------- */

typedef enum _TI_MATCH
{
    TiMatchNone = 0,
    TiMatchPartial = 1,   /* same sender (or one side has none) and title; message differs or is missing on one side */
    TiMatchFull = 2       /* ...and the message matches (exactly, or by its prefix) */
} TI_MATCH;

TI_INLINE TI_MATCH TiMatch(const TOAST_IDENT* rec, const TOAST_IDENT* seen)
{
    /* The title is the key: a toast with no title on either side cannot be tied to anything. */
    if (rec->Title == 0 || seen->Title == 0 || rec->Title != seen->Title) return TiMatchNone;
    /* Two different senders with the same title are two different toasts. One side lacking the sender
     * (the listener can fail to resolve AppInfo) is not evidence against. */
    if (rec->Sender && seen->Sender && rec->Sender != seen->Sender) return TiMatchNone;
    if (rec->Message == seen->Message) return TiMatchFull;                         /* incl. both absent */
    if (rec->Message && seen->Message && rec->MessagePrefix == seen->MessagePrefix) return TiMatchFull;
    return TiMatchPartial;
}

typedef struct _TI_CANDIDATE
{
    TOAST_IDENT Ident;
    UINT64      ArrivalTick;   /* the bridge's listing tick: FIFO order */
    LONG        Seq;           /* the record's publish sequence (log/bookkeeping only) */
    int         Eligible;      /* unconsumed, within its TTL - decided by the caller */
} TI_CANDIDATE;

/* Is candidate `a` EARLIER than candidate `b`? By arrival tick; equal ticks (several toasts listed in
 * one bridge pass carry the same tick) by publish SEQUENCE - never by ring slot, which reorders across
 * a wrap (slot 0 holds the newest record once the ring has turned; review #12). */
TI_INLINE int TiEarlier(const TI_CANDIDATE* a, const TI_CANDIDATE* b)
{
    return a->ArrivalTick < b->ArrivalTick || (a->ArrivalTick == b->ArrivalTick && a->Seq < b->Seq);
}

/* Picks the record a displayed banner belongs to. FULL matches win; among several, the EARLIEST
 * (TiEarlier: arrival, then sequence - the shell shows banners FIFO, so identical toasts resolve in
 * order). A PARTIAL match is accepted only when it is the ONLY candidate carrying that sender+title -
 * with two of them the message is the only discriminator and it disagreed, so nothing is claimed (the
 * caller fails open and logs it). Returns the index or -1; *quality says which kind matched. */
TI_INLINE int TiSelect(const TI_CANDIDATE* c, int n, const TOAST_IDENT* seen, TI_MATCH* quality)
{
    int best = -1, partial = -1, partials = 0, i;
    TI_MATCH q = TiMatchNone;
    for (i = 0; i < n; i++)
    {
        TI_MATCH m;
        if (!c[i].Eligible) continue;
        m = TiMatch(&c[i].Ident, seen);
        if (m == TiMatchFull)
        {
            if (best < 0 || TiEarlier(&c[i], &c[best])) best = i;
            q = TiMatchFull;
        }
        else if (m == TiMatchPartial)
        {
            partials++;
            if (partial < 0 || TiEarlier(&c[i], &c[partial])) partial = i;
        }
    }
    if (best < 0 && partials == 1) { best = partial; q = TiMatchPartial; }
    if (quality) *quality = (best >= 0) ? q : TiMatchNone;
    return best;
}

/* --- THE SHARED RING: bridge -> agent, per-notification records ----------------------------- */
/* The agent creates the section (SYSTEM full; interactive user R/W) and the auto-reset VERDICT event
 * (IU: SYNCHRONIZE|MODIFY_STATE), tells the bridge they exist with a bare --hold on its command line (the bridge
 * derives both names from its --alive name: one nonce'd prefix, suffixes _hold and _verdict - two more names put
 * the task's /tr over Task Scheduler's 261 characters),
 * and keeps the event in its main loop's wait array. The bridge writes a record when it lists a new
 * toast (verdict pending, or final at once) and updates the verdict in place when it is decided; every
 * write ends with SetEvent. Nothing polls: the agent re-examines a held banner when the event fires,
 * when its own identity read lands, or at its bounded fail-open deadline. */

#define TH_IPC_MAGIC     0x54534E51u   /* 'QNST' */
#define TH_IPC_ABI       2u    /* 2: the Verdict word carries its record's sequence (ThVerdictWord) - a mixed install fails ThIpcValid */
#define TH_IPC_RECORDS   32            /* toasts are sparse; a record outlives any hold by a wide margin */

#define TH_VERDICT_NONE      0         /* empty slot */
#define TH_VERDICT_PENDING   1         /* listed, verdict not yet known */
#define TH_VERDICT_BRIDGE    2         /* to be forwarded to dom0: the banner is never mapped */
#define TH_VERDICT_WINDOW    3         /* window path: the banner is mapped */
#define TH_VERDICT_FORWARDED 4         /* forwarded AND acknowledged by dom0: the suppression stands even if the
                                          bridge dies now (a `bridge` without this is reopened on bridge death) */

/* How long a SHOWN banner's new frames may be held for a read to name them (the settle hold, ADR-toasts 13) - the one use
 * left. NOT a verdict bound, and the bridge never reads it. */
#define TH_HOLD_BOUND_MS      3000
/* THE BANNER'S END, on the AGENT's clock only (ADR-toasts 13, "Claim, no timer"): this long after a held banner's first
 * sight the agent stops waiting for its verdict. It does NOT map it: it claims the record pending -> bridge
 * (ThIpcClaimSeq) and the bridge forwards the toast to dom0 - mapped this late, the banner would be dismissed by the shell
 * before anyone saw it (its life is ~6 s, p5 6.03 s over 1077 banners). */
#define TH_BANNER_END_MS      4500
/* A REMINDER'S END (ThCoreBannerDue): a reminder card (PriorityToastView*) stays on screen until the user acts - measured
 * 37-63 s on 2026-12-03, every one ended by the harness - so its hold waits this long for the verdict before the claim.
 * Bounded so a reminder whose verdict never comes still reaches dom0; sized for a machine 5x slower than the rig, whose
 * listing + classification took up to ~3 s. */
#define TH_REMINDER_END_MS    30000
/* A record older than this can no longer be the toast of a banner appearing now (the shell's queue drains far faster).
 * BOTH sides stop at it: the agent stops matching and scanning a record, and the bridge stops waiting for the agent's word
 * on a window record nobody showed (ADR-toasts 13). */
#define TH_RECORD_TTL_MS    120000
/* THE SHELL'S QUEUE, measured on the toast-hold harness's queued pairs (win11r, 55 runs 2026-11-22..30; S3i/S3ii/S3iii,
 * the second toast fired 0.8 s after the first): a toast the shell queues behind a shown banner gets its own banner in
 * place in that banner (most pairs), or as a new banner 0.07-6.85 s after that banner left (22 pairs), or - the shell
 * deferring it (5 of 46 S3iii pairs) - 29.34-29.51 s after the toast was fired, which was 23.80-24.08 s after the banner
 * ahead left; that banner had lived 6.05-6.09 s each time, so the data cannot tell which of the two the deferral counts
 * from. The no-banner scan claims a queued toast only once both have passed, each the measured maximum plus
 * TH_BANNER_END_MS, which also covers the late banner's first read (1.0 s on that rig). */
#define TH_QUEUE_AFTER_END_MS  (24080 + TH_BANNER_END_MS)
#define TH_QUEUE_AFTER_LIST_MS (29510 + TH_BANNER_END_MS)

TI_INLINE BOOL TiVerdictSuppresses(LONG v) { return v == TH_VERDICT_BRIDGE || v == TH_VERDICT_FORWARDED; }

/* THE VERDICT WORD NAMES ITS RECORD: (sequence << 3) | TH_VERDICT_*. Every compare-exchange compares the whole word, so one
 * that lands after the bridge republished the slot finds another sequence and fails - the reason AgentShownSeq stores a
 * sequence and not a flag. Unsigned shifts only (C99 and C++17). */
#define TH_VERDICT_BITS 3
TI_INLINE LONG ThVerdictWord(LONG seq, LONG verdict)
{
    return (LONG)((((ULONG)seq) << TH_VERDICT_BITS) | ((ULONG)verdict & 7u));
}
TI_INLINE LONG ThVerdictOf(LONG word, LONG seq)
{
    return ((ULONG)word >> TH_VERDICT_BITS) == ((((ULONG)seq) << TH_VERDICT_BITS) >> TH_VERDICT_BITS)
               ? (LONG)((ULONG)word & 7u) : TH_VERDICT_NONE;
}

#define TH_REC_FLAG_ALLOWLISTED 0x1u   /* informational only */
#define TH_REC_FLAG_WINDOWONLY  0x2u
#define TH_REC_FLAG_NO_SENDER   0x4u   /* the listener could not resolve the app display name */
#define TH_REC_FLAG_GONE        0x8u   /* the toast left the bridge's listing (dismissed, cleared, removed by its app): the
                                          agent's no-banner scan never claims it - there is nothing left to forward */

/* The agent's word on a record, as ThIpcAgentState reports it (the one agent-written field, see the header). */
#define TH_AGENT_NONE   0              /* the agent has not mapped a banner for this record */
#define TH_AGENT_SHOWN  1              /* the agent maps (or mapped) a banner showing this toast: stored on every pass whose
                                          decision is SHOW with this record's verdict read as window */

typedef struct _TH_IPC_RECORD
{
    volatile LONG Seq;        /* 0 = empty; else the publish sequence - written LAST (seqlock) */
    volatile LONG Verdict;    /* TH_VERDICT_*, updated in place */
    UINT32 NotifId;           /* the guest notification id (logs, verdict updates) */
    UINT32 Flags;
    UINT64 ArrivalTick;       /* GetTickCount64 at listing - one system clock for both processes */
    UINT64 AumidHash;         /* FNV-1a of the AUMID (logs/diagnosis only) */
    TOAST_IDENT Ident;
    volatile LONG AgentShownSeq; /* AGENT-written, bridge-read: the sequence of the record the agent mapped a banner for
                                    (== Seq: shown; anything else: not) - a sequence, never a flag, see the header */
    volatile LONG NoClaimSeq;    /* BRIDGE-written, agent-read: the sequence of a record the bridge wrote off to its banner
                                    (its forward given up, or a failed dom0 click; == Seq: no claim moves it to `bridge`,
                                    the banner is its only way). Stored BEFORE the record turns `window` (ThIpcMarkNoClaim).
                                    A sequence, never a flag: the click thread's store races the listing's reuse of the slot */
} TH_IPC_RECORD;              /* 80 bytes */

typedef struct _TH_IPC_HEADER
{
    volatile LONG Magic;       /* agent: written LAST at creation */
    LONG Abi;
    LONG RecordCount;          /* TH_IPC_RECORDS */
    volatile LONG BridgeAlive; /* bridge: 1 while its main loop runs, 0 at exit */
    volatile LONG NextSeq;     /* bridge: last sequence handed out */
    volatile LONG Seamless;    /* agent: 1 while the guest is in SEAMLESS mode (the hold exists: banners are windows the
                                  agent maps or withholds); 0 in non-seamless/fullscreen mode, where the guest draws its
                                  banner inside the one desktop window and nothing can withhold it - the bridge then
                                  FORWARDS NOTHING (every toast takes the window path), or every forwarded toast would
                                  double (docs/ADR-toasts.md 10). Updated by the agent on every mode switch. */
    UINT64 BridgeStartTick;
    volatile LONG GoingDown;   /* agent: 1 while the session is going down (WM_QUERYENDSESSION until a cancel). With
                                  Seamless set, the bridge's own launches refuse (docs/ADR-supervision.md item 2b, by
                                  mode). The bridge cannot open the SYSTEM-only going-down latch; this is its copy. */
    volatile LONG HoldActive;  /* agent: 1 when its toast hold runs (ToastHoldInit decided it). The bridge then never gives a
                                  toast up by counting listing passes: a pending record waits for a claim, and a window
                                  record is done only when the agent marks it shown - else the agent's no-banner scan claims
                                  it for the bridge (ADR-toasts 13). 0: nobody claims, the bridge routes alone. */
    UINT64 Reserved[3];
} TH_IPC_HEADER;              /* 64 bytes */

#define TH_IPC_BYTES (sizeof(TH_IPC_HEADER) + (size_t)TH_IPC_RECORDS * sizeof(TH_IPC_RECORD))

TI_INLINE TH_IPC_RECORD* ThIpcRecords(TH_IPC_HEADER* h) { return (TH_IPC_RECORD*)(h + 1); }
TI_INLINE const TH_IPC_RECORD* ThIpcRecordsC(const TH_IPC_HEADER* h) { return (const TH_IPC_RECORD*)(h + 1); }

/* Creator (agent) side: zero the block and publish the header, Magic last. */
TI_INLINE void ThIpcInit(TH_IPC_HEADER* h)
{
    size_t i;
    unsigned char* p = (unsigned char*)h;
    for (i = 0; i < TH_IPC_BYTES; i++) p[i] = 0;
    h->Abi = (LONG)TH_IPC_ABI;
    h->RecordCount = TH_IPC_RECORDS;
    TI_BARRIER();
    TI_STORE32(&h->Magic, (LONG)TH_IPC_MAGIC);
}

TI_INLINE BOOL ThIpcValid(const TH_IPC_HEADER* h)
{
    return h && TI_LOAD32(&h->Magic) == (LONG)TH_IPC_MAGIC && h->Abi == (LONG)TH_IPC_ABI &&
           h->RecordCount == TH_IPC_RECORDS;
}

/* Writer (bridge) side: one record per listed notification. Returns the sequence (>= 1). The slot is
 * invalidated (Seq=0) before its fields change and republished after, so a concurrent reader either
 * sees the old record whole, nothing, or the new record whole - never a mix. */
TI_INLINE LONG ThIpcPublish(TH_IPC_HEADER* h, UINT32 notifId, UINT32 flags, UINT64 aumidHash,
                            const TOAST_IDENT* ident, LONG verdict, UINT64 arrivalTick)
{
    LONG seq = TI_INC32(&h->NextSeq);
    TH_IPC_RECORD* r = &ThIpcRecords(h)[(UINT32)(seq - 1) % TH_IPC_RECORDS];
    if (seq <= 0) { TI_STORE32(&h->NextSeq, 1); seq = 1; r = &ThIpcRecords(h)[0]; }   /* 2^31 toasts: wrap */
    TI_STORE32(&r->Seq, 0);
    TI_BARRIER();
    r->NotifId = notifId;
    r->Flags = flags;
    r->ArrivalTick = arrivalTick;
    r->AumidHash = aumidHash;
    r->Ident = *ident;
    TI_STORE32(&r->AgentShownSeq, 0);   /* hygiene only: a stale mark could never equal the new sequence anyway */
    TI_STORE32(&r->NoClaimSeq, 0);      /* the same */
    TI_STORE32(&r->Verdict, ThVerdictWord(seq, verdict));
    TI_BARRIER();
    TI_STORE32(&r->Seq, seq);
    return seq;
}

/* BRIDGE ONLY, listing thread (the one writer of Flags, so a load and a store race nobody): the toast of the record in
 * slot `index` with sequence `seq` is no longer listed - set TH_REC_FLAG_GONE. FALSE when the slot holds another record. */
TI_INLINE BOOL ThIpcMarkGone(TH_IPC_HEADER* h, int index, LONG seq)
{
    TH_IPC_RECORD* r;
    if (!h || index < 0 || index >= TH_IPC_RECORDS || seq == 0) return FALSE;
    r = &ThIpcRecords(h)[index];
    if (TI_LOAD32(&r->Seq) != seq) return FALSE;
    TI_STORE32(&r->Flags, TI_LOAD32(&r->Flags) | (LONG)TH_REC_FLAG_GONE);
    return TI_LOAD32(&r->Seq) == seq;
}

/* BRIDGE ONLY, any thread: the newest record of notification `notifId` is written off to its banner - its own sequence
 * goes into NoClaimSeq. Called BEFORE the record turns `window`, so an agent claim that wins window -> bridge afterwards
 * reads it and undoes itself (ThIpcNoClaimSeq). A store landing on a slot the listing republished meanwhile names the
 * old sequence and reads as nothing. FALSE when no record holds that id. */
TI_INLINE BOOL ThIpcMarkNoClaim(TH_IPC_HEADER* h, UINT32 notifId)
{
    int i, best = -1;
    LONG bestSeq = 0;
    TH_IPC_RECORD* recs;
    if (!h) return FALSE;
    recs = ThIpcRecords(h);
    for (i = 0; i < TH_IPC_RECORDS; i++)
    {
        LONG s = TI_LOAD32(&recs[i].Seq);
        if (s != 0 && recs[i].NotifId == notifId && (best < 0 || s > bestSeq)) { best = i; bestSeq = s; }
    }
    if (best < 0) return FALSE;
    TI_STORE32(&recs[best].NoClaimSeq, bestSeq);
    return TRUE;
}

/* The slot holding sequence `seq`, or -1 (the record was overwritten by the ring turning, or never existed). */
TI_INLINE int ThIpcFindSeq(const TH_IPC_HEADER* h, LONG seq)
{
    int i;
    if (!h || seq == 0) return -1;
    for (i = 0; i < TH_IPC_RECORDS; i++)
        if (TI_LOAD32(&ThIpcRecordsC(h)[i].Seq) == seq) return i;
    return -1;
}

/* TRUE when the bridge wrote the record with sequence `seq` off to its banner (its NoClaimSeq names that sequence). */
TI_INLINE BOOL ThIpcNoClaimSeq(const TH_IPC_HEADER* h, LONG seq)
{
    const int i = ThIpcFindSeq(h, seq);
    return i >= 0 && TI_LOAD32(&ThIpcRecordsC(h)[i].NoClaimSeq) == seq;
}

/* THE CLAIM (ADR-toasts 13, "Claim, no timer"): ONE compare-exchange on the record with sequence `seq`, from -> to.
 * Returns what the record holds AFTER the attempt: `to` when this call stored it, the other side's verdict when that
 * side was first, TH_VERDICT_NONE when the record is not in the ring. *won (optional): THIS call made the move. No clock.
 * A store into a slot being republished (Seq 0, old word still there) is overwritten by the publish; the re-read of Seq
 * then reports the record gone - the bridge cannot find it by id any more either. */
TI_INLINE LONG ThIpcClaimSeq(TH_IPC_HEADER* h, LONG seq, LONG from, LONG to, BOOL* won)
{
    int i = ThIpcFindSeq(h, seq);
    LONG seen;
    if (won) *won = FALSE;
    if (i < 0) return TH_VERDICT_NONE;
    seen = TiCas32(&ThIpcRecords(h)[i].Verdict, ThVerdictWord(seq, to), ThVerdictWord(seq, from));
    TI_BARRIER();
    if (TI_LOAD32(&ThIpcRecordsC(h)[i].Seq) != seq) return TH_VERDICT_NONE;
    if (seen == ThVerdictWord(seq, from)) { if (won) *won = TRUE; return to; }
    return ThVerdictOf(seen, seq);
}

/* Writer (bridge) side, by notification id (the newest record). onlyIfPending: the bridge's CLAIM pending -> verdict;
 * TRUE only when this call won it. Otherwise the listing's later word on a record it owns (bridge -> forwarded on dom0's
 * ack, bridge -> window when the forward is given up, forwarded -> window on a failed dom0 click): a compare-exchange
 * loop on the tagged word, so a republished slot is left alone. *seqOut (optional): the record's sequence, found or not
 * stored, for the agent-mark read-back (ThIpcAgentState). *heldOut (optional): the verdict the record holds after the
 * call (TH_VERDICT_NONE: not in the ring). */
TI_INLINE BOOL ThIpcSetVerdictSeq(TH_IPC_HEADER* h, UINT32 notifId, LONG verdict, BOOL onlyIfPending, LONG* seqOut, LONG* heldOut)
{
    int i, best = -1;
    LONG bestSeq = 0;
    TH_IPC_RECORD* recs = ThIpcRecords(h);
    if (seqOut) *seqOut = 0;
    if (heldOut) *heldOut = TH_VERDICT_NONE;
    for (i = 0; i < TH_IPC_RECORDS; i++)
    {
        LONG s = TI_LOAD32(&recs[i].Seq);
        if (s != 0 && recs[i].NotifId == notifId && (best < 0 || s > bestSeq)) { best = i; bestSeq = s; }
    }
    if (best < 0) return FALSE;
    if (seqOut) *seqOut = bestSeq;
    if (onlyIfPending)
    {
        BOOL won = FALSE;
        const LONG held = ThIpcClaimSeq(h, bestSeq, TH_VERDICT_PENDING, verdict, &won);
        if (heldOut) *heldOut = held;
        return won;
    }
    for (;;)
    {
        const LONG w = TI_LOAD32(&recs[best].Verdict);
        if (ThVerdictOf(w, bestSeq) == TH_VERDICT_NONE) return FALSE;
        if (TiCas32(&recs[best].Verdict, ThVerdictWord(bestSeq, verdict), w) == w) break;
    }
    if (heldOut) *heldOut = verdict;
    return TRUE;
}

TI_INLINE BOOL ThIpcSetVerdict(TH_IPC_HEADER* h, UINT32 notifId, LONG verdict, BOOL onlyIfPending)
{
    return ThIpcSetVerdictSeq(h, notifId, verdict, onlyIfPending, (LONG*)0, (LONG*)0);
}

/* AGENT side, the store itself: "I map a banner for the record with sequence `seq`" into `slot`. This is the
 * step that can race the bridge's republish of the slot (the agent found the slot a moment ago): what it
 * stores is the SEQUENCE, so a store that lands on a republished slot carries a sequence that record does
 * not have and reads as none. Exposed for the suites, which interleave it with a publish. */
TI_INLINE void ThIpcAgentStoreShown(TH_IPC_HEADER* h, int slot, LONG seq)
{
    TI_STORE32(&ThIpcRecords(h)[slot].AgentShownSeq, seq);
}

/* AGENT side: mark the record with sequence `seq` as shown (nothing happens when the record is gone). Returns 1 when
 * this call set the mark - the agent re-marks on every SHOW pass, and only the first one has news for the bridge. */
TI_INLINE int ThIpcAgentMarkShown(TH_IPC_HEADER* h, LONG seq)
{
    int i = ThIpcFindSeq(h, seq);
    if (i < 0 || TI_LOAD32(&ThIpcRecords(h)[i].AgentShownSeq) == seq) return 0;
    ThIpcAgentStoreShown(h, i, seq);
    return 1;
}

/* Bridge side: the agent's mark on the record with sequence `seq`: TH_AGENT_SHOWN only when the slot that
 * holds `seq` carries a mark FOR `seq`; TH_AGENT_NONE when the record is gone (a gone record cannot have a
 * banner the agent would map for it), when the mark names another sequence (a late store from the slot's
 * previous toast), or when the slot was republished between the lookup and the load. */
TI_INLINE LONG ThIpcAgentState(const TH_IPC_HEADER* h, LONG seq)
{
    int i = ThIpcFindSeq(h, seq);
    LONG v;
    if (i < 0) return TH_AGENT_NONE;
    v = TI_LOAD32(&ThIpcRecordsC(h)[i].AgentShownSeq);
    TI_BARRIER();
    if (TI_LOAD32(&ThIpcRecordsC(h)[i].Seq) != seq) return TH_AGENT_NONE;
    return v == seq ? TH_AGENT_SHOWN : TH_AGENT_NONE;
}

/* Reader (agent) side: a consistent copy of slot `index`, or FALSE for an empty/torn slot (retry on
 * the next pass - the writer's next SetEvent or the hold's deadline brings one). The copy's Verdict is
 * range-checked: anything but PENDING/BRIDGE/FORWARDED reads as WINDOW (fail open). */
TI_INLINE BOOL ThIpcRead(const TH_IPC_HEADER* h, int index, TH_IPC_RECORD* out)
{
    const TH_IPC_RECORD* r;
    LONG s1, s2, v;
    if (!h || index < 0 || index >= TH_IPC_RECORDS || !out) return FALSE;
    r = &ThIpcRecordsC(h)[index];
    s1 = TI_LOAD32(&r->Seq);
    if (s1 == 0) return FALSE;
    TI_BARRIER();
    out->NotifId = r->NotifId;
    out->Flags = r->Flags;
    out->ArrivalTick = r->ArrivalTick;
    out->AumidHash = r->AumidHash;
    out->Ident = r->Ident;
    out->AgentShownSeq = TI_LOAD32(&r->AgentShownSeq);
    v = ThVerdictOf(TI_LOAD32(&r->Verdict), s1);   /* a word of another sequence reads NONE, then window below */
    out->NoClaimSeq = TI_LOAD32(&r->NoClaimSeq);   /* after the verdict: a write-off stores it before turning window */
    TI_BARRIER();
    s2 = TI_LOAD32(&r->Seq);
    if (s1 != s2) return FALSE;
    out->Seq = s1;
    out->Verdict = (v == TH_VERDICT_PENDING || v == TH_VERDICT_BRIDGE || v == TH_VERDICT_FORWARDED) ? v : TH_VERDICT_WINDOW;
    return TRUE;
}

#ifdef __cplusplus
}
#endif

#endif /* QWT_TOASTIDENT_H */
