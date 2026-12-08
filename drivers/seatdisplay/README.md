# seatdisplay/ — MultiseatSeatDisplay (work in progress)

The display adapter of a seat's session: a UMDF indirect display driver (IddCx 1.4,
remote session driver). termsrv creates
`SWD\RemoteDisplayEnum\MultiseatSeatDisplay&SessionId_N` when the protocol provider
names `MultiseatSeatDisplay` in `IWRdsWddmIddProps::GetHardwareId` (spike knob:
`SpikeIddHardwareId` on the Multiseat WinStation key). The driver gives the session one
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
`IOCTL_MSSD_CONNECT` from `OnDriverLoad` (shared/include/multiseat/seatdisplay_ioctl.h)
and the driver creates the monitor and layout inside it (accepted, "connect -> ok"). The
provider also answers termsrv's private properties like RDP does (`{2918DB60}`,
`{D1A771D3}`, `{EAA68A24}` -> ULONG 0). **Still:** termsrv ends the session about 70 ms after
the layout is set (PreDisconnect reason 17, before any SET_TIMINGS; dxgkrnl shows the
adapter start and a monitor mode set that never completes). Candidates next: the rest of
RdpIdd's sequence (IddCx 1.10 `*2` callbacks: QueryTargetInfo, QueryTargetModes2,
CommitModes2, DisplayConfigUpdate2; caps 0xC0 bits; one target mode), what the four
earlier IOCTLs set up, and termsrv's own trace for reason 17.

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
DxgKrnl (`spikes/protocol/ts_trace.ps1`); termsrv/lsm/IndirectKmd public PDBs have no WPP.

**Earlier attempt (layout set at adapter init):** `IddCxAdapterDisplayConfigUpdate` called from
`EvtIddCxAdapterInitFinished` is accepted, then dxgkrnl captures a live dump
(LiveKernelEvent 0x193) and termsrv disconnects the session (reason 17). Called later (on
a thread, 3 s after), the kernel refuses `SET_DISPLAY_CONFIGURATION` (0xC0000001) and the
session stays up without a picture. Without the call the session runs but no swap chain is
ever assigned. Next: trace RdpIdd during a real RDP connection (its TMF from the public
`RdpIdd.pdb`) to see when and how it sets its layout, and/or kernel traces (dxgkrnl).

## Lessons (each cost an iteration)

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
  ConfigDelayMs); `spikes/protocol/display_try.ps1` / `display_trace.ps1` set them.
