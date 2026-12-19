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

#include <windows.h>
#include <winioctl.h>
#include <assert.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <strsafe.h>

#pragma comment(lib, "cfgmgr32.lib")   // CM_Register_Notification for the startup IDD-solo wait

#include "common.h"
#include "main.h"
#include "resolution.h"
#include "workarea.h"
#include "send.h"
#include "util.h"

#include <config.h>
#include <log.h>

// Hardware id of the Qubes IDD device, matched case-insensitively when replugging
// it so the driver re-reads REG_QUBES_IDD_KEY\REG_QUBES_IDD_MODES_VALUE.
#define QUBES_IDD_HARDWARE_ID L"root\\iddsampledriver"

// How long to wait for a replugged IDD to start offering a freshly requested mode.
// STEP is now only the DECAYED (late) poll interval - the wait starts by checking
// immediately and polls tightly for the first two seconds; see the loop in
// SetVideoModeExact for why.
#define EXACT_MODE_WAIT_TIMEOUT_MS 12000
#define EXACT_MODE_WAIT_STEP_MS    250
// THE APPLY'S OWN SETTLING WINDOW, used only when nothing has confirmed the mode is offered yet.
// The driver's mode set goes live a moment AFTER its reload returns, so an apply issued immediately
// can be refused by a mode that is about to exist. MEASURED 2026-10-19, release 4.3.37 acceptance,
// win11-upgrade cell, agent pid 8132 (quoted in full at the retry below): the apply ran 58 ms after
// `QIDD ioctl-reload ok` and returned DISP_CHANGE_FAILED; the same mode applied 1.6 s later.
#define EXACT_MODE_APPLY_SETTLE_MS      3000
#define EXACT_MODE_APPLY_SETTLE_STEP_MS 250

// parameters for the resolution change thread
typedef struct _RESOLUTION_THREAD_PARAMS
{
    HANDLE Event; // event to wait on
    LONG Width; // requested resolution
    LONG Height;
    const WCHAR* Source; // origin of the request, for instrumentation logging
} RESOLUTION_THREAD_PARAMS;

struct SUPPORTED_MODES
{
    DWORD Count;
    POINT* Dimensions;
} g_SupportedModes;

void InitVideoModes()
{
    DEVMODEW mode;

    for (g_SupportedModes.Count = 0; ; g_SupportedModes.Count++)
    {
        ZeroMemory(&mode, sizeof(mode));
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(NULL, g_SupportedModes.Count, &mode))
            break;
    }

    LogDebug("Enumerated %u supported modes", g_SupportedModes.Count);
    g_SupportedModes.Dimensions = (POINT*)malloc(g_SupportedModes.Count * sizeof(POINT));
    if (!g_SupportedModes.Dimensions)
        exit(ERROR_OUTOFMEMORY);

    for (DWORD i = 0; i < g_SupportedModes.Count; i++)
    {
        ZeroMemory(&mode, sizeof(mode));
        mode.dmSize = sizeof(mode);
        if (!EnumDisplaySettingsW(NULL, i, &mode))
        {
            LogWarning("Failed to get display settings for mode %u", i);
            win_perror("EnumDisplaySettingsW");
            g_SupportedModes.Dimensions[i].x = 0;
            g_SupportedModes.Dimensions[i].y = 0;
            continue;
        }

        g_SupportedModes.Dimensions[i].x = mode.dmPelsWidth;
        g_SupportedModes.Dimensions[i].y = mode.dmPelsHeight;
        LogDebug("mode %u: %ux%u %u bpp @ %u, flags 0x%x", i,
            mode.dmPelsWidth, mode.dmPelsHeight, mode.dmBitsPerPel, mode.dmDisplayFrequency, mode.dmDisplayFlags);
    }

    LogDebug("Initialized %u supported modes", g_SupportedModes.Count);
}

// ---------------------------------------------------------------------------------------
// EnsureQubesIddSolo - attach the Qubes IddCx monitor and make it the SOLE active display.
//
// WHY THIS EXISTS (measured 2026-08-07, FINDINGS.md). The installer's /idd path does
// pnputil -> devcon create root devnode -> disable the emulated VGA -> reboot, and assumes
// "the next boot comes up IDD-primary". That assumption is false: an IddCx monitor arrives
// CONNECTED but INACTIVE and is not attached to the desktop until a topology apply names
// its path. Nothing in the package ever performed one. So on Win10 the desktop stayed on
// the emulated VGA - which keeps driving video at full resolution even though its devnode
// reports CM_PROB_DISABLED - and the IDD sat at Availability=8 forever. (The old claim that
// Windows "fell back to ROOT\BASICDISPLAY" was a friendly-name mis-attribution; that device
// is absent from the controller list entirely.) Win11 24H2 performs the apply itself, which
// is the whole of the Win10/Win11 difference - the driver has no OS-build branch at all.
//
// WHY IN THE AGENT and not the installer: this needs the INTERACTIVE session. The
// installer's boot-resume task runs as SYSTEM in session 0, where ChangeDisplaySettingsEx
// returns DISP_CHANGE_FAILED / ERROR_ACCESS_DENIED. The agent already attaches to the input
// desktop and must observe the resulting geometry anyway, so it is the right owner.
//
// WHY EVERY OTHER DISPLAY IS DETACHED, not merely deprioritised: an additional ACTIVE
// display enlarges the desktop bounding box the agent maps as the screen, so Windows can
// place windows in a region dom0 never sees and seamless coordinates break (CLAUDE.md
// Phase 1B). Solo is the requirement, not a nicety.
//
// Mirrors tools/modeprobe --solo, which is the implementation this was proven with on
// win-idd-test (same Win10 19045 build): detach others with CDS_UPDATEREGISTRY|CDS_NORESET,
// set the target primary, then commit once with a NULL ChangeDisplaySettingsEx. Persisting
// to the registry is deliberate - it also overwrites stale GraphicsDrivers\Configuration
// entries so the topology survives the next reboot.
//
// Returns ERROR_SUCCESS only when READBACK confirms the end state. It is a no-op (and NOT
// an error) on a guest with no IDD - the Basic Display Adapter configuration is supported.
//
// NEVER LEAVE THE DESKTOP HEADLESS (added 2026-08-14, field report forum 42717 post 54:
// "after the reboot, Windows 10 shows only a black inactive window"). The original sequence
// detached every other display FIRST and only then tried to make the IDD primary. When that
// second step failed - and on Win10 it can, because an IddCx adapter enumerates before its
// monitor arrives and has no mode list until it does - the guest was left with ZERO attached
// displays, persisted to the registry by CDS_UPDATEREGISTRY. That state survives reboots, so
// the qube stays black forever: exactly what was reported, and unreachable on Win11 because
// there the OS attaches the IDD itself and the idempotence check above returns early.
// Two guards, both required:
//   1. REFUSE to detach anything until the IDD publishes at least one mode (ERROR_NOT_READY,
//      which the caller retries - the common case is simply "too early in boot");
//   2. ROLL BACK if the readback finds nothing attached: re-attach exactly what we detached,
//      with its previous mode and primary flag, and commit.
// A degraded topology (IDD plus a leftover display) is NOT rolled back: it is suboptimal but
// visible, and tearing it down again would risk the state this code exists to avoid.
// The adapter is identified by DISPLAY_DEVICE.DeviceString, which is the INF's %DeviceName%.
// That string was rebranded to "Qubes Idd" in 4.3.31; the sample's original
// name is still matched because agent and driver do NOT have to be the same generation on a
// guest - an upgrade that re-installs the agent while the driver package stays put (or an
// -noidd image that keeps an older driver store entry) would otherwise stop finding the IDD
// and leave topology management silently disabled.
#define QUBES_IDD_DEVICE_STRING        L"Qubes Idd"
#define QUBES_IDD_DEVICE_STRING_LEGACY L"IddSampleDriver Device"

// EXACT compare on the new name, prefix compare on the legacy one (which is what shipped).
// "Qubes Idd" is only nine characters, and a prefix test that short would also accept an
// adapter merely BEGINNING with it - the one hazard worth removing while this is being
// touched anyway.
static BOOL IsQubesIddAdapter(IN const WCHAR *deviceString)
{
    return (0 == _wcsicmp(deviceString, QUBES_IDD_DEVICE_STRING)) ||
           (0 == _wcsnicmp(deviceString, QUBES_IDD_DEVICE_STRING_LEGACY,
                           ARRAYSIZE(QUBES_IDD_DEVICE_STRING_LEGACY) - 1));
}

// Does this adapter offer any usable mode? An IddCx adapter with no monitor attached
// enumerates as a display device but has an EMPTY mode list, and CDS_SET_PRIMARY on it fails.
static BOOL AdapterHasModes(IN const WCHAR *deviceName, OUT DWORD *width, OUT DWORD *height)
{
    DEVMODEW dm;
    for (DWORD i = 0; ; i++)
    {
        ZeroMemory(&dm, sizeof(dm));
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(deviceName, i, &dm))
            return FALSE;
        if (dm.dmPelsWidth != 0 && dm.dmPelsHeight != 0)
        {
            if (width) *width = dm.dmPelsWidth;
            if (height) *height = dm.dmPelsHeight;
            return TRUE;
        }
    }
}

// How many non-mirroring displays are attached to the desktop right now.
static DWORD CountAttachedDisplays(void)
{
    DISPLAY_DEVICEW dev;
    DWORD n = 0;
    for (DWORD i = 0; ; i++)
    {
        ZeroMemory(&dev, sizeof(dev));
        dev.cb = sizeof(dev);
        if (!EnumDisplayDevicesW(NULL, i, &dev, 0))
            break;
        if (dev.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)
            continue;
        if (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP)
            n++;
    }
    return n;
}

ULONG EnsureQubesIddSolo(void)
{
    AttachToInputDesktop();

    // Enumerate once; DISPLAY_DEVICE.DeviceString identifies the IDD adapter.
    // KILL SWITCH. HKLM\SOFTWARE\QubesIDD!NoTopologyApply != 0 disables this entirely.
    // It exists so the acceptance check can be SEEN TO FAIL on a build with the defect
    // deliberately re-introduced (CLAUDE.md: a check counts as evidence only once it has
    // failed on a known-bad build). Without it, "desktop_on_idd passes" is unproven.
    DWORD noApply = 0, cbNoApply = sizeof(noApply), typeNoApply = 0;
    if (ERROR_SUCCESS == RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\QubesIDD",
                                      L"NoTopologyApply", RRF_RT_REG_DWORD, &typeNoApply,
                                      &noApply, &cbNoApply) && noApply != 0)
    {
        LogWarning("IDD solo: DISABLED by HKLM\\SOFTWARE\\QubesIDD!NoTopologyApply=%lu", noApply);
        return ERROR_SUCCESS;
    }

    // FAULT INJECTION, same reasoning as the kill switch above: the never-headless guards
    // are only evidence once they have been SEEN TO FAIL on a build carrying the defect
    // (CLAUDE.md). The failure they exist for - the apply failing AFTER the detach - cannot
    // be summoned on demand otherwise, because it depends on losing a boot race.
    //   HKLM\SOFTWARE\QubesIDD!SoloFaultInject = 1  aim the set-primary at a device that
    //       cannot exist, so the apply fails exactly as a modeless IDD makes it fail.
    //       The rollback should then restore the previous display.
    //                                        = 2  the same, with the rollback SUPPRESSED:
    //       this is the pre-fix behaviour and it must leave the guest with no display at
    //       all. It is what proves the check can fail.
    // Absent (the shipped state) this is dead code.
    DWORD fault = 0, cbFault = sizeof(fault), typeFault = 0;
    if (ERROR_SUCCESS != RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\QubesIDD",
                                      L"SoloFaultInject", RRF_RT_REG_DWORD, &typeFault,
                                      &fault, &cbFault))
        fault = 0;
    // %s in these log macros takes a WIDE string - a narrow literal here printed the format
    // string itself and a run of garbage (seen live 2026-08-14).
    if (fault)
        LogWarning("IDD solo: SoloFaultInject=%lu - the apply will be made to FAIL on purpose%s",
            fault, (fault == 2) ? L" and the rollback is SUPPRESSED" : L"");

    DISPLAY_DEVICEW dev;
    WCHAR iddName[CCHDEVICENAME] = { 0 };
    BOOL sawIdd = FALSE;        // any 'Qubes Idd' source listed, with or without a monitor
    BOOL pickedAttached = FALSE; // the picked source is attached to the desktop
    WCHAR attached[16][CCHDEVICENAME];
    // Everything needed to put a detached display back exactly as it was, captured BEFORE
    // the detach. Without this a rollback would have to guess a mode and a position.
    DEVMODEW attachedMode[16];
    BOOL attachedWasPrimary[16];
    DWORD attachedCount = 0;
    BOOL iddIsPrimary = FALSE;

    for (DWORD i = 0; ; i++)
    {
        ZeroMemory(&dev, sizeof(dev));
        dev.cb = sizeof(dev);
        if (!EnumDisplayDevicesW(NULL, i, &dev, 0))
            break;
        if (dev.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)
            continue;

        if (IsQubesIddAdapter(dev.DeviceString))
        {
            // ONE SOURCE PER SUPPORTED MONITOR (driver 95ddd811, MaxMonitorsSupported 8): Windows lists eight
            // 'Qubes Idd' sources even with one monitor, and keeping the LAST match picked DISPLAY9, a source
            // with no monitor - measured 2026-12-18 on win11-mx: "'\\.\DISPLAY9' has no display modes yet",
            // topology left untouched for good. Win11 attached DISPLAY2 itself; Win10 does not, so its desktop
            // would never reach the IDD. Take a source that OFFERS MODES (the readiness test below: an IddCx
            // source stays modeless until its monitor arrives), and keep the first ATTACHED one.
            DWORD probeW = 0, probeH = 0;
            sawIdd = TRUE;
            if (!AdapterHasModes(dev.DeviceName, &probeW, &probeH))
                continue;
            // With dom0's layout several IDD sources are attached: the PRIMARY one is the solo source, or
            // the pass below would move the primary to monitor 2 (ADR-display point 6).
            if (iddName[0] && pickedAttached &&
                (iddIsPrimary || !(dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ||
                 !(dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)))
                continue;
            pickedAttached = (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ? TRUE : FALSE;
            StringCchCopyW(iddName, ARRAYSIZE(iddName), dev.DeviceName);
            iddIsPrimary = ((dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                            (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) ? TRUE : FALSE;
            LogInfo("IDD solo: found IDD adapter '%s' ('%s'), attached=%d primary=%d",
                dev.DeviceName, dev.DeviceString,
                (dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) ? 1 : 0,
                (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? 1 : 0);
        }
        else if ((dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) &&
                 attachedCount < ARRAYSIZE(attached))
        {
            StringCchCopyW(attached[attachedCount], CCHDEVICENAME, dev.DeviceName);
            attachedWasPrimary[attachedCount] =
                (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? TRUE : FALSE;
            ZeroMemory(&attachedMode[attachedCount], sizeof(attachedMode[0]));
            attachedMode[attachedCount].dmSize = sizeof(attachedMode[0]);
            if (!EnumDisplaySettingsExW(dev.DeviceName, ENUM_CURRENT_SETTINGS,
                                        &attachedMode[attachedCount], 0))
            {
                // No current settings to remember: mark it unrollbackable rather than
                // restoring a zeroed DEVMODE, which would detach it a second time.
                attachedMode[attachedCount].dmSize = 0;
                LogWarning("IDD solo: cannot read current settings of '%s' - it could not be restored if the apply fails",
                    dev.DeviceName);
            }
            attachedCount++;
        }
    }

    if (!iddName[0] && sawIdd)
    {
        // IDD sources exist but none offers modes yet: the monitor has not arrived (a cold boot's
        // first seconds). Not-ready, so the startup wrapper retries, exactly as the readiness gate
        // below answered when the single source was picked regardless of its modes.
        // INFO, AS THE GATE'S LINE BELOW: a step of a bounded wait, not its outcome. Measured 2026-12-19 (acceptance of
        // build 4.3.52.1899, supervision-gate on win11r-sup): both lines at boot, the monitor arriving 65-400 ms later
        // and the pass then finding the IDD the sole display. The loud line is EnsureQubesIddSoloWaiting's WARNING when
        // the wait EXPIRES ("the IDD never published a mode within ... ms") - normal operation logs no warning.
        LogInfo("IDD solo: no Qubes IDD source has display modes yet (monitor not arrived) - leaving the topology untouched, will retry");
        return ERROR_NOT_READY;
    }
    if (!iddName[0])
    {
        // No IDD present. This is the Basic Display Adapter configuration, which is a
        // supported way to run - say so once, leaving the topology alone.
        LogDebug("IDD solo: no Qubes IDD adapter present, display topology untouched");
        return ERROR_SUCCESS;
    }

    // IDEMPOTENCE. If the IDD is ALREADY the sole attached display, do nothing at all.
    // This is what protects the platform that already works: Win11 24H2 performs the
    // topology apply itself, so an unconditional detach/set-primary/commit would tear the
    // topology down and rebuild it on every boot - a visible blink and a needless chance
    // to break a guest that was fine. It also makes repeated calls free.
    if (iddIsPrimary && attachedCount == 0)
    {
        LogInfo("IDD solo: '%s' is already the sole active display - nothing to do", iddName);
        return ERROR_SUCCESS;
    }

    // READINESS GATE - the first of the two never-headless guards. An IddCx adapter exists
    // as soon as its devnode starts, but stays MODELESS until the monitor arrives, and
    // CDS_SET_PRIMARY on a modeless adapter fails. Detaching the working display first and
    // discovering that afterwards is how a guest ends up black. On a cold boot this is a
    // matter of seconds, so the caller retries rather than giving up.
    DWORD iddW = 0, iddH = 0;
    if (!AdapterHasModes(iddName, &iddW, &iddH))
    {
        LogInfo("IDD solo: '%s' has no display modes yet (monitor not arrived) - leaving the topology untouched, will retry",
            iddName);   // INFO: a step of the bounded wait (see the no-source line above)
        return ERROR_NOT_READY;
    }
    LogDebug("IDD solo: '%s' offers modes (first %lux%lu) - proceeding", iddName, iddW, iddH);

    // Detach every other attached display FIRST. NORESET batches the changes so the
    // desktop is never momentarily headless between the detach and the set-primary.
    for (DWORD i = 0; i < attachedCount; i++)
    {
        DEVMODEW det;
        ZeroMemory(&det, sizeof(det));
        det.dmSize = sizeof(det);
        det.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
        LONG rc = ChangeDisplaySettingsExW(attached[i], &det, NULL,
                                           CDS_UPDATEREGISTRY | CDS_NORESET, NULL);
        LogInfo("IDD solo: detach '%s' -> %ld", attached[i], rc);
    }

    // Make the IDD primary at (0,0). Width/height are left to the driver's own preferred
    // mode: the mode set is published separately (ResolutionPublishBootModeSet) and forcing
    // a size here would race it.
    DEVMODEW pm;
    ZeroMemory(&pm, sizeof(pm));
    pm.dmSize = sizeof(pm);
    pm.dmFields = DM_POSITION;
    const WCHAR *primaryTarget = fault ? L"\\\\.\\DISPLAY_QUBES_FAULT_INJECT" : iddName;
    LONG prc = ChangeDisplaySettingsExW(primaryTarget, &pm, NULL,
                                        CDS_SET_PRIMARY | CDS_UPDATEREGISTRY | CDS_NORESET, NULL);
    LONG crc = ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL);
    LogInfo("IDD solo: set-primary '%s' -> %ld, commit -> %ld", primaryTarget, prc, crc);

    // READBACK. "The call returned success" is not the criterion - re-enumerate and require
    // the IDD attached+primary with ZERO other attached displays. Without this the function
    // would report success on exactly the failure it exists to fix.
    DWORD othersStillAttached = 0;
    BOOL iddAttached = FALSE, iddPrimary = FALSE;
    for (DWORD i = 0; ; i++)
    {
        ZeroMemory(&dev, sizeof(dev));
        dev.cb = sizeof(dev);
        if (!EnumDisplayDevicesW(NULL, i, &dev, 0))
            break;
        if (dev.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER)
            continue;
        if (!(dev.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP))
            continue;

        if (0 == _wcsicmp(dev.DeviceName, iddName))
        {
            iddAttached = TRUE;
            iddPrimary = (dev.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) ? TRUE : FALSE;
        }
        else if (IsQubesIddAdapter(dev.DeviceString))
        {
            // Another Qubes IDD source is one of dom0's other monitors (driver 95ddd811, one monitor per
            // dom0 monitor), never a display to detach - the enumeration above skips it the same way.
            // Counting it reported FAILED on a correct two-monitor desktop (measured 2026-12-18, win10-mx:
            // "'\\.\DISPLAY3' ('Qubes Idd') is STILL attached").
            continue;
        }
        else
        {
            othersStillAttached++;
            LogWarning("IDD solo: '%s' ('%s') is STILL attached", dev.DeviceName, dev.DeviceString);
        }
    }

    if (iddAttached && iddPrimary && othersStillAttached == 0)
    {
        LogInfo("IDD solo: OK - '%s' is the sole active display", iddName);
        return ERROR_SUCCESS;
    }

    LogError("IDD solo: FAILED - idd attached=%d primary=%d, others still attached=%lu",
        iddAttached, iddPrimary, othersStillAttached);

    // ROLLBACK - the second never-headless guard. Only for the catastrophic outcome: the IDD
    // did not attach AND nothing else is attached either, i.e. the desktop now has no output
    // at all and CDS_UPDATEREGISTRY has already persisted that for the next boot. A partial
    // failure that still leaves a visible display is left alone deliberately.
    if (!iddAttached && othersStillAttached == 0 && fault == 2)
    {
        // The pre-fix behaviour on demand: SoloFaultInject=2 suppresses the rollback, for the test that must see this
        // guard fail. The way out is guest/deactivate-idd.ps1 over qrexec - the dom0 command is at the ROLLBACK FAILED
        // line below.
        LogError("IDD solo: NO display attached and no rollback (SoloFaultInject=2); the guest has no display");
    }
    else if (!iddAttached && othersStillAttached == 0)
    {
        LogError("IDD solo: NO display is attached - restoring the %lu display(s) that were detached", attachedCount);
        DWORD restored = 0;
        for (DWORD i = 0; i < attachedCount; i++)
        {
            if (attachedMode[i].dmSize == 0)
                continue;
            attachedMode[i].dmFields |= DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            DWORD flags = CDS_UPDATEREGISTRY | CDS_NORESET;
            if (attachedWasPrimary[i])
                flags |= CDS_SET_PRIMARY;
            LONG rrc = ChangeDisplaySettingsExW(attached[i], &attachedMode[i], NULL, flags, NULL);
            LogInfo("IDD solo: restore '%s' (%lux%lu, primary=%d) -> %ld",
                attached[i], attachedMode[i].dmPelsWidth, attachedMode[i].dmPelsHeight,
                attachedWasPrimary[i], rrc);
            if (rrc == DISP_CHANGE_SUCCESSFUL)
                restored++;
        }
        LONG rcommit = ChangeDisplaySettingsExW(NULL, NULL, NULL, 0, NULL);
        DWORD nowAttached = CountAttachedDisplays();
        if (nowAttached > 0)
        {
            LogWarning("IDD solo: rolled back, %lu display(s) attached again (restored=%lu, commit=%ld); the IDD did not activate",
                nowAttached, restored, rcommit);
        }
        else
        {
            // Nothing left to try from here: the desktop has no attached display, and from dom0 this looks like a
            // black, unresponsive window with no other clue, so the way out is here rather than in the line: from
            // dom0 run
            //     qvm-run -u SYSTEM <vm> "powershell -ExecutionPolicy Bypass -File C:\qwt-improved-setup\deactivate-idd.ps1"
            // then restart the qube (guest/deactivate-idd.ps1 over qrexec).
            LogError("IDD solo: ROLLBACK FAILED, NO display attached (restored=%lu, commit=%ld); recover from dom0",
                restored, rcommit);
        }
    }

    return ERROR_INVALID_STATE;
}

// Re-assert IDD-solo when the display topology changes UNDER us.
//
// WHY (measured 2026-08-14 on a live install, dom0 window list):
//     0x7600188 0    0   1024 768 override=0 mapped=0   <- the screen the agent mapped
//     0x760018e 1920 728 1024 40  override=1 mapped=1   <- the guest's taskbar
// The guest had TWO attached displays: the IddCx monitor arrives and Windows attaches it as
// a SECOND display, which grows the desktop bounding box, and Windows then places windows -
// here the taskbar - in a region dom0 never sees. In dom0 that shows up as a stray strip
// floating over the desktop with nothing behind it. This is exactly the breakage CLAUDE.md
// Phase 1B warns about, and it lasts until the next reboot because the solo apply ran ONCE
// at agent startup, before the IDD existed. Every install goes through this window, which is
// also when a user is looking at installer dialogs, and it fits the field report of the
// pointer being off BEFORE the activation reboot (forum 42717 post 54).
//
// On its own thread, not on the broadcast listener's: EnsureQubesIddSolo attaches to the
// input desktop, and SetThreadDesktop fails for a thread that owns a window - which the
// listener does.
static HANDLE g_IddSoloReassertEvent = NULL;

static DWORD WINAPI IddSoloReassertThread(void *param)
{
    UNREFERENCED_PARAMETER(param);
    ULONGLONG lastFailMs = 0;

    while (TRUE)
    {
        WaitForSingleObject(g_IddSoloReassertEvent, INFINITE);
        // Coalesce the burst. A topology change arrives as several WM_DISPLAYCHANGEs, and
        // our own apply generates more - without this the two would chase each other.
        while (WaitForSingleObject(g_IddSoloReassertEvent, 1500) == WAIT_OBJECT_0)
            ;

        ULONGLONG now = GetTickCount64();
        if (lastFailMs != 0 && (now - lastFailMs) < 30000)
        {
            LogDebug("IDD solo: re-assert suppressed (previous attempt failed %llu ms ago)",
                now - lastFailMs);
            continue;
        }
        // Idempotent: returns immediately when the IDD is already the sole display, so the
        // common case costs one enumeration and changes nothing.
        if (ERROR_SUCCESS != EnsureQubesIddSolo())
            lastFailMs = GetTickCount64();
    }
    return ERROR_SUCCESS;
}

// Called from the WM_DISPLAYCHANGE listener (single thread; the lazy init is not guarded).
void ResolutionRequestIddSoloReassert(void)
{
    static HANDLE thread = NULL;

    if (!g_IddSoloReassertEvent)
        g_IddSoloReassertEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!g_IddSoloReassertEvent)
    {
        win_perror("creating the IDD solo re-assert event");
        return;
    }
    if (!thread)
        thread = CreateThread(NULL, 0, IddSoloReassertThread, NULL, 0, 0);
    if (!thread)
    {
        win_perror("creating the IDD solo re-assert thread");
        return;
    }
    SetEvent(g_IddSoloReassertEvent);
}

// Startup wrapper: EnsureQubesIddSolo returns ERROR_NOT_READY while the IddCx monitor is
// still arriving, which on a cold boot is normal for a few seconds. Retry only that case -
// a guest with no IDD at all returns ERROR_SUCCESS immediately and must not be delayed, and
// a real failure (ERROR_INVALID_STATE, already rolled back) is not made better by repeating.
//
// TRIGGERED, not polled (audit 2026-09-08): this runs BEFORE the WM_DISPLAYCHANGE listener
// exists (main.c creates it after InitVideoModes), and a fixed 1 s Sleep between checks
// meant the screen was mapped up to a full step after the monitor had actually arrived -
// every cold boot on a Win10 IDD guest paid it. The arrival itself is a PnP event, so wait
// on a GUID_DEVINTERFACE_MONITOR interface-arrival notification (cfgmgr32, no window needed
// on this thread). The interface arriving is NOT the same instant as the mode list becoming
// enumerable - there is a short lag - so an arrival wake that still reads ERROR_NOT_READY is
// followed by tight re-checks, and a slow backstop poll remains for the case where no
// notification is ever delivered. Same deadline, same terminal log line as before.

// GUID_DEVINTERFACE_MONITOR (ntddvdeo.h), spelled out so no INITGUID/uuid.lib dependency
// is introduced - same approach as QIDD_INTERFACE_GUID_INIT above.
static const GUID g_MonitorInterfaceGuid =
    { 0xe6f07b5f, 0xee97, 0x4a90, { 0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7 } };

// Runs on a cfgmgr32 worker thread: only signal, do no display work here.
static DWORD CALLBACK IddMonitorArrivalCallback(IN HCMNOTIFICATION notify, IN PVOID context,
    IN CM_NOTIFY_ACTION action, IN PCM_NOTIFY_EVENT_DATA eventData, IN DWORD eventDataSize)
{
    UNREFERENCED_PARAMETER(notify);
    UNREFERENCED_PARAMETER(eventData);
    UNREFERENCED_PARAMETER(eventDataSize);
    if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL)
        SetEvent((HANDLE)context);
    return ERROR_SUCCESS;
}

ULONG EnsureQubesIddSoloWaiting(IN DWORD timeoutMs)
{
    const DWORD backstopMs = 1000;    // re-check cadence while no arrival has been signalled
    const DWORD settleStepMs = 250;   // re-check cadence right after an arrival, until...
    const DWORD settleWindowMs = 2000; // ...this long after it (mode list lags the interface)
    ULONG status;

    status = EnsureQubesIddSolo();
    if (status != ERROR_NOT_READY)
        return status;

    ULONGLONG start = GetTickCount64();
    HANDLE arrival = CreateEvent(NULL, FALSE, FALSE, NULL);
    HCMNOTIFICATION notify = NULL;
    if (!arrival)
    {
        // Not fatal: the backstop below is the pre-existing 1 s poll. Loud, because a
        // failed CreateEvent this early is not a condition this code expects to see.
        win_perror("creating the IDD monitor-arrival event - falling back to polling");
    }
    else
    {
        CM_NOTIFY_FILTER filter;
        ZeroMemory(&filter, sizeof(filter));
        filter.cbSize = sizeof(filter);
        filter.FilterType = CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;
        filter.u.DeviceInterface.ClassGuid = g_MonitorInterfaceGuid;
        CONFIGRET cr = CM_Register_Notification(&filter, arrival, IddMonitorArrivalCallback, &notify);
        if (cr != CR_SUCCESS)
        {
            notify = NULL;
            LogWarning("IDD solo: CM_Register_Notification(monitor arrival) failed, CONFIGRET 0x%x - falling back to polling",
                cr);
        }
    }

    ULONGLONG lastArrivalMs = 0;
    while (TRUE)
    {
        ULONGLONG elapsed = GetTickCount64() - start;
        if (elapsed >= timeoutMs)
        {
            LogWarning("IDD solo: the IDD never published a mode within %lu ms - staying on the current display topology",
                timeoutMs);
            break;
        }

        DWORD step = backstopMs;
        if (lastArrivalMs != 0 && (GetTickCount64() - lastArrivalMs) < settleWindowMs)
            step = settleStepMs;
        DWORD remaining = (DWORD)(timeoutMs - elapsed);
        if (step > remaining)
            step = remaining;

        if (notify)
        {
            if (WaitForSingleObject(arrival, step) == WAIT_OBJECT_0)
            {
                lastArrivalMs = GetTickCount64();
                LogDebug("IDD solo: a monitor interface arrived %I64u ms into the wait - re-checking",
                    lastArrivalMs - start);
            }
        }
        else
        {
            Sleep(step);
        }

        status = EnsureQubesIddSolo();
        if (status != ERROR_NOT_READY)
            break;
    }

    // Unregister BEFORE closing the event: CM_Unregister_Notification waits for an in-flight
    // callback, which would otherwise SetEvent on a closed handle.
    if (notify)
        CM_Unregister_Notification(notify);
    if (arrival)
        CloseHandle(arrival);
    return status;
}

// settleMs: how long a REFUSED apply may be retried before the refusal is the answer. 0 = the
// caller knows the mode is offered (or does not want a retry), so the first refusal is final and
// reported as an error - the behaviour this function always had.
static ULONG SetVideoModeInternal(IN ULONG width, IN ULONG height, IN ULONG settleMs)
{
    if (!IS_RESOLUTION_VALID(width, height))
    {
        LogError("Resolution is invalid: %lu x %lu", width, height);
        return ERROR_INVALID_PARAMETER;
    }

    LogInfo("New resolution: %lu x %lu", width, height);
    // ChangeDisplaySettings fails if thread's desktop != input desktop...
    // This can happen on "quick user switch".
    AttachToInputDesktop();

    DEVMODE devMode;
    ZeroMemory(&devMode, sizeof(DEVMODE));
    devMode.dmSize = sizeof(DEVMODE);
    devMode.dmPelsWidth = width;
    devMode.dmPelsHeight = height;
    devMode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

    ULONG status = ChangeDisplaySettings(&devMode, 0);
    // A REFUSAL IS NOT A VERDICT WHILE THE MODE SET IS STILL GOING LIVE. The driver publishes the
    // mode set and reloads it; the reload RETURNS before Windows offers the mode, so an apply issued
    // in that gap is refused by a mode that is about to exist. MEASURED 2026-10-19, release 4.3.37
    // acceptance, win11-upgrade cell, agent pid 8132, from its own log:
    //   003947.450  I QIDD ioctl-reload ok
    //   003947.508  I RESWAIT pre-flight skipped: the input desktop is the secure desktop
    //   003947.508  I New resolution: 5120 x 1440
    //   003947.997  E ChangeDisplaySettings failed: 0xffffffff        <- 58 ms after the reload
    //   003947.997  W NEVEREXIT adopted 1920x1080 as the current screen size
    //   003949.585  I RESEXACT 5120x1440 replug=0                     <- the SAME mode, 1.6 s later
    // Two error lines and 1.6 s at the wrong resolution, for a mode that was fine. The pre-flight
    // skip (added 2026-10-18 to stop a 12 s stall on the sign-in screen) is what exposed it: the
    // skipped poll had been the only thing giving the reload time to land. Previous campaign:
    // 0 skips, 0 refusals; this one: 1 skip, 1 refusal, same instance. So the retry lives HERE, at
    // the apply, where the condition is - not back in the pre-flight, which cannot see the mode on
    // the secure desktop at all. Jev: fix retry_apply 0.81 (over restoring the poll, 0.00), level
    // demote_when_recovered 0.91.
    // ONLY A REFUSAL THAT A SETTLING MODE SET CAN CAUSE IS RETRIED, and the refusing status is
    // carried into every line below. Retrying ANY status would be concealment: DISP_CHANGE_BADFLAGS,
    // _BADPARAM, _NOTUPDATED and _RESTART are verdicts about the request or the registry, not about
    // a mode that is about to exist, so they stay final and report on the first attempt exactly as
    // before. _FAILED (the measured 0xffffffff) and _BADMODE are the two a not-yet-live mode set
    // produces. Jev, reviewing this diff, scored settle_hides_a_failure 0.66 against the earlier
    // version that retried everything and printed no status - this is that answer.
    const ULONG firstStatus = status;
    const BOOL settleable = (status == (ULONG)DISP_CHANGE_FAILED || status == (ULONG)DISP_CHANGE_BADMODE);
    if (DISP_CHANGE_SUCCESSFUL != status && settleMs && settleable)
    {
        const ULONGLONG start = GetTickCount64();
        ULONG attempts = 1;
        while (GetTickCount64() - start < settleMs)
        {
            Sleep(EXACT_MODE_APPLY_SETTLE_STEP_MS);
            attempts++;
            status = ChangeDisplaySettings(&devMode, 0);
            if (DISP_CHANGE_SUCCESSFUL == status)
                break;
        }
        // The recovery is NOT silent (fallbacks-are-anomalies): it names the wait it needed AND what
        // was refused, so a driver that starts needing seconds - or starts refusing for a different
        // reason - is visible before it becomes a failure.
        // WARNING, NOT INFO, AND THE REASON IS THE GATE. Jev, asked what the settling window makes
        // invisible: gate_cannot_see_info 0.86 - "the recovery is reported at INFO, and this
        // project's release gate grades only lines whose writer declared WARNING or ERROR, so a
        // guest that systematically needs seconds of retries can never fail the gate, and the
        // condition becomes permanently invisible". The two sibling counters that were supposed to
        // cover this class (DirectSuppressed, BrokerDeaths) are published to the registry and NO
        // committed consumer reads either of them, so a third published number would have repeated
        // that gap rather than closed it.
        // NOT AN ERROR EITHER (Jev: demote_when_recovered 0.91): nothing of ours failed and the user
        // never sees the wrong mode. WARNING is the owner's "not quite normal, yet workable", which
        // is exactly what a mode set that needed 1.6 s to go live is. It carries a ledger row with
        // this receipt, so it is accounted and diagnosed rather than blocking.
        if (DISP_CHANGE_SUCCESSFUL == status)
            LogWarning("RESSETTLE %lux%lu applied on attempt %lu after %I64u ms - first refused 0x%x, the mode set was not live yet",
                width, height, attempts, GetTickCount64() - start, firstStatus);
        else
            // The window expired with the mode still refused: that IS the product failing, and the
            // error below says so with the status and the bound it gave up after.
            LogWarning("RESSETTLE %lux%lu still refused after %lu attempt(s) in %u ms (first 0x%x, last 0x%x)",
                width, height, attempts, settleMs, firstStatus, status);
    }
    if (DISP_CHANGE_SUCCESSFUL != status)
    {
        LogError("ChangeDisplaySettings failed: 0x%x", status);
    }

    SetLastError(status);
    return status;
}

// return best-matching supported mode index for desired resolution
DWORD SelectSupportedMode(IN DWORD width, IN DWORD height)
{
    DWORD mode = 0;
    float sim = 0;
    BOOL found = FALSE;

    // A ceiling we do not HAVE is not a ceiling of zero. g_HostScreenWidth/Height stay 0 until
    // HandleXconf assigns them, and stay 0 if the daemon's msg_xconf carried zero - nothing
    // validates it. At 0 the test below rejects EVERY mode, the loop body never runs, and the
    // tail used to return index 0: an arbitrary adapter mode, unrelated to the request and not
    // even inside the ceiling just enforced - which SetVideoMode then PERSISTS as
    // FullscreenWidth/Height, so the next boot asks for it again. Unset bounds now mean "no
    // ceiling", and "nothing passed the filter" returns a sentinel instead of a silent index 0.
    //   HKLM\SOFTWARE\QubesIDD!ModeCeilingFaultInject = 1 forces the bounds back to 0x0, i.e.
    //   re-introduces the defect on the SAME binary so this can be seen to fail. Note it only
    //   bites where the snapper still runs: on an IDD guest pair it with ModeSnapFaultInject=1,
    //   or the exact-follow path bypasses this function entirely and the run proves nothing.
    DWORD ceilW = g_HostScreenWidth, ceilH = g_HostScreenHeight;
    DWORD ceilFault = 0, cbCeil = sizeof(ceilFault), typeCeil = 0;
    if (ERROR_SUCCESS != RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\QubesIDD",
                                      L"ModeCeilingFaultInject", RRF_RT_REG_DWORD, &typeCeil,
                                      &ceilFault, &cbCeil))
        ceilFault = 0;
    if (ceilFault)
    {
        LogWarning("ModeCeilingFaultInject=%lu - host bounds forced to 0x0 on purpose; every mode "
            L"will be rejected (pre-fix behaviour)", ceilFault);
        ceilW = 0;
        ceilH = 0;
    }
    else
    {
        if (ceilW == 0) ceilW = MAXDWORD;
        if (ceilH == 0) ceilH = MAXDWORD;
    }

    LogVerbose("Host screen dimensions: %ux%u", g_HostScreenWidth, g_HostScreenHeight);

    // A request with a zero dimension is not answerable; do not let the similarity arithmetic
    // decide it by accident. It is reachable: nothing validates xconf, and with no saved size
    // HandleXconf calls SetVideoMode(0,0,"xconf").
    if (width == 0 || height == 0)
    {
        LogWarning("no resolution requested (%lux%lu) - keeping the current mode", width, height);
        return MAXDWORD;
    }

    for (DWORD i = 0; i < g_SupportedModes.Count; i++)
    {
        DWORD w = g_SupportedModes.Dimensions[i].x;
        DWORD h = g_SupportedModes.Dimensions[i].y;

        // TODO: filter these when constructing supported mode list
        if (w > ceilW || h > ceilH || w == 0 || h == 0)
            continue;

        if (w == width && h == height)
        {
            LogDebug("Returning exact mode %u (%ux%u) for %ux%u", i, w, h, width, height);
            return i;
        }

        float area_cur = w * (float)h;
        float area_req = width * (float)height;
        float inter = min(w, width) * (float)min(h, height);
        float similarity = inter / (float)(area_cur + area_req - inter);

        // NOT `|| !found`: similarity is 0 for every candidate exactly when the REQUEST has a
        // zero dimension (the filter above already dropped zero-sized modes, so `inter` can only
        // be 0 when width or height is). `|| !found` would then pin index 0 on the first
        // iteration - reinstating the arbitrary pick this function was changed to stop making,
        // for the one input that actually produces it. For any nonzero request similarity > 0 and
        // the first candidate assigns anyway, so the clause bought nothing.
        if (similarity > sim)
        {
            sim = similarity;
            mode = i;
            found = TRUE;
        }
    }

    // NOTHING passed the ceiling. Returning index 0 here was a guess dressed up as an answer -
    // and worse than none, because the caller applies it and persists it. MAXDWORD says "no
    // opinion"; the caller keeps the resolution the guest already has.
    if (!found)
    {
        // The injector has to reproduce the WHOLE pre-fix behaviour, not just its first half:
        // forcing the ceiling to zero while still returning the sentinel would leave the guest
        // correctly at its current resolution, and the "defect-present" run would pass. That is
        // precisely the kind of check that cannot fail, so the knob also restores the old return.
        if (ceilFault)
        {
            LogWarning("ModeCeilingFaultInject: returning index 0 (%ux%u) as the pre-fix code did "
                L"- an arbitrary mode unrelated to the requested %ux%u",
                g_SupportedModes.Count ? g_SupportedModes.Dimensions[0].x : 0,
                g_SupportedModes.Count ? g_SupportedModes.Dimensions[0].y : 0, width, height);
            return 0;
        }

        LogWarning("no supported mode fits %ux%u within the %lux%lu host ceiling (%lu modes "
            L"known) - keeping the current resolution", width, height,
            g_HostScreenWidth, g_HostScreenHeight, g_SupportedModes.Count);
        return MAXDWORD;
    }

    LogDebug("Returning mode %u (%ux%u) for %ux%u", mode,
        g_SupportedModes.Dimensions[mode].x, g_SupportedModes.Dimensions[mode].y, width, height);
    return mode;
}

// CDS_TEST the exact size directly with a DEVMODE. Deliberately does NOT consult
// the Init-time g_SupportedModes cache: it goes stale across IDD replugs.
// NAME THE DEVICE. ChangeDisplaySettings WITHOUT a device name operates on the DEFAULT/PRIMARY
// display device, and this product's guest desktop is not guaranteed to be on it - "Guest desktop
// is on DISPLAY2 - name the device explicitly" is a rule this repo already carries, and the IDD is
// certainly not primary while its topology is being reloaded. So the probe could be asking a
// different adapter whether the IDD's mode is available.
// THIS IS NOT CLAIMED AS THE ROOT CAUSE of the 2026-10-08 "mode-never-appeared" (Jev:
// insufficient-evidence 0.70 across three live candidates - wrong device, a bound shorter than the
// driver took, and a DEVMODE too under-specified to pass CDS_TEST). It is correct either way: ask
// the device we are driving, and if we cannot identify it, fall back to the old device-less probe
// rather than answering "unavailable" for a reason that has nothing to do with the mode.
// THE LAST EXPIRED WAIT, so capture.c can tell our own late-arriving mode from the open P2's
// trigger. Written only on the deadline path; read with a short validity window.
static volatile LONG  s_ExactWaitExpiredW = 0;
static volatile LONG  s_ExactWaitExpiredH = 0;
static volatile LONG64 s_ExactWaitExpiredAt = 0;

static void RecordExactWaitExpiry(IN ULONG width, IN ULONG height)
{
    InterlockedExchange(&s_ExactWaitExpiredW, (LONG)width);
    InterlockedExchange(&s_ExactWaitExpiredH, (LONG)height);
    InterlockedExchange64(&s_ExactWaitExpiredAt, (LONG64)GetTickCount64());
}

// 30 s: generous enough for a driver that was merely slower than the bound, short enough that a
// LATER, genuine resolution change is never excused by an expiry from minutes ago.
#define EXACT_WAIT_EXPIRY_CREDIT_MS 30000

BOOL ResolutionWaitExpiredFor(IN ULONG width, IN ULONG height, OUT ULONGLONG* agoMs)
{
    LONG64 at = InterlockedCompareExchange64(&s_ExactWaitExpiredAt, 0, 0);
    if (at == 0)
        return FALSE;
    if ((ULONG)InterlockedCompareExchange(&s_ExactWaitExpiredW, 0, 0) != width ||
        (ULONG)InterlockedCompareExchange(&s_ExactWaitExpiredH, 0, 0) != height)
        return FALSE;
    ULONGLONG ago = GetTickCount64() - (ULONGLONG)at;
    if (ago > EXACT_WAIT_EXPIRY_CREDIT_MS)
        return FALSE;
    if (agoMs)
        *agoMs = ago;
    return TRUE;
}

static BOOL IsExactModeAvailableOn(IN const WCHAR* deviceName, IN ULONG width, IN ULONG height)
{
    DEVMODE devMode;
    ZeroMemory(&devMode, sizeof(devMode));
    devMode.dmSize = sizeof(devMode);
    devMode.dmPelsWidth = width;
    devMode.dmPelsHeight = height;
    devMode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

    if (deviceName && *deviceName)
        return DISP_CHANGE_SUCCESSFUL == ChangeDisplaySettingsEx(deviceName, &devMode, NULL, CDS_TEST, NULL);
    return DISP_CHANGE_SUCCESSFUL == ChangeDisplaySettings(&devMode, CDS_TEST);
}

static BOOL IsExactModeAvailable(IN ULONG width, IN ULONG height)
{
    return IsExactModeAvailableOn(NULL, width, height);
}

// ---- M6: computed IDD mode set ---------------------------------------------
// The registry mode list is a computed SET, not just the single requested entry,
// so the user's recent sizes (the M7 LRU) are already offered and switch
// with replug=0. In WINDOWED (non-seamless) use host-screen sizes are
// deliberately NOT added by the builder: they may only enter through the target
// slot as an actual dom0 request. Seamless mode is the one exception (entry a1
// below): there the desktop is the host-sized surface by definition.
#define IDD_MODE_SET_MAX 8
#define IDD_MODES_CCH 256

typedef struct { ULONG w, h; } IDD_MODE;

static SRWLOCK g_IddModeSetLock = SRWLOCK_INIT;
static WCHAR g_IddModeSetLast[IDD_MODES_CCH]; // last multi-sz written to the key
static DWORD g_IddModeSetLastCch;             // WCHARs incl. final terminator; 0 = never

// Append WxH if valid, in bounds and not already present. Returns TRUE if the
// size is IN the set after the call (freshly added or already there), FALSE if
// it was rejected as invalid or the set is full.
static BOOL IddModeSetAdd(IN OUT IDD_MODE* modes, IN OUT DWORD* count, IN LONG w, IN LONG h)
{
    if (w <= 0 || h <= 0 || !IS_RESOLUTION_VALID((ULONG)w, (ULONG)h))
        return FALSE;
    for (DWORD i = 0; i < *count; i++)
        if (modes[i].w == (ULONG)w && modes[i].h == (ULONG)h)
            return TRUE; // dedupe: already published
    if (*count >= IDD_MODE_SET_MAX)
        return FALSE;
    modes[*count].w = (ULONG)w;
    modes[*count].h = (ULONG)h;
    (*count)++;
    return TRUE;
}

// ---- M7: recent-size LRU ---------------------------------------------------
// Every novel size costs an IDD reload (monitor departure/arrival), and rapid
// display-topology churn is what livelocks the guest (FINDINGS 2026-08-05 cont 9,
// 2026-08-06 cont 4). Publishing the last N distinct dom0-requested sizes makes
// "go back to a size I just had" - a large fraction of real resizing - cost
// replug=0, which removes the reload entirely instead of merely spacing it out.
// Memory only: the LRU is never persisted anywhere except inside the mode set it
// helps compute, so an agent restart starts from an empty LRU.
// Only sizes that were APPLIED successfully are recorded (never a RESKEEP), so a
// size the driver or Windows refused can never enter the set through here.
// Host-screen-sized entries CAN appear in the LRU, but only because dom0 asked
// for them through the target slot - the same condition under which the builder
// is already allowed to publish them (user rule 2: the builder still never
// fabricates a host size on its own).
#define RECENT_SIZE_MAX 4

static SRWLOCK g_RecentLock = SRWLOCK_INIT;
static IDD_MODE g_RecentSizes[RECENT_SIZE_MAX]; // [0] = most recent
static DWORD g_RecentCount;

// Move WxH to the front of the LRU (insert + evict oldest when full).
// Called from the resolution thread (successful exact apply) and once from the
// main loop thread (boot publish); readers take the lock shared.
static void RecentSizeNote(IN ULONG w, IN ULONG h)
{
    if (!IS_RESOLUTION_VALID(w, h))
        return;

    AcquireSRWLockExclusive(&g_RecentLock);
    DWORD at = g_RecentCount; // insertion point when not already present
    for (DWORD i = 0; i < g_RecentCount; i++)
    {
        if (g_RecentSizes[i].w == w && g_RecentSizes[i].h == h)
        {
            at = i;
            break;
        }
    }
    if (at == g_RecentCount && g_RecentCount < RECENT_SIZE_MAX)
        g_RecentCount++;
    if (at >= RECENT_SIZE_MAX)
        at = RECENT_SIZE_MAX - 1; // full and novel: the oldest entry falls off
    for (DWORD i = at; i > 0; i--)
        g_RecentSizes[i] = g_RecentSizes[i - 1];
    g_RecentSizes[0].w = w;
    g_RecentSizes[0].h = h;
    ReleaseSRWLockExclusive(&g_RecentLock);
}

// ---------------------------------------------------------------------------------------------
// DOM0'S MONITOR LAYOUT (owner 2026-12-18: "honor dom0 display configuration"; ADR-display point 6).
// guest/set-monitor-layout.ps1 (qubes.SetMonitorLayout) stores dom0's lines "W H X Y W_MM H_MM" as
// REG_MULTI_SZ HKLM\SOFTWARE\QubesIDD\Layout. The agent - the sole writer of the driver's lists - makes
// one IDD monitor per line: 'Monitors' carries one entry per monitor (its physical size is withheld - see
// LayoutWriteMonitors), 'Modes' carries each size, and SetDisplayConfig places each monitor at dom0's position.
// Measured on win10-mx (findings/idd.md, LAYOUT PLACEMENT): a target's connectorInstance is the driver's
// connector index, which is the layout line; two SetDisplayConfig calls - activate, then place - held.
#define REG_QUBES_IDD_LAYOUT_VALUE    L"Layout"
#define REG_QUBES_IDD_MONITORS_VALUE  L"Monitors"
#define QUBES_LAYOUT_MAX              8   // the driver's QUBES_IDD_MAX_MONITORS

typedef struct _QUBES_MONITOR
{
    LONG W, H, X, Y;     // dom0 pixels
    DWORD WMm, HMm;      // dom0's DPI-bucketed physical size, 0 = undefined
} QUBES_MONITOR;

// The layout in force: set by ResolutionApplyMonitorLayout, read by BuildIddModeSet. 0 = none - one
// monitor, the path every guest took before 2026-12-18.
static QUBES_MONITOR g_Layout[QUBES_LAYOUT_MAX];
static DWORD g_LayoutCount = 0;
// The driver's monitor list changed while the one-monitor path runs: its next exact apply reloads the
// driver even when the target mode is already offered (it is, from the layout's own mode set).
static BOOL g_LayoutForceObtain = FALSE;

static DWORD LayoutRead(OUT QUBES_MONITOR* out, OUT DWORD* count)
{
    WCHAR buf[QUBES_LAYOUT_MAX * 64 + 2] = { 0 };
    DWORD cb = sizeof(buf) - 2 * sizeof(WCHAR);
    *count = 0;
    DWORD status = RegGetValueW(HKEY_LOCAL_MACHINE, REG_QUBES_IDD_KEY, REG_QUBES_IDD_LAYOUT_VALUE,
        RRF_RT_REG_MULTI_SZ, NULL, buf, &cb);
    if (status != ERROR_SUCCESS)
        return status;   // FILE_NOT_FOUND: dom0 never sent one (no-monitor-layout set)
    for (const WCHAR* p = buf; *p; p += wcslen(p) + 1)
    {
        QUBES_MONITOR m = { 0 };
        if (*count >= QUBES_LAYOUT_MAX ||
            swscanf_s(p, L"%ld %ld %ld %ld %lu %lu", &m.W, &m.H, &m.X, &m.Y, &m.WMm, &m.HMm) != 6 ||
            m.W <= 0 || m.H <= 0 || !IS_RESOLUTION_VALID((ULONG)m.W, (ULONG)m.H))
        {
            LogWarning("MONLAYOUT stored line '%s' unusable - the stored layout is ignored", p);
            *count = 0;
            return ERROR_INVALID_DATA;
        }
        out[(*count)++] = m;
    }
    return *count ? ERROR_SUCCESS : ERROR_INVALID_DATA;
}

// The guest's coordinates ARE dom0's only when its primary - which Windows always puts at (0,0) - is the
// monitor at dom0's (0,0), and the bounding box is the host screen dom0 announced. A layout that is not
// (no monitor at the origin, or a stored layout from another screen) is not applied: one monitor, said.
static BOOL LayoutUsable(IN const QUBES_MONITOR* l, IN DWORD n, IN ULONG hostW, IN ULONG hostH)
{
    LONG right = 0, bottom = 0;
    BOOL origin = FALSE;
    for (DWORD i = 0; i < n; i++)
    {
        if (l[i].X < 0 || l[i].Y < 0)
            return FALSE;
        if (l[i].X == 0 && l[i].Y == 0)
            origin = TRUE;
        right = max(right, l[i].X + l[i].W);
        bottom = max(bottom, l[i].Y + l[i].H);
    }
    if (!origin)
    {
        LogWarning("MONLAYOUT no monitor at dom0's (0,0) - not applied, one monitor (guest coordinates would need an offset)");
        return FALSE;
    }
    if ((ULONG)right != hostW || (ULONG)bottom != hostH)
    {
        LogWarning("MONLAYOUT stored layout spans %ldx%ld, the host screen is %lux%lu - not applied, one monitor",
            right, bottom, hostW, hostH);
        return FALSE;
    }
    return TRUE;
}

// 'Monitors' = one "WIDTH_MMxHEIGHT_MM" per monitor (connector i = layout line i).
// *changed reports whether the driver's monitor set must be re-read.
// Every size is written 0x0 (undefined): dom0's millimetres are not a panel's. qvm-start-daemon rounds the screen's DPI
// to 96, 150, 200 or 300 and sends the size computed from that, so they encode a DPI. Windows reads a size as a panel
// and picks its own recommended scale from the diagonal - measured 2026-12-18 on win11-mx: 5120x1440 at 1354x381 mm
// (96 DPI) gave 200%, 3840x1440 at 1016x381 mm gave 200%, 2560x1440 at 677x381 mm gave 100%, and 0x0 gave 100%, the
// scale every guest had before the layout. Count and positions are dom0's; the size is withheld.
static DWORD LayoutWriteMonitors(IN DWORD n, OUT BOOL* changed)
{
    WCHAR want[QUBES_LAYOUT_MAX * 24 + 2] = { 0 };
    WCHAR have[QUBES_LAYOUT_MAX * 24 + 2] = { 0 };
    DWORD used = 0;
    *changed = FALSE;
    for (DWORD i = 0; i < n; i++)
    {
        if (FAILED(StringCchPrintfW(want + used, RTL_NUMBER_OF(want) - used - 1, L"%lux%lu", 0ul, 0ul)))
            return ERROR_INSUFFICIENT_BUFFER;
        used += (DWORD)wcslen(want + used) + 1;
    }
    want[used++] = L'\0';

    DWORD cb = sizeof(have) - 2 * sizeof(WCHAR);
    LSTATUS rc = RegGetValueW(HKEY_LOCAL_MACHINE, REG_QUBES_IDD_KEY, REG_QUBES_IDD_MONITORS_VALUE,
        RRF_RT_REG_MULTI_SZ, NULL, have, &cb);
    if (rc == ERROR_SUCCESS && cb == used * sizeof(WCHAR) && 0 == memcmp(have, want, cb))
        return ERROR_SUCCESS;
    // Measured 2026-12-18 on win11-mx: a mid-session layout event reported this list changed with the value
    // identical before and after, while the same compare matched at boot. Say what the read returned.
    LogInfo("MONLAYOUT monitor list differs: read rc=%ld cb=%lu want=%lu first=0x%04x", rc, cb,
        (ULONG)(used * sizeof(WCHAR)), (unsigned)have[0]);

    HKEY key;
    DWORD status = RegCreateKeyExW(HKEY_LOCAL_MACHINE, REG_QUBES_IDD_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
    if (status != ERROR_SUCCESS)
        return win_perror2(status, "opening the IDD key for Monitors");
    status = RegSetValueExW(key, REG_QUBES_IDD_MONITORS_VALUE, 0, REG_MULTI_SZ, (const BYTE*)want, used * sizeof(WCHAR));
    RegCloseKey(key);
    if (status != ERROR_SUCCESS)
        return win_perror2(status, "writing the IDD Monitors value");
    *changed = TRUE;
    return ERROR_SUCCESS;
}

static LONG LayoutQueryConfig(IN UINT32 flags, OUT DISPLAYCONFIG_PATH_INFO** paths, OUT UINT32* np,
    OUT DISPLAYCONFIG_MODE_INFO** modes, OUT UINT32* nm)
{
    *paths = NULL; *modes = NULL; *np = 0; *nm = 0;
    LONG rc = GetDisplayConfigBufferSizes(flags, np, nm);
    if (rc != ERROR_SUCCESS)
        return rc;
    *paths = calloc(max(*np, 1), sizeof(**paths));
    *modes = calloc(max(*nm, 1), sizeof(**modes));
    if (!*paths || !*modes)
        return ERROR_OUTOFMEMORY;
    return QueryDisplayConfig(flags, np, *paths, nm, *modes, NULL);
}

// The layout line a path's target is, or -1 for a target that is not a Qubes IDD monitor (the VGA).
static LONG LayoutTargetConnector(IN const DISPLAYCONFIG_PATH_INFO* path)
{
    DISPLAYCONFIG_TARGET_DEVICE_NAME tn;
    ZeroMemory(&tn, sizeof(tn));
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = path->targetInfo.adapterId;
    tn.header.id = path->targetInfo.id;
    if (DisplayConfigGetDeviceInfo(&tn.header) != ERROR_SUCCESS || !wcsstr(tn.monitorDevicePath, L"#QBS0001#"))
        return -1;
    return (LONG)tn.connectorInstance;
}

// Whether exactly the layout's monitors are active, each at its size and position. say: log what differs
// (the readback after an apply; the pre-check before one stays quiet).
static BOOL LayoutConfigMatches(IN const QUBES_MONITOR* l, IN DWORD n, IN BOOL say)
{
    DISPLAYCONFIG_PATH_INFO* paths = NULL;
    DISPLAYCONFIG_MODE_INFO* modes = NULL;
    UINT32 np = 0, nm = 0;
    BOOL match = TRUE;
    LONG rc = LayoutQueryConfig(QDC_ONLY_ACTIVE_PATHS, &paths, &np, &modes, &nm);
    if (rc != ERROR_SUCCESS || np != n)
    {
        if (say)
            LogError("MONLAYOUT readback: rc=%ld, %u active path(s) for %lu monitor(s)", rc, np, n);
        match = FALSE;
        goto end;
    }
    for (UINT32 i = 0; i < np && match; i++)
    {
        LONG li = LayoutTargetConnector(&paths[i]);
        UINT32 smi = paths[i].sourceInfo.modeInfoIdx;
        if (li < 0 || (DWORD)li >= n || smi >= nm || modes[smi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            if (say)
                LogError("MONLAYOUT readback: active path %u is not one of the layout monitors (connector %ld)", i, li);
            match = FALSE;
            break;
        }
        const DISPLAYCONFIG_SOURCE_MODE* sm = &modes[smi].sourceMode;
        if (sm->width != (UINT32)l[li].W || sm->height != (UINT32)l[li].H ||
            sm->position.x != l[li].X || sm->position.y != l[li].Y)
        {
            if (say)
                LogError("MONLAYOUT readback: monitor %ld is %ux%u@%ld,%ld, wanted %ldx%ld@%ld,%ld", li,
                    sm->width, sm->height, sm->position.x, sm->position.y, l[li].W, l[li].H, l[li].X, l[li].Y);
            match = FALSE;
        }
    }
end:
    free(paths);
    free(modes);
    return match;
}

// One ACTIVE path per layout line (target = that connector's monitor, source = a free source of the same
// adapter), every other path - the VGA - left out; then each source mode sized and placed; then read back:
// SDC_ALLOW_CHANGES may substitute a mode and still return 0, so the exact sizes and positions are checked.
static DWORD LayoutTopologyApply(IN const QUBES_MONITOR* l, IN DWORD n)
{
    const UINT32 sdc = SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_ALLOW_CHANGES | SDC_SAVE_TO_DATABASE;
    DISPLAYCONFIG_PATH_INFO* paths = NULL;
    DISPLAYCONFIG_MODE_INFO* modes = NULL;
    DISPLAYCONFIG_PATH_INFO chosen[QUBES_LAYOUT_MAX];
    UINT32 np = 0, nm = 0;
    DWORD status = ERROR_SUCCESS;

    // Already in force (a repeated XCONF, the same layout re-sent): applying it again would blink every monitor.
    if (LayoutConfigMatches(l, n, FALSE))
        return ERROR_SUCCESS;

    LONG rc = LayoutQueryConfig(QDC_ALL_PATHS, &paths, &np, &modes, &nm);
    if (rc != ERROR_SUCCESS)
    {
        status = win_perror2(rc, "MONLAYOUT QueryDisplayConfig(all)");
        goto end;
    }
    for (DWORD li = 0; li < n; li++)
    {
        LONG pick = -1;
        for (int pass = 0; pass < 2 && pick < 0; pass++)      // pass 0: the path already active for it
        {
            for (UINT32 i = 0; i < np && pick < 0; i++)
            {
                const DISPLAYCONFIG_PATH_INFO* p = &paths[i];
                if (!p->targetInfo.targetAvailable)
                    continue;
                if (pass == 0 && !(p->flags & DISPLAYCONFIG_PATH_ACTIVE))
                    continue;
                if (memcmp(&p->sourceInfo.adapterId, &p->targetInfo.adapterId, sizeof(LUID)))
                    continue;
                BOOL used = FALSE;
                for (DWORD k = 0; k < li; k++)
                    if (chosen[k].sourceInfo.id == p->sourceInfo.id &&
                        !memcmp(&chosen[k].sourceInfo.adapterId, &p->sourceInfo.adapterId, sizeof(LUID)))
                        used = TRUE;
                if (used || LayoutTargetConnector(p) != (LONG)li)
                    continue;
                pick = (LONG)i;
            }
        }
        if (pick < 0)
        {
            LogError("MONLAYOUT no display path for monitor %lu - the driver has not presented it", li);
            status = ERROR_NOT_READY;
            goto end;
        }
        chosen[li] = paths[pick];
        chosen[li].sourceInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        chosen[li].targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        chosen[li].flags = DISPLAYCONFIG_PATH_ACTIVE;
    }
    rc = SetDisplayConfig(n, chosen, 0, NULL, sdc);
    if (rc != ERROR_SUCCESS)
    {
        status = win_perror2(rc, "MONLAYOUT SetDisplayConfig(activate)");
        goto end;
    }

    free(paths); free(modes);
    rc = LayoutQueryConfig(QDC_ONLY_ACTIVE_PATHS, &paths, &np, &modes, &nm);
    if (rc != ERROR_SUCCESS)
    {
        status = win_perror2(rc, "MONLAYOUT QueryDisplayConfig(active)");
        goto end;
    }
    for (UINT32 i = 0; i < np; i++)
    {
        LONG li = LayoutTargetConnector(&paths[i]);
        UINT32 smi = paths[i].sourceInfo.modeInfoIdx;
        if (li < 0 || (DWORD)li >= n || smi == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || smi >= nm ||
            modes[smi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
        {
            LogError("MONLAYOUT active path %u is not one of the %lu layout monitors (connector %ld)", i, n, li);
            status = ERROR_INVALID_DATA;
            goto end;
        }
        modes[smi].sourceMode.width = (UINT32)l[li].W;
        modes[smi].sourceMode.height = (UINT32)l[li].H;
        modes[smi].sourceMode.position.x = l[li].X;
        modes[smi].sourceMode.position.y = l[li].Y;
    }
    rc = SetDisplayConfig(np, paths, nm, modes, sdc);
    if (rc != ERROR_SUCCESS)
    {
        status = win_perror2(rc, "MONLAYOUT SetDisplayConfig(place)");
        goto end;
    }

    if (!LayoutConfigMatches(l, n, TRUE))
        status = ERROR_INVALID_DATA;
end:
    free(paths);
    free(modes);
    return status;
}

// Build the multi-sz mode set for a target size. desc receives the M6SET log tail
// ("n=<count> target=WxH lru=<n> [max=WxH] [half=WxH]", absent entries omitted;
// lru = how many of the 8 slots the M7 recent-size LRU contributed); callers
// log it when they actually write. Returns the multi-sz length in WCHARs
// (including both terminators), 0 on failure.
static DWORD BuildIddModeSet(IN ULONG targetW, IN ULONG targetH,
    OUT WCHAR* multiSz, IN DWORD cchMax, OUT WCHAR* desc, IN DWORD cchDesc)
{
    IDD_MODE modes[IDD_MODE_SET_MAX];
    DWORD count = 0;

    // a. the target, always first (dom0's request slot)
    IddModeSetAdd(modes, &count, (LONG)targetW, (LONG)targetH);

    // a1. SEAMLESS: while seamless mode is active the guest desktop IS the
    // host-sized surface - SetSeamlessMode forces g_HostScreen* on every
    // StartFrameProcessing - so the host size must be OFFERED or that force
    // fails with DISP_CHANGE_BADMODE and seamless is dead (measured
    // 2026-08-06: host 5120x1440 absent from the computed set, work area and
    // capture failed behind it). This is consistent with the user's rule that
    // host-size modes appear only when the window is effectively fullscreen:
    // in seamless the whole host screen IS the window. Placed right after the
    // target so the 8-entry cap can never drop it.
    if (g_SeamlessMode && IS_RESOLUTION_VALID(g_HostScreenWidth, g_HostScreenHeight))
    {
        if (IddModeSetAdd(modes, &count, (LONG)g_HostScreenWidth, (LONG)g_HostScreenHeight))
            LogInfo("M6SEAMLESS host %lux%lu added to set", g_HostScreenWidth, g_HostScreenHeight);
        else
            LogWarning("M6SEAMLESS host %lux%lu NOT in set - seamless force will fail",
                g_HostScreenWidth, g_HostScreenHeight);
    }

    // Every monitor of dom0's layout is a mode its IDD monitor must offer (one shared list, ADR-display point 6).
    for (DWORD i = 0; i < g_LayoutCount; i++)
        if (!IddModeSetAdd(modes, &count, g_Layout[i].W, g_Layout[i].H))
            LogWarning("MONLAYOUT monitor %lu size %ldx%ld NOT in set", i, g_Layout[i].W, g_Layout[i].H);

    // a2. recently applied dom0 sizes (M7 LRU), most recent first, right after
    // the target: returning to one of them then needs no reload at all.
    DWORD lru = 0;
    AcquireSRWLockShared(&g_RecentLock);
    for (DWORD i = 0; i < g_RecentCount; i++)
    {
        DWORD before = count;
        IddModeSetAdd(modes, &count, (LONG)g_RecentSizes[i].w, (LONG)g_RecentSizes[i].h);
        if (count > before)
            lru++; // carried by the LRU (deduped-away entries are not counted)
    }
    ReleaseSRWLockShared(&g_RecentLock);

    // d. safety-net fallback
    IddModeSetAdd(modes, &count, 1024, 768);

    if (count == 0)
        return 0;

    DWORD used = 0;
    for (DWORD i = 0; i < count; i++)
    {
        if (cchMax - used < 13) // "99999x99999" + NUL + final multi-sz NUL
            return 0;
        if (FAILED(StringCchPrintf(multiSz + used, cchMax - used - 1, L"%lux%lu",
            modes[i].w, modes[i].h)))
            return 0;
        used += (DWORD)wcslen(multiSz + used) + 1;
    }
    multiSz[used++] = L'\0'; // multi-sz double terminator

    StringCchPrintf(desc, cchDesc, L"n=%lu target=%lux%lu lru=%lu", count, targetW, targetH, lru);

    return used;
}

// Write a built multi-sz to the key the Qubes IDD driver reads on monitor
// arrival / IOCTL reload (REG_QUBES_IDD_KEY in include/common.h) and remember it
// for change detection. Logs M6SET on success.
static DWORD WriteIddModeSetRaw(IN const WCHAR* multiSz, IN DWORD cch, IN const WCHAR* desc)
{
    HKEY key;
    DWORD status = RegCreateKeyEx(HKEY_LOCAL_MACHINE, REG_QUBES_IDD_KEY, 0, NULL, 0,
        KEY_SET_VALUE, NULL, &key, NULL);
    if (status != ERROR_SUCCESS)
        return win_perror2(status, "creating IDD modes registry key");

    status = RegSetValueEx(key, REG_QUBES_IDD_MODES_VALUE, 0, REG_MULTI_SZ,
        (const BYTE*)multiSz, cch * sizeof(WCHAR));
    RegCloseKey(key);
    if (status != ERROR_SUCCESS)
        return win_perror2(status, "writing IDD modes registry value");

    AcquireSRWLockExclusive(&g_IddModeSetLock);
    memcpy(g_IddModeSetLast, multiSz, cch * sizeof(WCHAR));
    g_IddModeSetLastCch = cch;
    ReleaseSRWLockExclusive(&g_IddModeSetLock);

    LogInfo("M6SET %s", desc);
    return ERROR_SUCCESS;
}

// Publish the computed mode set for a target size (unconditional write; callers
// on the obtain path reload the driver afterwards).
static DWORD WriteIddModeSet(IN ULONG targetW, IN ULONG targetH)
{
    WCHAR multiSz[IDD_MODES_CCH];
    WCHAR desc[128];
    DWORD cch = BuildIddModeSet(targetW, targetH, multiSz, RTL_NUMBER_OF(multiSz),
        desc, RTL_NUMBER_OF(desc));
    if (cch == 0)
        return ERROR_INVALID_PARAMETER;

    return WriteIddModeSetRaw(multiSz, cch, desc);
}

// Ask the RUNNING Qubes IDD driver to re-read the modes key via
// IOCTL_QIDD_RELOAD_MODES (monitor-level departure/arrival, no PnP restart;
// see QIDD_INTERFACE_GUID_INIT in include/common.h). Returns TRUE if at least
// one interface instance accepted the IOCTL.
static BOOL QiddReloadModes(void)
{
    static const GUID qiddInterfaceGuid = QIDD_INTERFACE_GUID_INIT;

    HDEVINFO devList = SetupDiGetClassDevs(&qiddInterfaceGuid, NULL, NULL,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (devList == INVALID_HANDLE_VALUE)
    {
        win_perror("SetupDiGetClassDevs(QIDD interface)");
        return FALSE;
    }

    BOOL reloaded = FALSE;
    SP_DEVICE_INTERFACE_DATA iface;
    iface.cbSize = sizeof(iface);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(devList, NULL, &qiddInterfaceGuid, i, &iface); i++)
    {
        BYTE detailBuffer[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA) + MAX_PATH * sizeof(WCHAR)];
        SP_DEVICE_INTERFACE_DETAIL_DATA* detail = (SP_DEVICE_INTERFACE_DETAIL_DATA*)detailBuffer;
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA);
        if (!SetupDiGetDeviceInterfaceDetail(devList, &iface, detail, sizeof(detailBuffer), NULL, NULL))
        {
            win_perror("SetupDiGetDeviceInterfaceDetail(QIDD)");
            continue;
        }

        HANDLE device = CreateFile(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (device == INVALID_HANDLE_VALUE)
        {
            win_perror("opening QIDD device interface");
            continue;
        }

        DWORD returned = 0;
        BOOL ok = DeviceIoControl(device, IOCTL_QIDD_RELOAD_MODES, NULL, 0, NULL, 0, &returned, NULL);
        CloseHandle(device);
        if (!ok)
        {
            win_perror("IOCTL_QIDD_RELOAD_MODES");
            continue;
        }

        reloaded = TRUE;
    }

    SetupDiDestroyDeviceInfoList(devList);
    return reloaded;
}

// ---- M7: reload rate limiter -----------------------------------------------
// A reload is a display-topology change (monitor departure + arrival). Two of
// them in quick succession is the pattern under which the guest livelocks
// against the Xen PV machinery (FINDINGS 2026-08-05 cont 9, 2026-08-06 cont 4),
// and the dom0-side fixes are gated on upstream review, so the guest enforces a
// minimum spacing itself.
//
// The wait happens ONLY on the obtain path in SetVideoModeExact, INSIDE the
// branch that has already established that the requested mode is not offered and
// a reload is therefore unavoidable. Every replug=0 route (RESNOOP,
// an LRU/published size that IsExactModeAvailable
// accepts) returns or falls through without ever reaching this call, so nothing
// that would not have replugged anyway can be delayed by it.
//
// Sleeping there is safe: the obtain runs on the resolution thread, which is
// debounced and latest-wins - it holds no vchan state and a newer dom0 request
// simply supersedes this one. ResolutionPublishBootModeSet runs on the main loop
// thread instead and therefore only STAMPS the tick, never waits.
#define MIN_REPLUG_INTERVAL_MS 2500

// GetTickCount64 of the last reload we issued; 0 = none this process.
// Written on the resolution thread and once on the main loop thread (boot
// publish, which cannot race it - the connect sequence precedes any obtain).
static ULONGLONG g_LastReloadTick;

static void NoteIddReload(void)
{
    g_LastReloadTick = GetTickCount64();
}

// Block until MIN_REPLUG_INTERVAL_MS has passed since the last reload.
// Resolution thread only.
static void ThrottleBeforeIddReload(void)
{
    if (g_LastReloadTick == 0)
        return;

    ULONGLONG now = GetTickCount64();
    ULONGLONG since = now - g_LastReloadTick;
    if (since >= MIN_REPLUG_INTERVAL_MS)
        return;

    ULONGLONG wait = MIN_REPLUG_INTERVAL_MS - since;
    LogInfo("M7THROTTLE waiting %I64u ms before reload", wait);
    Sleep((DWORD)wait);
}

// Restart the Qubes IDD device in-process (what `devcon restart` does) so the
// driver re-reads the modes key. Returns TRUE if a matching device was restarted.
// Fallback only: the PnP replug disturbs the Xen platform device (grant-revoke
// spins, lost event-channel delivery) - prefer QiddReloadModes().
static BOOL RestartQubesIddDevice(void)
{
    HDEVINFO devList = SetupDiGetClassDevs(NULL, NULL, NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (devList == INVALID_HANDLE_VALUE)
    {
        win_perror("SetupDiGetClassDevs");
        return FALSE;
    }

    BOOL restarted = FALSE;
    SP_DEVINFO_DATA device;
    device.cbSize = sizeof(device);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devList, i, &device); i++)
    {
        WCHAR hardwareIds[512]; // REG_MULTI_SZ
        ZeroMemory(hardwareIds, sizeof(hardwareIds)); // guarantee multi-sz termination
        if (!SetupDiGetDeviceRegistryProperty(devList, &device, SPDRP_HARDWAREID, NULL,
            (BYTE*)hardwareIds, (DWORD)(sizeof(hardwareIds) - 2 * sizeof(WCHAR)), NULL))
            continue;

        BOOL match = FALSE;
        for (const WCHAR* id = hardwareIds; *id; id += wcslen(id) + 1)
        {
            if (0 == _wcsicmp(id, QUBES_IDD_HARDWARE_ID))
            {
                match = TRUE;
                break;
            }
        }

        if (!match)
            continue;

        SP_PROPCHANGE_PARAMS propChange;
        ZeroMemory(&propChange, sizeof(propChange));
        propChange.ClassInstallHeader.cbSize = sizeof(SP_CLASSINSTALL_HEADER);
        propChange.ClassInstallHeader.InstallFunction = DIF_PROPERTYCHANGE;
        propChange.StateChange = DICS_PROPCHANGE;
        propChange.Scope = DICS_FLAG_GLOBAL;
        propChange.HwProfile = 0;

        if (!SetupDiSetClassInstallParams(devList, &device, &propChange.ClassInstallHeader, sizeof(propChange)) ||
            !SetupDiCallClassInstaller(DIF_PROPERTYCHANGE, devList, &device))
        {
            win_perror("restarting Qubes IDD device");
            continue;
        }

        LogInfo("replugged Qubes IDD device (index %lu)", i);
        restarted = TRUE;
    }

    SetupDiDestroyDeviceInfoList(devList);
    return restarted;
}

// Is at least one QIDD device interface present? Guard for the boot publish so
// non-IDD systems are left alone entirely.
static BOOL QiddInterfacePresent(void)
{
    static const GUID qiddInterfaceGuid = QIDD_INTERFACE_GUID_INIT;

    HDEVINFO devList = SetupDiGetClassDevs(&qiddInterfaceGuid, NULL, NULL,
        DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (devList == INVALID_HANDLE_VALUE)
        return FALSE;

    SP_DEVICE_INTERFACE_DATA iface;
    iface.cbSize = sizeof(iface);
    BOOL present = SetupDiEnumDeviceInterfaces(devList, NULL, &qiddInterfaceGuid, 0, &iface);
    SetupDiDestroyDeviceInfoList(devList);
    return present;
}

// One-shot startup publish: arm the driver's mode list with the full computed set
// and make it live with a single reload, so the recent sizes switch blink-free
// from first use. Called from the connect sequence after HandleXconf/SetVideoMode
// and WorkAreaInit/WorkAreaApply, i.e. when g_Screen* is final. Every failure is non-fatal (NEVEREXIT):
// log and continue - the exact-obtain path still works without it.
void ResolutionPublishBootModeSet(void)
{
    static BOOL done; // connect sequence runs on the main loop thread only
    if (done)
        return;
    done = TRUE;

    if (!IS_RESOLUTION_VALID(g_ScreenWidth, g_ScreenHeight))
    {
        LogWarning("M6BOOT skipped: no valid screen size (%lux%lu)",
            g_ScreenWidth, g_ScreenHeight);
        return;
    }

    if (!QiddInterfacePresent())
    {
        LogInfo("M6BOOT skipped: QIDD interface not present");
        return;
    }

    // Seed the M7 LRU with the size the desktop is actually running at (dom0's
    // xconf / the last size that stuck), so the first resize away from it can
    // come back for free. It is an applied size by definition, not a request.
    RecentSizeNote(g_ScreenWidth, g_ScreenHeight);

    if (WriteIddModeSet(g_ScreenWidth, g_ScreenHeight) != ERROR_SUCCESS)
    {
        LogWarning("M6BOOT modes-key write failed - continuing"); // non-fatal
        return;
    }

    // NO RELOAD AT BOOT. Publishing the set is free; making it live is not - the driver answers a
    // reload by departing and re-arriving the monitor, unconditionally and without comparing the
    // sets (driver/IddSampleDriver/Driver.cpp: IddCxMonitorDeparture then FinishInit), which is a
    // hot unplug of the display. This function runs two statements before StartFrameProcessing
    // creates the desktop duplication, so the duplication was being built into a topology still
    // settling from a replug we had just issued - and that boot window is where the recorded
    // ACCESS_LOST events actually cluster (17 of 24 natural occurrences; FINDINGS 4113 counts 8
    // transient 0x887a0026 in a single cold boot, one of them failing CaptureInitialize outright).
    // The A7 retry loop in StartFrameProcessingWithRetry exists to survive precisely this.
    //
    // Nothing needs the reload here. The desktop is already running at g_ScreenWidth x
    // g_ScreenHeight, so the mode in use is offered by definition; the reload only pre-arms LATER
    // switches, and the first such switch performs its own obtain anyway. This is the discipline
    // the sibling function below already states: registry rewrite only, "the next natural obtain
    // makes the new set live" - a dom0 panel move must not blink the screen, and neither must a
    // boot.
    LogInfo("M6BOOT target=%lux%lu published, no reload (live on the next obtain)",
        g_ScreenWidth, g_ScreenHeight);
}

// Recompute the published set when seamless mode changes (called from SetSeamlessMode). Registry
// rewrite ONLY, and only on an actual change - no reload: it must not blink the
// screen; the next natural obtain makes the new set live.
void ResolutionRecomputeIddModeSet(void)
{
    // Target slot = the currently applied screen size (the last dom0 request that
    // stuck). Before the first successful mode set there is no target yet; the
    // boot publish covers first arming.
    ULONG targetW = g_ScreenWidth, targetH = g_ScreenHeight;
    if (!IS_RESOLUTION_VALID(targetW, targetH))
        return;

    WCHAR multiSz[IDD_MODES_CCH];
    WCHAR desc[128];
    DWORD cch = BuildIddModeSet(targetW, targetH, multiSz, RTL_NUMBER_OF(multiSz),
        desc, RTL_NUMBER_OF(desc));
    if (cch == 0)
        return;

    AcquireSRWLockShared(&g_IddModeSetLock);
    BOOL same = (g_IddModeSetLastCch == cch &&
        0 == memcmp(g_IddModeSetLast, multiSz, cch * sizeof(WCHAR)));
    ReleaseSRWLockShared(&g_IddModeSetLock);
    if (same)
        return;

    if (WriteIddModeSetRaw(multiSz, cch, desc) == ERROR_SUCCESS)
        LogInfo("M6DEFER registry updated, live on next obtain");
    // failure already logged by WriteIddModeSetRaw; non-fatal by design
}

// dom0's window size is the single source of truth: any applied size other than
// the exact requested one makes gui-daemon resize the user's window to match
// ("resize-to-viewport" - forbidden). Either the exact size is applied, if needed
// after obtaining it from the Qubes IDD, or the current resolution is kept as-is.
// Runs only on the resolution-change thread (the sole dom0-sourced call site goes
// through RequestResolutionChange), so the replug+wait never blocks the vchan loop.
// Stale-echo filter state: during the replug's capture outage gui-daemon's window
// still has the PREVIOUS size and echoes it back as MSG_CONFIGURE; treating that
// echo as fresh dom0 intent reverted a just-applied exact size (user-reported
// 2026-08-05). Remember what size an exact apply REPLACED and when; a dom0 request
// for exactly that size arriving within the echo window is dropped. Genuine user
// intent survives: a real drag back keeps requesting past the window and the
// debounced latest-wins path re-delivers it.
static ULONG g_EchoPrevW, g_EchoPrevH;
static ULONGLONG g_EchoWindowEnd; // GetTickCount64 deadline; 0 = no window
#define EXACT_ECHO_WINDOW_MS 4000

// While an exact-obtain (replug + apply) is in flight the desktop TRANSITS through
// intermediate real modes (monitor re-arrival default, e.g. 1920x1080); the daemon
// must never learn about them (they echo back as fake dom0 intent and the window
// visibly twitches - user-reported spontaneous revert, FINDINGS 2026-08-05).
// Written on the resolution thread only; read cross-thread as a benign racy hint.
static volatile LONG g_ExactInFlight;
static ULONG g_ExactTargetW, g_ExactTargetH;

// M0BLINK: GetTickCount64 stamp taken at obtain-start (just before the registry
// write of a novel-size obtain). Shared with the A6ACKREPAINT site in
// vchan-handlers.c, which read-and-clears it to log repaint latency relative to
// the obtain. 0 = no obtain awaiting its repaint.
volatile LONG64 g_M0BlinkObtainStart;
// Same stamp, consumed by the optimistic post-dump repaint in main.c (see
// resolution.h): that repaint, not the ack-gated one, is when pixels reach dom0.
volatile LONG64 g_M0BlinkFirstPaintStart;

LONG64 ResolutionM0BlinkObtainStart(void)
{
    return g_M0BlinkObtainStart;
}

BOOL ResolutionExactObtainInFlight(void)
{
    return g_ExactInFlight != 0;
}

// Re-read the mode Windows is ACTUALLY in and adopt it if the belief has drifted.
//
// The belief can rot out-of-band: measured live 2026-08-12, the agent applied and
// verified 5120x1440 (RESAPPLIED readback confirmed it) and the mode later reverted
// to 1920x1080 with no agent-initiated request - leaving g_ScreenWidth/Height stale
// for the rest of the session. Every consumer then skews: absolute input injection
// (S2 mouse offset, unclickable toasts), the work-area rect (SPI_SETWORKAREA 0x57
// every 30 s), and the screen grant (A3CHECK g=5120x1440 ctx=1920x1080).
//
// Called from the WM_DISPLAYCHANGE listener, i.e. AFTER Windows already switched -
// adopting here never asks Windows for anything (source-of-truth rule untouched).
// Skipped while an exact obtain is in flight or inside its echo window: transit
// modes flip rapidly there and the obtain's own bookkeeping records the outcome.
void ResolutionAdoptCurrent(void)
{
    if (g_ExactInFlight)
        return;
    if (g_EchoWindowEnd != 0 && GetTickCount64() < g_EchoWindowEnd)
        return;
    // dom0's layout in force: the screen is the monitors' bounding box, not the primary's mode.
    if (g_LayoutCount > 1)
        return;

    DEVMODE current;
    ZeroMemory(&current, sizeof(current));
    current.dmSize = sizeof(current);
    if (!EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &current))
        return;

    if (current.dmPelsWidth == g_ScreenWidth && current.dmPelsHeight == g_ScreenHeight)
        return;

    LogWarning("RESDRIFT believed=%lux%lu actual=%lux%lu - adopting the actual mode",
        g_ScreenWidth, g_ScreenHeight, current.dmPelsWidth, current.dmPelsHeight);
    g_ScreenWidth = current.dmPelsWidth;
    g_ScreenHeight = current.dmPelsHeight;
    // Deliberately NOT persisted to the registry: the saved size is the last INTENDED
    // one (dom0's), and a boot should aim there rather than at whatever a drift left
    // behind. Only in-memory bookkeeping and its direct consumers are corrected here.
    WorkAreaApply();
}

// May the recovery path announce this geometry to the daemon (MSG_CONFIGURE w0)?
// The capture thread's recovery cycle LAGS the resolution thread's apply: a
// transit mode observed during the replug can surface up to ~100 ms after the
// in-flight flag clears (measured 75 ms - the transit leaked, the daemon echoed
// it, wrong size applied). So the gate covers the whole settle window: while it
// is open, ONLY the exact target may be announced.
BOOL ResolutionShouldAnnounceGeometry(IN ULONG width, IN ULONG height)
{
    if (g_ExactInFlight)
        return width == g_ExactTargetW && height == g_ExactTargetH;
    if (g_EchoWindowEnd != 0 && GetTickCount64() < g_EchoWindowEnd)
        return width == g_ExactTargetW && height == g_ExactTargetH;
    return TRUE;
}

// Sizes the desktop transited during the current/last obtain (recorded by the
// recovery path when it suppresses A6CONFIGURE). Only THESE, plus the pre-apply
// size, are echo suspects - anything else inside the settle window is genuine
// user intent and must be applied (a settled drag's request never re-arrives, so
// dropping it loses it: measured 2026-08-05, RESECHO ate a real 2055x1308).
#define ECHO_SUSPECT_MAX 6
static ULONG g_EchoSuspectW[ECHO_SUSPECT_MAX], g_EchoSuspectH[ECHO_SUSPECT_MAX];
static DWORD g_EchoSuspectCount;

// Known-unappliable request memo (see SetVideoModeExact): the one request Windows last
// answered with a different mode, valid until the TTL passes or an exact apply succeeds.
#define MISMATCH_MEMO_TTL_MS 60000
static ULONG g_LastMismatchReqW, g_LastMismatchReqH;
static ULONG g_LastMismatchAppliedW, g_LastMismatchAppliedH;
static ULONGLONG g_LastMismatchUntil;

void ResolutionNoteTransitSize(IN ULONG width, IN ULONG height)
{
    for (DWORD i = 0; i < g_EchoSuspectCount; i++)
        if (g_EchoSuspectW[i] == width && g_EchoSuspectH[i] == height)
            return;
    if (g_EchoSuspectCount < ECHO_SUSPECT_MAX)
    {
        g_EchoSuspectW[g_EchoSuspectCount] = width;
        g_EchoSuspectH[g_EchoSuspectCount] = height;
        g_EchoSuspectCount++;
    }
}

static BOOL IsEchoSuspect(IN ULONG width, IN ULONG height)
{
    if (width == g_EchoPrevW && height == g_EchoPrevH)
        return TRUE;
    for (DWORD i = 0; i < g_EchoSuspectCount; i++)
        if (g_EchoSuspectW[i] == width && g_EchoSuspectH[i] == height)
            return TRUE;
    return FALSE;
}

static ULONG SetVideoModeExact(IN ULONG width, IN ULONG height)
{
    if (!IS_RESOLUTION_VALID(width, height))
    {
        LogError("Resolution is invalid: %lu x %lu", width, height);
        return ERROR_INVALID_PARAMETER;
    }

    // A forced obtain (dom0's monitors went from several to one) is never a no-op: g_Screen* is still the
    // layout's bounding box, the host size - measured 2026-12-18 on win11-mx, RESNOOP kept two monitors.
    if (width == g_ScreenWidth && height == g_ScreenHeight && !g_LayoutForceObtain)
    {
        LogInfo("RESNOOP %lux%lu", width, height);
        return ERROR_SUCCESS;
    }

    // Known-unappliable memo. Since RESAPPLIED-MISMATCH now ADOPTS the applied size,
    // a repeat of the same failed request no longer RESNOOPs (belief != request), and
    // a daemon that keeps re-sending it would drive a full replug attempt every time.
    // Remember the one (request -> applied) pair that last mismatched and skip its
    // repeats for a bounded time; the TTL keeps a later-possible mode (fresh IDD mode
    // set, monitor change) retryable, and any successful exact apply clears it.
    if (!g_LayoutForceObtain && g_LastMismatchReqW == width && g_LastMismatchReqH == height &&
        g_LastMismatchAppliedW == g_ScreenWidth && g_LastMismatchAppliedH == g_ScreenHeight &&
        GetTickCount64() < g_LastMismatchUntil)
    {
        LogInfo("RESKEEP %lux%lu known-unappliable (Windows applied %lux%lu last time)",
            width, height, g_ScreenWidth, g_ScreenHeight);
        return ERROR_SUCCESS;
    }

    // Echo handling inside the settle window after an apply. Only KNOWN-SUSPECT
    // sizes (the pre-apply size and sizes the desktop transited during the
    // obtain) are treated as possible daemon echoes - and even those are
    // DEFERRED to the window's end rather than dropped, then applied: a settled
    // drag's request never re-arrives, so a dropped genuine request is lost
    // forever (measured: a real 2055x1308 was eaten by the drop version).
    // Anything else is fresh user intent and applies immediately. Worst case for
    // a residual echo: one late bounce, which converges (each apply is exact and
    // the daemon follows it).
    if (g_EchoWindowEnd != 0 && width != g_ExactTargetW && IsEchoSuspect(width, height))
    {
        ULONGLONG now = GetTickCount64();
        if (now < g_EchoWindowEnd)
        {
            LogInfo("RESECHO %lux%lu suspect - deferring %I64u ms (settle window after %lux%lu)",
                width, height, g_EchoWindowEnd - now, g_ExactTargetW, g_ExactTargetH);
            Sleep((DWORD)(g_EchoWindowEnd - now));
            // latest-wins still holds: if a newer request arrived meanwhile, the
            // resolution thread's event is set and it will supersede this apply.
        }
    }

    // Decide ONCE whether this apply needs a reload, BEFORE anything is armed.
    // Everything the driver already offers - the target of the last obtain, the
    // M7 LRU entries - answers TRUE here and takes the
    // replug=0 route below without ever touching the rate limiter.
    // This block deliberately precedes the in-flight/target arming: while the
    // limiter waits, the desktop is still at the PREVIOUS target and must keep
    // streaming to dom0. Arming first would make ResolutionShouldAnnounceGeometry
    // hold every frame for the length of the wait (visible freeze).
    BOOL forced = g_LayoutForceObtain;
    g_LayoutForceObtain = FALSE;
    BOOL needObtain = forced || !IsExactModeAvailable(width, height);
    if (forced)
        LogInfo("MONLAYOUT obtain forced: the driver's monitor list changed");
    if (needObtain)
    {
        // A reload is unavoidable, so it is now legal to spend time spacing it
        // away from the previous one.
        ThrottleBeforeIddReload();
        // The wait is long enough that a reload issued just before this request
        // (the boot publish, or a preceding obtain) may have landed meanwhile;
        // re-check rather than force a topology change nobody needs any more.
        // A forced obtain is needed whatever the mode list says (the monitor list changed).
        needObtain = forced || !IsExactModeAvailable(width, height);
        if (!needObtain)
            LogInfo("M7THROTTLE mode became available while waiting - no reload");
        // latest-wins still holds across the wait: a newer dom0 request has
        // already re-signalled the resolution thread's event and supersedes this
        // apply once it returns (same contract as the RESECHO defer above).
    }

    BOOL replugged = FALSE;
    // Has anything CONFIRMED the mode is offered? TRUE here because the only way past the checks
    // above without an obtain is IsExactModeAvailable() having said yes. It becomes the pre-flight's
    // own answer when an obtain runs, and it decides whether a refused apply gets a settling window.
    BOOL modeConfirmed = TRUE;
    ULONGLONG m0Start = 0; // M0BLINK obtain-start stamp; 0 = no obtain needed
    g_ExactTargetW = width;
    g_ExactTargetH = height;
    g_EchoSuspectCount = 0; // fresh obtain, fresh transit list
    InterlockedExchange(&g_ExactInFlight, 1);

    if (needObtain)
    {
        // try to obtain the exact mode from the Qubes IDD: publish the computed
        // mode set (target first) in the driver's registry key, make the driver
        // reload it (IOCTL preferred, PnP replug as fallback), wait for the mode
        // to appear
        m0Start = GetTickCount64();
        InterlockedExchange64(&g_M0BlinkObtainStart, (LONG64)m0Start);
        InterlockedExchange64(&g_M0BlinkFirstPaintStart, (LONG64)m0Start);
        LogInfo("M0BLINK obtain-start %lux%lu t=%I64u", width, height, m0Start);
        if (WriteIddModeSet(width, height) != ERROR_SUCCESS)
        {
            LogWarning("RESKEEP %lux%lu-unavailable keeping %lux%lu reason=modes-key-write-failed",
                width, height, g_ScreenWidth, g_ScreenHeight);
            InterlockedExchange64(&g_M0BlinkObtainStart, 0); // obtain aborted, no repaint expected
            InterlockedExchange64(&g_M0BlinkFirstPaintStart, 0);
            InterlockedExchange(&g_ExactInFlight, 0);
            return ERROR_SUCCESS;
        }

        if (QiddReloadModes())
        {
            LogInfo("QIDD ioctl-reload ok");
        }
        else
        {
            LogWarning("QIDD ioctl-reload unavailable, falling back to device restart (PnP)");
            if (!RestartQubesIddDevice())
            {
                LogWarning("RESKEEP %lux%lu-unavailable keeping %lux%lu reason=idd-not-present",
                    width, height, g_ScreenWidth, g_ScreenHeight);
                InterlockedExchange64(&g_M0BlinkObtainStart, 0); // obtain aborted, no repaint expected
                InterlockedExchange64(&g_M0BlinkFirstPaintStart, 0);
                InterlockedExchange(&g_ExactInFlight, 0);
                return ERROR_SUCCESS;
            }
        }

        // A topology change was issued (either branch above returned early on
        // failure): stamp it so the next one is spaced by the M7 limiter.
        NoteIddReload();

        {
            ULONGLONG now = GetTickCount64();
            LogInfo("M0BLINK reload-returned t=%I64u sinceobtain=%I64u ms", now, now - m0Start);
        }

        // Poll cadence. The old loop SLEPT A FULL 250 ms STEP BEFORE ITS FIRST CHECK,
        // so the mode-offered phase could never cost less than 250 ms no matter how
        // fast the driver was - and the measurement says the driver is fast:
        // reload-returned at 16 ms, mode-offered at 281 ms, polls=1. That is one
        // quantum of sleeping followed by a check that passed on its first try; the
        // mode was already being offered and nothing was looking. Check immediately,
        // then poll tightly, then decay to the old step so a driver that genuinely
        // takes seconds costs the same handful of wakeups it always did. The probe is
        // ChangeDisplaySettings(CDS_TEST) - a query, it never changes the mode.
        ULONGLONG waitStart = GetTickCount64();
        ULONG polls = 0;
        BOOL offered = FALSE;
        BOOL secureSkip = FALSE;
        for (;;)
        {
            polls++;
            if (IsExactModeAvailable(width, height))
            {
                offered = TRUE;
                break;
            }
            // THE PRE-FLIGHT CANNOT SUCCEED ON THE SECURE DESKTOP, so do not spend the deadline
            // finding that out. MEASURED, campaign 20261018-123812, upgrade cell, one thread:
            //   161936.279  secure-desktop ENTERED (input desktop 'Winlogon')
            //   161937.153  reload-returned sinceobtain=47 ms      <- the wait starts
            //   161949.252  RESWAIT 5120x1440 not offered within 12000 ms (deadline; 74 polls)
            //   161949.252  secure-desktop LEFT (input desktop 'Default')
            // 74 probes over twelve seconds, every one of them while the input desktop was Winlogon,
            // and the mode became available in the same millisecond the secure desktop was left. A
            // healthy run is polls=2 at sinceobtain=125 ms.
            //
            // AND THE FIRST EXPLANATION OF THIS WAS WRONG, which is why the sequence is quoted in
            // full. I read the closing "from=Winlogon,to=Default" as a thread stranded on a stale
            // desktop and added an AttachToInputDesktop() inside this loop (Jev 0.72/0.85 on that
            // brief). The entry at 161936.279 refutes it: the thread attached TO Winlogon a second
            // BEFORE the wait began and held the input desktop throughout, so there was no mismatch
            // and re-attaching could only return to the same desktop. That change is reverted.
            //
            // NOT A SILENCE, AND NOT THE STUCK-AT-LOGON GUARD. The skip is stated at Info below with
            // the reason; a mode that is still not offered once the desktop is ordinary keeps its
            // RESWAIT warning unchanged; and an apply that fails reports its own status on the
            // apply-failed path. A guest genuinely stuck at the sign-in screen is caught where it
            // always was - the harness's session deadline plus its screen verdict, which is what
            // found PWFUSE42 (findings/issues.md) - not by this pre-flight, which only runs when a
            // resize was requested in the first place.
            if (g_OnSecureDesktop)
            {
                secureSkip = TRUE;
                break;
            }
            ULONGLONG elapsed = GetTickCount64() - waitStart;
            if (elapsed >= EXACT_MODE_WAIT_TIMEOUT_MS)
                break;
            Sleep(elapsed < 500 ? 15 : (elapsed < 2000 ? 50 : EXACT_MODE_WAIT_STEP_MS));
        }

        if (secureSkip)
        {
            // Said, not swallowed: which desktop stopped the probe, and that the apply follows.
            LogInfo("RESWAIT %lux%lu pre-flight skipped after %lu poll(s): the input desktop is the "
                L"secure desktop, where CDS_TEST cannot see the mode - applying without it "
                L"(the apply reports its own status)", width, height, polls);
            RecordExactWaitExpiry(width, height);
        }
        else if (!offered)
        {
            // A DEADLINE IS NOT A STATEMENT ABOUT THE FUTURE. "mode-never-appeared" claimed the mode
            // would never come, and on 2026-10-08 it came 1.4 s later: the duplication adopted
            // exactly the requested 5120x1440 while this line said it was unavailable. The wait has
            // three exits and this is the DEADLINE one, so it says so, with the bound it used.
            // And "keeping %lux%lu" printed "keeping 0x0", because at agent start g_ScreenWidth and
            // g_ScreenHeight are unset - there was no current mode to keep. Say THAT instead of
            // printing a size that does not exist.
            // A FAILED PRE-FLIGHT MUST NOT VETO THE REAL OPERATION. This branch used to
            // `return ERROR_SUCCESS` here - BEFORE SetVideoModeInternal, which is the actual
            // apply - so a CDS_TEST that said "no" meant the requested mode was never even
            // attempted: twelve seconds of polling, nothing applied, and a warning claiming the
            // mode would never appear. MEASURED 2026-10-08 on win11r-logvol: it appeared 1.4 s
            // later and the duplication adopted exactly the 5120x1440 we had asked for, so the
            // guest got its resolution by luck rather than because we applied it.
            // CDS_TEST IS A QUERY, NOT AN ORACLE, and it is a query we may be putting to the wrong
            // adapter (it was device-less until today, and this product's desktop is not
            // necessarily on the primary display). Attempting the apply costs ONE call and either
            // works or returns a SPECIFIC error, which the apply-failed path below already logs
            // with its status - a real diagnosis instead of "never appeared".
            // Why the pre-flight missed it is still unresolved (Jev: root_cause
            // insufficient-evidence 0.70 across three candidates). This does not need that answer:
            // trying the operation is right whichever of them is true.
            // The M0BLINK stamps are deliberately NOT cleared - a repaint IS expected if the apply
            // works - and $g_ExactInFlight stays held until the common exit below.
            RecordExactWaitExpiry(width, height);
            // Both lines end at "applying anyway": that the pre-flight is a query which cannot veto the
            // apply, and that an apply which fails reports its own status (the apply-failed path below),
            // is the reasoning above, not something to repeat per occurrence. At agent start no current
            // mode is recorded yet, which is the first line's case.
            if (g_ScreenWidth == 0 || g_ScreenHeight == 0)
                LogWarning("RESWAIT %lux%lu not offered within %u ms (deadline; %lu polls), no current mode yet, applying anyway",
                    width, height, (unsigned)EXACT_MODE_WAIT_TIMEOUT_MS, polls);
            else
                LogWarning("RESWAIT %lux%lu not offered within %u ms (deadline; %lu polls), mode now %lux%lu, applying anyway",
                    width, height, (unsigned)EXACT_MODE_WAIT_TIMEOUT_MS, polls, g_ScreenWidth, g_ScreenHeight);
        }
        else

        {
            ULONGLONG now = GetTickCount64();
            LogInfo("M0BLINK mode-offered t=%I64u polls=%lu sinceobtain=%I64u ms",
                now, polls, now - m0Start);
        }

        replugged = TRUE;   // reached on BOTH paths now: the apply is attempted either way
        // The pre-flight's verdict, carried to the apply. FALSE on both exits that confirm nothing -
        // the secure-desktop skip and the deadline - which are exactly the two that end in
        // "applying anyway" with no evidence the mode is live.
        modeConfirmed = offered;
    }

    // Several monitors -> one: the replug brings the VGA output back, and the solo pass detaching it AFTER this apply
    // reset the IDD monitor to its EDID-preferred 1920x1080 - measured 2026-12-18 on win11-mx (build of dfafa25:
    // applied 5120x1440, solo detach 1.5 s later, RESDRIFT 1920x1080). The same SetDisplayConfig the layout uses,
    // with ONE monitor - the IDD's connector 0 alone, at this size, saved to the database - keeps the VGA out.
    if (forced && modeConfirmed)
    {
        const QUBES_MONITOR one = { (LONG)width, (LONG)height, 0, 0, 0, 0 };
        DWORD placed = LayoutTopologyApply(&one, 1);
        LogInfo("MONLAYOUT one monitor placed alone at %lux%lu: %s (0x%lx)", width, height,
            placed == ERROR_SUCCESS ? L"ok" : L"FAILED", placed);
    }

    // No confirmation that the mode is offered -> let a refused apply settle (see the window in
    // SetVideoModeInternal). A confirmed mode that is then refused is a contradiction, not a race,
    // and keeps reporting on the first refusal.
    ULONG status = SetVideoModeInternal(width, height, modeConfirmed ? 0u : EXACT_MODE_APPLY_SETTLE_MS);
    if (status != ERROR_SUCCESS)
    {
        LogWarning("RESKEEP %lux%lu-unavailable keeping %lux%lu reason=apply-failed-0x%lx",
            width, height, g_ScreenWidth, g_ScreenHeight, status);
        InterlockedExchange64(&g_M0BlinkObtainStart, 0); // no repaint expected for this obtain
        InterlockedExchange64(&g_M0BlinkFirstPaintStart, 0);
        InterlockedExchange(&g_ExactInFlight, 0);
        return status;
    }

    // readback-verify (A2-style): re-read what Windows actually applied
    DEVMODE appliedMode;
    ZeroMemory(&appliedMode, sizeof(appliedMode));
    appliedMode.dmSize = sizeof(appliedMode);
    if (!EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &appliedMode))
    {
        // Without the current settings there is nothing to verify the applied resolution against.
        LogWarning("EnumDisplaySettings(ENUM_CURRENT_SETTINGS) failed; applied resolution unverified");
    }
    else if (appliedMode.dmPelsWidth != width || appliedMode.dmPelsHeight != height)
    {
        // ADOPT the applied size, do not just log it. Everything downstream keys off
        // g_ScreenWidth/Height: HandleMotion/HandleButton normalize absolute input by it
        // while Windows denormalizes over the mode ACTUALLY in effect, so recording the
        // requested-but-not-applied size skews every injected pointer position by the
        // ratio of the two - GWeck's S2 "mouse lands ~1 cm low" (verified root cause
        // 2026-08-12). This does NOT resize anything and does not touch dom0's window -
        // the source-of-truth rule governs what we ASK Windows for, never what we record
        // as the outcome; bookkeeping a size Windows refused helps no one.
        LogWarning("RESAPPLIED-MISMATCH applied=%lux%lu expected=%lux%lu - adopting the applied size",
            appliedMode.dmPelsWidth, appliedMode.dmPelsHeight, width, height);

        // Arm the known-unappliable memo BEFORE overwriting width/height: a daemon that
        // re-sends this exact request within the TTL gets a cheap RESKEEP instead of a
        // fresh replug attempt.
        g_LastMismatchReqW = width;
        g_LastMismatchReqH = height;
        g_LastMismatchAppliedW = appliedMode.dmPelsWidth;
        g_LastMismatchAppliedH = appliedMode.dmPelsHeight;
        g_LastMismatchUntil = GetTickCount64() + MISMATCH_MEMO_TTL_MS;

        width = appliedMode.dmPelsWidth;
        height = appliedMode.dmPelsHeight;
    }
    else
    {
        // Exact success invalidates the memo: modes evidently can change now.
        g_LastMismatchUntil = 0;
    }

    LogInfo("RESEXACT %lux%lu replug=%d", width, height, replugged ? 1 : 0);

    if (m0Start != 0)
    {
        ULONGLONG now = GetTickCount64();
        LogInfo("M0BLINK applied %lux%lu t=%I64u sinceobtain=%I64u ms", width, height, now, now - m0Start);
    }

    InterlockedExchange(&g_ExactInFlight, 0);

    // A display mode change makes Windows reload the cursor scheme, undoing
    // HideCursors()' blanked system cursors - the guest "shadow cursor" returns
    // (user-reported after resizes). Re-blank after every applied mode change;
    // HideCursors self-guards on DisableCursor and is idempotent.
    HideCursors();

    // M7: this size is now APPLIED (every RESKEEP path returned above), so it
    // earns its place in the LRU and will be published with the next mode set -
    // coming back to it later is then a replug=0 apply.
    RecentSizeNote(width, height);

    // arm the stale-echo filter with the size this apply REPLACED
    g_EchoPrevW = g_ScreenWidth;
    g_EchoPrevH = g_ScreenHeight;
    g_EchoWindowEnd = GetTickCount64() + EXACT_ECHO_WINDOW_MS;

    g_ScreenWidth = width;
    g_ScreenHeight = height;
    // save last-set resolution to use on next startup
    CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_WIDTH_VALUE, g_ScreenWidth, NULL);
    CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_HEIGHT_VALUE, g_ScreenHeight, NULL);
    // resolution changed: recompute the guest work area against the new screen
    WorkAreaApply();

    return ERROR_SUCCESS;
}

// Whether the Qubes IDD sources offer every layout monitor's size - as many sources offering a size as
// layout monitors have it. A count of sources with modes is not enough: the sources of the monitors
// BEFORE a reload have modes too, so a count returned at once and the topology could be applied to the
// departing monitors.
static BOOL LayoutSizesOffered(IN const QUBES_MONITOR* l, IN DWORD n)
{
    WCHAR names[QUBES_LAYOUT_MAX * 2][CCHDEVICENAME];
    DWORD sources = 0;
    for (DWORD i = 0; sources < RTL_NUMBER_OF(names); i++)
    {
        DISPLAY_DEVICEW dev;
        ZeroMemory(&dev, sizeof(dev));
        dev.cb = sizeof(dev);
        if (!EnumDisplayDevicesW(NULL, i, &dev, 0))
            break;
        if (IsQubesIddAdapter(dev.DeviceString))
            StringCchCopyW(names[sources++], CCHDEVICENAME, dev.DeviceName);
    }
    for (DWORD i = 0; i < n; i++)
    {
        DWORD want = 0, have = 0;
        for (DWORD j = 0; j < n; j++)
            if (l[j].W == l[i].W && l[j].H == l[i].H)
                want++;
        for (DWORD s = 0; s < sources; s++)
            if (IsExactModeAvailableOn(names[s], (ULONG)l[i].W, (ULONG)l[i].H))
                have++;
        if (have < want)
            return FALSE;
    }
    return TRUE;
}

// After a reload the driver presents the monitors again within seconds (measured ~5 s on win10-mx and
// win11-mx); 30 s keeps a 5x slower machine inside the bound. Missing them is a failure, said.
static DWORD LayoutWaitSources(IN const QUBES_MONITOR* l, IN DWORD n)
{
    ULONGLONG deadline = GetTickCount64() + 30000;
    while (!LayoutSizesOffered(l, n))
    {
        if (GetTickCount64() >= deadline)
        {
            LogError("MONLAYOUT the driver did not offer the %lu monitors' sizes in 30 s", n);
            return ERROR_TIMEOUT;
        }
        Sleep(250);
    }
    return ERROR_SUCCESS;
}

// Back to one monitor: the driver's monitor list goes and the one-monitor path (the caller's) sizes the
// desktop, its own obtain reload re-reading both lists. NOT a reload here: measured 2026-12-18 on win11-mx,
// a collapse reload, a one-monitor-size reload and the obtain's reload back to back left the desktop at
// 1920x1080 - a monitor arriving from an earlier reload after the exact apply had landed at 5120x1440.
// Used when a layout cannot be applied and when the desktop leaves seamless.
static void LayoutCollapse(void)
{
    // The list can be one a PREVIOUS boot left (shut down on two dom0 monitors, started on one): this process's
    // count is 0 then, so the stored value - not the count - says whether the driver still makes several monitors.
    // A guest that never had a list deletes nothing and reloads nothing (ADR-display point 5).
    BOOL wasLayout = g_LayoutCount != 0;
    BOOL removed = FALSE;
    g_LayoutCount = 0;
    HKEY key;
    if (ERROR_SUCCESS == RegOpenKeyExW(HKEY_LOCAL_MACHINE, REG_QUBES_IDD_KEY, 0, KEY_SET_VALUE, &key))
    {
        removed = RegDeleteValueW(key, REG_QUBES_IDD_MONITORS_VALUE) == ERROR_SUCCESS;
        RegCloseKey(key);
    }
    if (!wasLayout && !removed)
        return;
    g_LayoutForceObtain = TRUE;
    LogInfo("MONLAYOUT collapsing to one monitor%s - the next apply reloads the driver",
        wasLayout ? L"" : L" (a monitor list left by an earlier boot)");
}

// dom0's layout, applied: ERROR_SUCCESS = its monitors are the desktop (g_Screen* = the host screen, their
// bounding box); ERROR_NOT_SUPPORTED = no layout of two or more monitors, the caller's one-monitor path
// runs; any other error = logged, collapsed to one monitor.
static DWORD ResolutionApplyMonitorLayout(IN ULONG hostW, IN ULONG hostH)
{
    QUBES_MONITOR l[QUBES_LAYOUT_MAX];
    DWORD n = 0;
    BOOL monitorsChanged = FALSE;

    // One monitor is the driver's default (no 'Monitors' value, sizes withheld - LayoutWriteMonitors): nothing to
    // publish, so the first boot after an upgrade reloads nothing.
    if (LayoutRead(l, &n) != ERROR_SUCCESS || !LayoutUsable(l, n, hostW, hostH) || n == 1)
    {
        LayoutCollapse();   // a layout in force that dom0 no longer sends goes, with its monitor list
        return ERROR_NOT_SUPPORTED;
    }

    memcpy(g_Layout, l, n * sizeof(l[0]));
    g_LayoutCount = n;
    DWORD status = WriteIddModeSet(hostW, hostH);
    if (status == ERROR_SUCCESS)
        status = LayoutWriteMonitors(n, &monitorsChanged);
    if (status == ERROR_SUCCESS)
    {
        // NO RELOAD when the layout is already in force (ADR-display point 5: the boot path publishes
        // without one - a boot reload was the #1 ACCESS_LOST trigger). Measured 2026-12-18 on win11-mx: every
        // boot with a stored layout reloaded, because the mode-set comparison was against this process's own
        // cache, empty at start. A reload is for a changed monitor list or a size the driver does not offer.
        if (!monitorsChanged && LayoutConfigMatches(l, n, FALSE))
        {
            LogInfo("MONLAYOUT %lu monitors already in force - no reload", n);
        }
        else if (monitorsChanged || !LayoutSizesOffered(l, n))
        {
            LogInfo("MONLAYOUT %lu monitors: driver reload (monitor list %s)", n, monitorsChanged ? L"changed" : L"same");
            status = QiddReloadModes() ? LayoutWaitSources(l, n) : ERROR_GEN_FAILURE;
        }
    }
    if (status == ERROR_SUCCESS)
        status = LayoutTopologyApply(l, n);
    if (status != ERROR_SUCCESS)
    {
        LogError("MONLAYOUT %lu monitors NOT applied (0x%lx) - one monitor", n, status);
        LayoutCollapse();
        return status;
    }

    g_ScreenWidth = hostW;
    g_ScreenHeight = hostH;
    CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_WIDTH_VALUE, g_ScreenWidth, NULL);
    CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_HEIGHT_VALUE, g_ScreenHeight, NULL);
    WorkAreaApply();
    for (DWORD i = 0; i < n; i++)
        LogInfo("MONLAYOUT monitor %lu: %ldx%ld at %ld,%ld (dom0's %lux%lu mm withheld)", i, l[i].W, l[i].H, l[i].X, l[i].Y, l[i].WMm, l[i].HMm);
    LogInfo("MONLAYOUT %lu monitors in force, desktop %lux%lu", n, hostW, hostH);
    return ERROR_SUCCESS;
}

// Whether a window of w x h covers a whole screen: the guest desktop, or - with dom0's layout in force - any
// one of its monitors (at least pct% of each side; pct 100 = that size or larger). Mode 1 (boot/logon/
// shutdown, never mapped) and Mode 2 (an app filling the screen, dom0's gui-allow-fullscreen) are identified
// by this size: on two monitors a LogonUI fills ONE monitor, not the desktop.
BOOL ResolutionCoversMonitor(IN LONG w, IN LONG h, IN ULONG pct)
{
    if (g_ScreenWidth && g_ScreenHeight &&
        (ULONGLONG)w * 100 >= (ULONGLONG)g_ScreenWidth * pct && (ULONGLONG)h * 100 >= (ULONGLONG)g_ScreenHeight * pct)
        return TRUE;
    for (DWORD i = 0; i < g_LayoutCount; i++)
        if ((ULONGLONG)w * 100 >= (ULONGLONG)g_Layout[i].W * pct && (ULONGLONG)h * 100 >= (ULONGLONG)g_Layout[i].H * pct)
            return TRUE;
    return FALSE;
}

// Exactly one of dom0's monitors' size, with its layout in force.
BOOL ResolutionIsMonitorSize(IN LONG w, IN LONG h)
{
    for (DWORD i = 0; i < g_LayoutCount; i++)
        if (w == g_Layout[i].W && h == g_Layout[i].H)
            return TRUE;
    return FALSE;
}

// qubes.SetMonitorLayout signalled: dom0's monitors changed (or the GUI connected). The fresh layout is the
// authority for the host screen - dom0 sends no new MSG_XCONF when a monitor is plugged, the Linux agent
// resizes its screen from these same lines - so its bounding box becomes the host size, and the desktop is
// re-applied through the one path every resolution change takes.
void ResolutionMonitorLayoutChanged(void)
{
    QUBES_MONITOR l[QUBES_LAYOUT_MAX];
    DWORD n = 0;
    if (LayoutRead(l, &n) != ERROR_SUCCESS)
        return;
    LONG right = 0, bottom = 0;
    for (DWORD i = 0; i < n; i++)
    {
        right = max(right, l[i].X + l[i].W);
        bottom = max(bottom, l[i].Y + l[i].H);
    }
    if (!IS_RESOLUTION_VALID((ULONG)right, (ULONG)bottom))
        return;
    if ((ULONG)right != g_HostScreenWidth || (ULONG)bottom != g_HostScreenHeight)
    {
        LogInfo("MONLAYOUT host screen %lux%lu -> %ldx%ld (dom0's new layout)", g_HostScreenWidth, g_HostScreenHeight, right, bottom);
        g_HostScreenWidth = (ULONG)right;
        g_HostScreenHeight = (ULONG)bottom;
    }
    LogInfo("MONLAYOUT dom0 sent %lu monitor(s)", n);
    if (g_SeamlessMode)
        (void)RequestResolutionChange((LONG)right, (LONG)bottom, L"monitor-layout");
}

ULONG SetVideoMode(IN ULONG width, IN ULONG height, IN const WCHAR* source)
{
    LogVerbose("%lu x %lu", width, height);

    // instrumentation (log-only): what was requested, before any snapping
    LogInfo("RESREQ %lux%lu src=%s", width, height, source);

    // DOM0'S MONITORS (ADR-display point 6): a seamless desktop at the host size is dom0's layout when it sent
    // one of two or more monitors; any other desktop - the non-seamless window, or no layout - is one monitor.
    if (g_SeamlessMode && width == g_HostScreenWidth && height == g_HostScreenHeight && QiddInterfacePresent())
    {
        if (ResolutionApplyMonitorLayout(width, height) == ERROR_SUCCESS)
            return ERROR_SUCCESS;
    }
    else
    {
        LayoutCollapse();
    }

    // dom0-sourced requests must never be snapped to a different mode:
    // exact size or keep the current one (see SetVideoModeExact)
    if (source && 0 == wcscmp(source, L"dom0"))
        return SetVideoModeExact(width, height);

    // Seamless needs the HOST size EXACTLY (the framebuffer the daemon composits
    // from is host-sized). On an IDD-backed desktop the offered modes are the
    // computed set, so SelectSupportedMode's boot-time g_SupportedModes cache
    // cannot contain the host size and its "closest" pick is a mode the driver
    // no longer offers -> ChangeDisplaySettings BADMODE, no seamless (measured
    // 2026-08-06). Route the force through the exact-follow path instead, which
    // publishes the set (host entry included by BuildIddModeSet, see a1),
    // reloads the driver through QiddReloadModes and waits for the mode - all
    // under the M7 replug rate limiter. Only when the Qubes IDD is actually
    // present: on a fixed-mode adapter the legacy snap is still the better
    // answer, and stock behaviour must not change.
    if (source && 0 == wcscmp(source, L"seamless-force") && QiddInterfacePresent())
        return SetVideoModeExact(width, height);

    // EVERY OTHER SOURCE TOO, whenever the Qubes IDD is the display: its mode list is ours to
    // extend, so "the driver does not offer this size" is not a reason to downgrade the desktop,
    // it is a reason to publish the size. Without this the legacy fall-through below is a TRAP,
    // not merely a downgrade - measured 2026-08-15 on a guest whose IDD had just been created by
    // the 4.3.1 installer, restoring a 1920x1200 desktop (src=lastapplied):
    //
    //     RESREQ 1920x1200 src=lastapplied
    //     RESSNAP 1920x1080 SNAPPED          <- matched against the list as it is TODAY
    //     RESAPPLIED 1920x1080
    //     WriteIddModeSetRaw: M6SET n=2 target=1920x1080   <- publishes the SNAPPED size
    //
    // The publish happens AFTER the snap and carries the snapped target, so the wanted mode never
    // becomes available and every later attempt snaps again - a 1920x1200 monitor is pinned to
    // 1920x1080 for the life of the guest. dom0 keeps a 1920x1200 window over a 1920x1080 desktop,
    // which is the reported "pointer about 1 cm below where Windows thinks it is" plus a dead band
    // (forum 42717 post 54). SetVideoModeExact instead publishes the REQUEST, reloads the driver
    // and waits for the mode, all under the same replug rate limiter.
    //
    // A guest with no Qubes IDD still takes the legacy path below - a fixed-mode adapter cannot be
    // taught new modes, and stock behaviour there must not change.
    //   HKLM\SOFTWARE\QubesIDD!ModeSnapFaultInject = 1 forces the legacy fall-through even with
    //   the IDD present, i.e. re-introduces the trap on the SAME binary so the fix can be seen to
    //   fail: with it set the log must show RESSNAP ... SNAPPED and M6SET carrying the snapped
    //   size, without it RESAPPLIED must carry the REQUESTED size. Absent (the shipped state)
    //   this is one registry read and dead code.
    DWORD snapFault = 0, cbSnapFault = sizeof(snapFault), typeSnapFault = 0;
    if (ERROR_SUCCESS != RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\QubesIDD",
                                      L"ModeSnapFaultInject", RRF_RT_REG_DWORD, &typeSnapFault,
                                      &snapFault, &cbSnapFault))
        snapFault = 0;

    if (QiddInterfacePresent() && !snapFault)
        return SetVideoModeExact(width, height);

    if (snapFault)
        // A size the driver does not offer yet is downgraded and the downgrade published (RESSNAP ... SNAPPED, M6SET).
        LogWarning("ModeSnapFaultInject=%lu - taking the LEGACY snap path on purpose: an unoffered size is downgraded",
            snapFault);

    DWORD mode = SelectSupportedMode(width, height);

    // "no opinion" - see SelectSupportedMode. ERROR_SUCCESS deliberately, not a failure code:
    // the failure branch below clears g_SeamlessMode as a side effect, and the caller already
    // treats a failure as "continue at the current resolution" anyway. Same observable outcome,
    // strictly less state change.
    if (mode == MAXDWORD)
        return ERROR_SUCCESS;

    // instrumentation (log-only): what SelectSupportedMode chose,
    // marked SNAPPED when it differs from the request
    if ((ULONG)g_SupportedModes.Dimensions[mode].x != width || (ULONG)g_SupportedModes.Dimensions[mode].y != height)
        LogInfo("RESSNAP %ldx%ld SNAPPED", g_SupportedModes.Dimensions[mode].x, g_SupportedModes.Dimensions[mode].y);
    else
        LogInfo("RESSNAP %ldx%ld", g_SupportedModes.Dimensions[mode].x, g_SupportedModes.Dimensions[mode].y);

    width = g_SupportedModes.Dimensions[mode].x;
    height = g_SupportedModes.Dimensions[mode].y;

    if (width == g_ScreenWidth && height == g_ScreenHeight)
    {
        LogInfo("RESNOOP %lux%lu", width, height);
        return ERROR_SUCCESS;
    }

    // No settling window: this path applies a mode SelectSupportedMode picked from the modes the
    // driver already offers, so a refusal here is not a mode that is still going live.
    ULONG status = SetVideoModeInternal(width, height, 0u);
    if (ERROR_SUCCESS != status)
    {
        g_SeamlessMode = FALSE;

        LogDebug("SetVideoModeInternal failed: 0x%x, keeping original resolution %lux%lu", status, g_ScreenWidth, g_ScreenHeight);
    }
    else
    {
        // Fix A2, implemented: re-read what Windows ACTUALLY applied and record THAT.
        // g_ScreenWidth/Height feeds input normalization (HandleMotion/HandleButton),
        // the work-area computation and the screen grant size; recording a size Windows
        // did not keep skews all three (S2 mouse offset, SPI_SETWORKAREA 0x57, and the
        // A3CHECK grant/context mismatch - all measured live 2026-08-12).
        DEVMODE appliedMode;
        ZeroMemory(&appliedMode, sizeof(appliedMode));
        appliedMode.dmSize = sizeof(appliedMode);
        if (EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &appliedMode))
        {
            LogInfo("RESAPPLIED %lux%lu", appliedMode.dmPelsWidth, appliedMode.dmPelsHeight);
            if (appliedMode.dmPelsWidth != width || appliedMode.dmPelsHeight != height)
            {
                LogWarning("RESAPPLIED-MISMATCH applied=%lux%lu expected=%lux%lu - adopting the applied size",
                    appliedMode.dmPelsWidth, appliedMode.dmPelsHeight, width, height);
                width = appliedMode.dmPelsWidth;
                height = appliedMode.dmPelsHeight;
            }
        }
        else
        {
            // Without the current settings there is nothing to verify the applied resolution against; the requested
            // one is adopted.
            LogWarning("EnumDisplaySettings(ENUM_CURRENT_SETTINGS) failed; applied resolution unverified");
        }

        HideCursors(); // mode change reloads the cursor scheme - re-blank (see exact path)
        g_ScreenWidth = width;
        g_ScreenHeight = height;
        // save last-set resolution to use on next startup
        CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_WIDTH_VALUE, g_ScreenWidth, NULL);
        CfgWriteDword(NULL, REG_CONFIG_FULLSCREEN_HEIGHT_VALUE, g_ScreenHeight, NULL);
        // ...and remember it as the WINDOWED size too, but ONLY when it is not the host-sized
        // seamless force. Those two were the same value before, so the seamless force wiped
        // the only record of a windowed size and entering non-seamless had nothing smaller to
        // return to (see the entry path in SetSeamlessMode).
        if (!(g_HostScreenWidth > 0 && g_ScreenWidth >= (g_HostScreenWidth * 99) / 100 &&
              g_ScreenHeight >= (g_HostScreenHeight * 99) / 100))
        {
            CfgWriteDword(NULL, REG_CONFIG_WINDOWED_WIDTH_VALUE, g_ScreenWidth, NULL);
            CfgWriteDword(NULL, REG_CONFIG_WINDOWED_HEIGHT_VALUE, g_ScreenHeight, NULL);
        }
        // resolution changed: recompute the guest work area against the new screen
        WorkAreaApply();
    }

    return status;
}

// This thread triggers resolution change if RESOLUTION_CHANGE_TIMEOUT passes
// after last screen resize message received from gui daemon.
// This is to not change resolution on every such message (multiple times per second).
static DWORD WINAPI ResolutionChangeThread(void *param)
{
    DWORD waitResult;
    RESOLUTION_THREAD_PARAMS* args = (RESOLUTION_THREAD_PARAMS*)param;

    while (TRUE)
    {
        // Wait indefinitely for an initial "change resolution" event.
        WaitForSingleObject(args->Event, INFINITE);
        LogDebug("resolution change requested: %dx%d", args->Width, args->Height);

        do
        {
            // If event is signaled again before timeout expires: ignore and wait for another one.
            waitResult = WaitForSingleObject(args->Event, RESOLUTION_CHANGE_TIMEOUT);
            LogVerbose("second wait result: %lu", waitResult);
        } while (waitResult == WAIT_OBJECT_0);

        // If we're here, that means the wait finally timed out.
        // We can change the resolution now.
        LogInfo("resolution change: %dx%d", args->Width, args->Height);

        SetVideoMode(args->Width, args->Height, args->Source);
    }
    return ERROR_SUCCESS;
}

// TRUE when the size currently applied was requested by dom0 - i.e. the user sized or
// maximized the qube's window. The non-seamless guard consults this: dom0 asking for a
// host-sized desktop is the ONE explicit, legitimate way for a qube to fill the screen,
// while the guest asking for it is the self-promotion that must never happen.
BOOL g_ResolutionFromDom0 = FALSE;

DWORD RequestResolutionChange(IN LONG width, IN LONG height, IN const WCHAR* source)
{
    static RESOLUTION_THREAD_PARAMS threadArgs = { 0 };

    // This thread triggers resolution change if RESOLUTION_CHANGE_TIMEOUT passes
    // after last screen resize message received from gui daemon.
    // This is to not change resolution on every such message (multiple times per second).
    static HANDLE thread = NULL;

    LogVerbose("%dx%d", width, height);

    g_ResolutionFromDom0 = (source && 0 == wcscmp(source, L"dom0"));

    if (!threadArgs.Event)
        threadArgs.Event = CreateEvent(NULL, FALSE, FALSE, NULL);

    if (!threadArgs.Event)
        return win_perror("creating resolution change request event");

    if (!thread)
        thread = CreateThread(NULL, 0, ResolutionChangeThread, &threadArgs, 0, 0);

    if (!thread)
        return win_perror("creating resolution change thread");

    threadArgs.Width = width;
    threadArgs.Height = height;
    threadArgs.Source = source;
    if (!SetEvent(threadArgs.Event))
        return win_perror("signaling resolution change request event");

    return ERROR_SUCCESS;
}
