# seatdisplay/ — MultiseatSeatDisplay (work in progress)

The display adapter of a seat's session: a UMDF indirect display driver (IddCx 1.4,
remote session driver). termsrv creates
`SWD\RemoteDisplayEnum\MultiseatSeatDisplay&SessionId_N` when the protocol provider
names `MultiseatSeatDisplay` in `IWRdsWddmIddProps::GetHardwareId` (spike knob:
`SpikeIddHardwareId` on the Splitseat WinStation key). The driver gives the session one
monitor and receives its frames through a swap chain; v0 saves one every two seconds as
`%ProgramData%\Multiseat\logs\seat_session<N>.bmp`.

```powershell
# VM, elevated
pnputil /add-driver build\drivers\Debug\MultiseatSeatDisplay\MultiseatSeatDisplay.inf /install
Set-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat' SpikeIddHardwareId MultiseatSeatDisplay
.\spikes\protocol\display_trace.ps1      # start seat 2 under an IddCx trace, print IddCx's messages
```

Logs: `C:\Users\Public\MultiseatSeatDisplay.log` (the UMDF host's restricted token cannot
write elsewhere reliably). IddCx's own messages: `display_trace.ps1` decodes its WPP trace
with TMF extracted from the public `IddCx.pdb` (download it on a machine with internet:
`https://msdl.microsoft.com/download/symbols/IddCx.pdb/<guid><age>/IddCx.pdb`, GUID from
the trace header; `tracepdb -f IddCx.pdb -p C:\Users\jaeca\tmf`).

## Status

Working: the driver loads in the seat session, the adapter starts ("Successful adapter
start … Session Id N"), the monitor is created and connected, termsrv reports
`OnDriverLoad` to the provider.

**What RdpIdd does** (IddCx trace during a real RDP connection, via the RDP shim):
adapter caps 0xC5 (REMOTE | USE_SMALLEST_MODE | CAN_PROCESS_FP16 |
REMOTE_ALL_TARGET_MODES_MONITOR_COMPATIBLE); nothing in `EvtIddCxAdapterInitFinished`;
then rdpcorets (after termsrv's `OnDriverLoad`) sends IOCTLs 0x80000040, 0x80000040,
0x80000048, 0x8000004C, 0x80000044, and inside the last one RdpIdd creates the monitor
(`EvtIddCxAdapterQueryTargetInfo`, one target mode = the client's 2560x1440,
`QueryTargetModes2`), calls `IddCxAdapterDisplayConfigUpdate2` (physical size override
590x333 mm); the kernel answers SET_TIMINGS, `CommitModes2`, hardware cursor setup, frames.

**Now implemented the same way:** the driver waits; the provider sends
`IOCTL_MSSD_CONNECT` from `OnDriverLoad` (src/shared/include/multiseat/seatdisplay_ioctl.h)
and the driver creates the monitor and layout inside it (accepted, "connect -> ok"). The
provider also answers termsrv's private properties like RDP does (`{2918DB60}`,
`{D1A771D3}`, `{EAA68A24}` -> ULONG 0). **Still:** termsrv ends the session about 70 ms after
the layout is set (PreDisconnect reason 17, before any SET_TIMINGS; dxgkrnl shows the
adapter start and a monitor mode set that never completes). Candidates next: the rest of
RdpIdd's sequence (IddCx 1.10 `*2` callbacks: QueryTargetInfo, QueryTargetModes2,
CommitModes2, DisplayConfigUpdate2; caps 0xC0 bits; one target mode), what the four
earlier IOCTLs set up, and termsrv's own trace for reason 17.

**Several monitors per seat, native resolution:** a seat can have up to four monitors
(`IOCTL_MSSD_SET_MONITORS`, `src/shared/include/multiseat/seatdisplay_ioctl.h`). The provider's
connect creates the first; afterwards the compositor sends the list its layout needs (one
monitor per seat monitor its views use, each the pixel size of its view) through the service,
because the device only accepts opens from session 0 (and, being tagged with the seat's
session, is not even listed in other sessions). The driver creates/removes monitors
(`IddCxMonitorArrival` / `IddCxMonitorDeparture`), offers each its requested size as the
preferred mode (`IddCxMonitorUpdateModes` on a resize), and lays them out left to right
(`IddCxAdapterDisplayConfigUpdate`). Each monitor has its own EDID serial (index + 1), so
Windows tells them apart. Tested in the VM: one -> two monitors (960x1080 each), a live
resize of one to 640x1080, and removing it again.

**Frames to the compositor:** every frame of each monitor is copied into a ring of three
shared textures (keyed mutex, NT handles named
`Global\MultiseatSeatFrame<session>_<monitor>_<gen>_<i>`) with a header section and event per
session and monitor (`src/shared/include/multiseat/seatframes.h`);
`src/compositor/` (MultiseatCompositor) shows them on monitors or in windows, laid out from the frontend. Bitmaps only with knob
`SaveFrames=1`.

**SOLVED 2026-12-09: `IDDCX_ADAPTER_CAPS.MaxDisplayPipelineRate` was 0.** With a
kernel debugger on the VM (KDNET) the failing request was traced to IndirectKmd
`INDIRECT_DEVICE::EnumVidPnCofuncModality` returning STATUS_UNSUCCESSFUL (its source line
0x151): it offers only source modes whose required bandwidth fits the adapter's budget
(`adapter+0x390`, from MaxDisplayPipelineRate), and with 0 none fit. Earlier requests had a
pinned source mode and skipped that check, which is why only the broker's
`ApplyDisplayState` request failed. RdpIdd sets it to ~0 (unlimited); we now do too (knob
`NoPipelineRate=1` restores 0). Result: seat 2 runs on MultiseatSeatDisplay, the swap chain
delivers 1920x1080 frames (rendered on the Basic Render Driver in the VM) and the driver
saves them as `seat_session<N>.bmp`. A first swap chain may end with 0x887a0026
(DXGI_ERROR_ACCESS_LOST) during the initial mode commits; the next one is kept.

Note: the first session after installing a new driver package can miss the hand-over
(the new devnode is installed and restarted once, and termsrv never calls OnDriverLoad);
the next session works.

**Who actually rejects it (traced 2026-12-08):** not termsrv. The chain, from ETW
(DxgKrnl, Kernel-PnP, DispBroker*, `Microsoft.Windows.Graphics.DxgDiagnostics`
{221d444c-d07e-4fde-b425-15b746cf535b}) and the public PDBs of dxgkrnl / DispBroker /
win32kbase:

1. `IddCxAdapterDisplayConfigUpdate` -> IddCx escape 0x2 -> dxgkrnl does not apply it; it
   caches it per session (`DXGSESSIONDATA` "cached IDD display config request").
2. When the session's display broker (DispBroker.Desktop.dll inside the session's
   **dwm.exe**) connects, dxgkrnl re-sends it (`SendCachedIddDisplayConfigRequest`, ALPC msg
   0x120000). The broker's `RemoteSessionHandler::ApplyDisplayState` calls
   `DisplayState::FunctionalizeCore` -> win32u `FunctionalizeDisplayConfig`, which fails:
   DispBroker logs "Failed to functionalize topology" (displaystate.cpp 435, 0xD0000001).
3. dxgkrnl logs (AzureTriage) "Failed to re-send IDD display config request in session N,
   Status 0xC0000001" and fails the adapter (PnP problem 43, ProblemStatus 0) -> termsrv's
   IddStateMachine `DeviceHasProblem` -> PreDisconnect reason 17.
4. In dxgkrnl, `CCD_TOPOLOGY::FunctionalizeWorker` (remote-session branch) logs the
   FUNCTIONALIZE_PACKET "begin" (1 path, target 256 on our adapter) but never a BML packet:
   it fails inside `BmlGetPathModalityForAdapter` before mode matching. Candidates: the
   session check there (caller session's terminal LUID from win32k
   `DxgkCddEngIsRemoteConnection`, UserSessionState+0xdbd0, must equal the adapter's
   +0x130c) or `CreateClientVidPn` / `BmlPreparePathOrderAndVidPn`. Static reading can't
   tell which; next step is a kernel debugger on the VM (KDNET) to break there.

Ruled out on the way (each tested): missing EDID (now supplied: "MSE0001" monitor appears),
monitor type (OTHER 0xFFFFFFFF like RdpIdd: same result), the provider closing its device
handle (now kept until OnDriverUnload, like rdpcorets: same result). RdpIdd itself
(RdpIdd.dll + PDB) uses the IddCx 1.10 `*2` callbacks, monitor type OTHER, EDID only when
the client sends one, and talks to rdpcorets over file read/write, not IOCTLs.

**Why (as far as can be seen):** reason 17 is `ERRINFO_CLOSE_STACK_ON_DRIVER_FAILURE`,
"the display driver in the remote session started successfully, but due to internal
failures was not usable by the remoting stack". termsrv's public symbols show a private
remote display pipeline: `CRemoteDisplayDeviceContext::IddStateMachineInsertEvent`,
`CRemoteTerminal::StartRemoteDisplayDevice`, `DispatchRemoteDisplayDeviceHasProblem`,
`SendRdpIddIoctl`, `CConnectionEx::CRDPCallback::DisplayIOCtl`. RDP's provider reaches it
through private interfaces (termsrv QIs the connection for `{753E526F-...}`, rdpcorets QIs
termsrv's listener callback for `{19B43226-...}`; neither is in any SDK header), and the
IOCTLs RdpIdd receives (0x80000040...) go through that pipeline. A third-party remote
display driver would have to take part in it: undocumented, and likely to change with
Windows updates. Our driver gets no such IOCTLs and the session is closed once its monitor
is configured. ETW used: IndirectDisplays-ClassExtension-Events, TerminalServices-*,
DxgKrnl (`src/provider/ts_trace.ps1`); termsrv/lsm/IndirectKmd public PDBs have no WPP.

**Earlier attempt (layout set at adapter init):** `IddCxAdapterDisplayConfigUpdate` called from
`EvtIddCxAdapterInitFinished` is accepted, then dxgkrnl captures a live dump
(LiveKernelEvent 0x193) and termsrv disconnects the session (reason 17). Called later (on
a thread, 3 s after), the kernel refuses `SET_DISPLAY_CONFIGURATION` (0xC0000001) and the
session stays up without a picture. Without the call the session runs but no swap chain is
ever assigned. Next: trace RdpIdd during a real RDP connection (its TMF from the public
`RdpIdd.pdb`) to see when and how it sets its layout, and/or kernel traces (dxgkrnl).

## Lessons (each cost an iteration)

- **Windows 10 (19041/19045), found 2026-12-11 with KDNET on a Win10 Pro VM:**
  - No `wudfrd.inf` on Windows 10: `Include = wudfrd.inf` leaves the device without a function
    driver (0xe0000219). The INF names `AddService = WUDFRd` itself, as Windows 10's rdpidd.inf does.
  - dxgkrnl `DpiFdoValidateKmdAndPnpVersionMatch` refuses to start the adapter ("A mismatch
    between the PNP/INF version and the KMD file version ... will fail to start", DbgPrint)
    unless the PnP DriverVer equals IndirectKmd.sys's file version or both majors are below 21
    (`IsKnownMismatchedVersionedDriver`). IddCx then never calls EvtIddCxAdapterInitFinished,
    IndirectKmd never enables `GUID_INDIRECT_DISPLAY_DEVICE_ARRIVAL`, termsrv (which waits for
    that interface on Windows 10) never calls OnDriverLoad, and drops the session after 60 s
    (PreDisconnect reason 15). The WDK's default stamp is the build's time of day, so builds
    from 21:00 on failed. The project now stamps `10.0.<day>.<minute>`. Windows 11 skips the check.
  - termsrv only starts third-party listeners on Enterprise editions of Windows 10 (setup.py
    `ensure_listener`, TermService `fForceRDVHLicensing`).

- INF: `UmdfExtensions = IddCx0102` whatever IddCx version the driver uses: only
  `Wdf\UMDF\IddCx\Versions\1\2 = IddCx0102` is registered; `IddCx0104` fails the bind with
  0xD000000D before DriverEntry. Models section decorated `NT$ARCH$.10.0...17134`.
- Build: `IndirectDisplayDriver=true`, defines `IDDCX_VERSION_MAJOR/MINOR` and
  `IDDCX_MINIMUM_VERSION_REQUIRED`, link `iddcxstub.lib`.
- Remote drivers must set `IDDCX_ADAPTER_FLAGS_USE_SMALLEST_MODE` (with
  `REMOTE_SESSION_DRIVER`); transmission type must be a real enum value
  (`WIRED_OTHER` works); monitor type `INDIRECT_VIRTUAL` is rejected (`INDIRECT_WIRED`
  works); monitor modes need `vSyncFreqDivider = 0`, target modes 1.
- Research knobs: `HKLM\SOFTWARE\Multiseat\SeatDisplay` (Flags, TransmissionType,
  MaxMonitors, MonitorType, ModeCount, SkipConfigUpdate, ConfigWidth/Height,
  ConfigDelayMs); `src/provider/display_try.ps1` / `display_trace.ps1` set them.
