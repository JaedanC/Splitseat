# Spike: extra sessions through a Remote Desktop protocol provider

Plan step 3 / design "Session creation": can client Windows run a second
interactive session next to the console without patching termsrv.dll?

## Approach

termsrv loads **protocol providers** as in-proc COM servers, named by a
WinStation's `LoadableProtocol_Object` (documented API, `wtsprotocol.h`:
`IWRdsProtocolManager` / `Listener` / `Connection`). On Windows 11 Pro, RDP
itself is one: `RDP-Tcp` loads `UMRDPProtocolManager` from `rdpcorets.dll`.
`MultiseatProtocol.dll` is a minimal provider that logs every call and
QueryInterface termsrv makes and raises a connection on demand. ASTER's extra
workplaces show up as WinStations named "Multiseat"; this is the likely mechanism.

```powershell
# in the VM, elevated (vm.ps1 run '...')
.\spikes\protocol\spike.ps1 install build\debug\bin\MultiseatProtocol.dll
.\spikes\protocol\spike.ps1 setcred seat2     # at the VM console: optional auto-logon
.\spikes\protocol\spike.ps1 connect           # raise a connection -> a new session
.\spikes\protocol\spike.ps1 state             # sessions + log tail
.\spikes\protocol\spike.ps1 disconnect | uninstall
```

Log: `C:\ProgramData\Multiseat\logs\protocol.log`. Requires
`fDenyTSConnections = 0` (otherwise termsrv creates listeners but never calls
`StartListen`); that also enables RDP-Tcp, so the VM only.

## Findings (Windows 11 Pro 26100/26300, VM)

1. **termsrv loads a third-party provider on Pro** and creates a "multiseat"
   listener (visible in `qwinsta`). No patching.
2. **A second session is created while the console stays Active.** On
   `OnConnected` + `OnReady` termsrv runs AcceptConnection, GetClientData,
   GetClientMonitorData, licensing, NotifySessionId (**session 2**),
   GetInputHandles, display setup, ConnectNotify. Session 2 runs csrss,
   winlogon, dwm, fontdrvhost and LogonUI; session 1 (MultiseatAdmin, console)
   is untouched.
3. **Licensing is not a gate on Pro.** termsrv sends one licence message
   (`ff 03 10 00 | 07 00 00 00 | 02 00 00 00`: ERROR_ALERT, STATUS_VALID_CLIENT,
   no transition) and `ProtocolComplete(1)`. No CALs, no client licence asked.
4. **Display is per session through an indirect display driver.** termsrv
   QIs the connection for `IWRdsWddmIddProps` / `IWRdsWddmIddProps1`, calls
   `EnableWddmIdd(1)` and `GetHardwareId`, then creates
   `SWD\RemoteDisplayEnum\<hardware id>&SessionId_0002` and reports it in
   `OnDriverLoad`. With RdpIdd's id (`RdpIdd_IndirectDisplay`) the session
   comes up. **This is where Multiseat's own IddCx seat display driver plugs
   in**: our hardware id, our driver, frames to our compositor.
5. Without a sign-in, the session is logged off after ~30 s at the logon
   screen (LSM event 40, reason 12). Expected for an idle remote logon screen.
7. **Auto-logon works** through `GetClientData.fInheritAutoLogon` +
   `GetUserCredentials` (credentials from `spike.ps1 setcred`, DPAPI). It is a
   RemoteInteractive logon (type 10), so the seat account needs
   SeRemoteInteractiveLogonRight (Remote Desktop Users here), and the listener
   security descriptor needs explicit WinStation rights (`0xF03FF`; generic-all
   gives "The requested session access is denied").
8. **The client one-active-user limit is enforced only at sign-in.** The new
   session's LogonUI asks "Another user is signed in. If you continue, they'll
   be disconnected. Do you want to sign in anyway?". Yes (pressed via UI
   Automation from SYSTEM, `session_shot.ps1 -Click Yes`) signs seat2 in to
   session 2 (full Explorer desktop, `LogonNotify`) and disconnects the console
   user's session 1. **`tscon 1 /dest:console` then puts session 1 back, and
   both stay Active** (console + `multiseat#0`), checked for several minutes.
   No termsrv patching; the sequence needs a clean replacement for the prompt.
9. **Input does not reach the provider session yet.** SendInput from a
   process in session 2 (focused window of its own) delivers nothing, while
   the same test on the console works (`session_input.ps1`). Our provider
   returns no `GetInputHandles`; the session's raw input thread apparently
   needs those handles as its input source.
10. Pitfalls hit: an empty listener security descriptor fails `OnConnected`
   with ERROR_UNKNOWN_REVISION (0x80070519); `ProtocolName` is 8 chars max
   (overflowing it crashed termsrv's svchost); termsrv reloads a registered
   provider immediately on restart (stop, copy, start).

Optional interfaces termsrv asked for and we decline: two private IIDs
(`{753E526F-...}`, `{E32B099D-...}`), `IWRdsEnhancedFastReconnectArbitrator`;
properties `PROPERTY_TYPE_GET_FAST_RECONNECT` and three private ones.

## Open questions (next experiments)

- **Input handles.** What does RDP return from `GetInputHandles`? Plan: a shim
  provider that wraps `UMRDPProtocolManager` (rdpcorets), forwards every call
  and logs the handles' object names during a real RDP connection from the
  host. Hypothesis: kbdclass/mouclass-style handles (termdd channels behind
  `ROOT\RDP_KBD` / `ROOT\RDP_MOU`). If win32k simply reads
  KEYBOARD/MOUSE_INPUT_DATA from them, a seat's own virtual keyboard/mouse
  could feed its session directly.
- **The sign-in prompt.** Find a supported way to avoid it (arbitration
  callbacks, the private QueryProperty GUIDs, logon order) rather than
  pressing Yes and re-attaching the console.
- Several sessions at once (seats 2-4); what WTS APIs and apps see
  (`SM_REMOTESESSION` is likely true: games may behave differently).
- Our own IddCx driver in place of RdpIdd (pixels from session 2 come back
  black through GDI capture; display is the next half).

Helpers (VM, run as SYSTEM via scheduled tasks): `session_shot.ps1` (UI tree /
capture of another session's desktop, optional `-Click`), `session_input.ps1`
(injection probe).
