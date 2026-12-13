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
workplaces show up as WinStations named "Splitseat"; this is the likely mechanism.

```powershell
# in the VM, elevated (python scripts/vm.py run "...")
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
   comes up. **This is where Splitseat's own IddCx seat display driver plugs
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
9. SendInput from inside a provider session delivers nothing while the
   provider returns no `GetInputHandles`: the session has no input source.
11. **What RDP does (RDP shim, `spike.ps1 shim-install`):** `GetInputHandles`
    returns read handles (`FILE_GENERIC_READ`) on per-session devices that
    UMBus/terminpt creates: `TERMINPUT_BUS\UMB\...&SESSION<N>KEYBOARD0`
    (class Keyboard, so kbdclass sits on top) and `...MOUSE0`, each carrying
    **`DEVPKEY_Device_SessionId = N`**. RDP's `Listener::GetSettings` returns
    E_NOTIMPL (termsrv then uses the registry's security);
    `SessionArbitrationEnumeration` returns E_NOTIMPL (termsrv arbitrates).
12. **Seat input works the same way with Splitseat's own devices.** Recipe:
    - win32k scopes keyboards/mice by `DEVPKEY_Device_SessionId`: the console
      stops opening a device tagged for another session. The property is
      volatile (reset when a device starts; keyboards cannot be disabled), so
      the **access filter** sets it on the PDO in AddDevice from a tag table
      (`IOCTL_MSAC_SET_SESSION_TAG`, `MultiseatAccessCtl session`), and the
      device is recreated after tagging.
    - kbdclass/mouclass refuse user-mode readers, even SYSTEM. The access
      filter's `IOCTL_MSAC_OPEN_DEVICE` (`MultiseatAccessCtl open-for <pid>`)
      opens one of *its* stacks from kernel mode in the caller's context;
      the handle is duplicated into termsrv's svchost.
    - `NotifySessionId(N)` arrives before `GetInputHandles`: the provider asks
      for seat input for session N (spike: `input_helper.ps1`, a SYSTEM
      script answering through a file; product: the service over the pipe),
      waits about 3 s while the devices are tagged, recreated and opened, then
      returns the handles once.
    - Policy flag `MSAC_POLICY_INCLUDE_KERNEL` (bit 63 of AllowedSessions)
      makes the filter check kernel-mode opens too, so the console's win32k
      (csrss) cannot claim a seat device (set by the policy engine).
    Result (session 10, seat2): text typed on KBD92 arrives in a focused
    window in session 10, MOU92 moves session 10's cursor, its
    GetLastInputInfo advances; the console sees none of it.
14. **The service now does the helper's job** (`SeatInputRequest` over the
    pipe, set `SpikeSeat` = seat number on the WinStation key; see
    src/service/README.md). Lessons on the way: the engine's pass blocked on WTS
    APIs while termsrv waited on the provider (so the work runs on the pipe
    thread); a removed stack lingers in the filter while handles are open, so
    `IOCTL_MSAC_OPEN_DEVICE` skips removed stacks and the service waits for
    the old devnodes before reopening; a device tagged for a session that is
    gone cannot be opened, and tagged devices are invisible to other
    sessions' enumeration (SetupAPI from session 1 does not see a seat 2
    device). Verified end to end: KBD02 (assigned to seat 2) -> input filter
    redirect -> KBD92 -> seat 2's session; MOU92 moves its cursor; the console
    sees neither.
13. Pitfall: on the **reconnect** path (termsrv moving a user's disconnected
    session to a new connection) termsrv's svchost crashed with
    STATUS_INVALID_HANDLE (strict handle checking) after our handles were
    handed over: a handle was closed twice. New sessions are fine; reconnect
    needs care (fresh handles per connection; never reuse values).
10. Pitfalls hit: an empty listener security descriptor fails `OnConnected`
   with ERROR_UNKNOWN_REVISION (0x80070519); `ProtocolName` is 8 chars max
   (overflowing it crashed termsrv's svchost); termsrv reloads a registered
   provider immediately on restart (stop, copy, start).

Optional interfaces termsrv asked for and we decline: two private IIDs
(`{753E526F-...}`, `{E32B099D-...}`), `IWRdsEnhancedFastReconnectArbitrator`;
properties `PROPERTY_TYPE_GET_FAST_RECONNECT` and three private ones.

## Open questions (next experiments)

- Reconnect path (13) with service-prepared input.
- **The sign-in prompt.** Find a supported way to avoid it (arbitration
  callbacks, the private QueryProperty GUIDs, logon order) rather than
  pressing Yes and re-attaching the console.
- Several sessions at once (seats 2-4); what WTS APIs and apps see
  (`SM_REMOTESESSION` is likely true: games may behave differently).
- Our own IddCx driver in place of RdpIdd (pixels from session 2 come back
  black through GDI capture; display is the next half).

Helpers (VM, run as SYSTEM via scheduled tasks): `input_helper.ps1` (tags and
brokers seat input per session), `broker.ps1`, `open_test.ps1`, `handle_dump.ps1`,
`device_sds.ps1` / `device_session.ps1` (device properties), `session_shot.ps1` (UI tree /
capture of another session's desktop, optional `-Click`), `session_input.ps1`
(injection probe).

## Service-started seat sessions

The provider now keeps a control connection to MultiseatService and raises a
connection whenever the service sends `StartSeatSession` (seat, account and
password from the service's LSA store; see src/service/README.md). Findings:

- LogonUI routes the client-Windows question through
  `IWRdsProtocolLogonErrorRedirector::RedirectMessage` ('Another user is signed
  in…', MB_YESNO | MB_DEFBUTTON2). There is no "Yes" answer: `HANDLED_DONT_SHOW`
  moves on to the console user's consent ("Please wait for … to respond"),
  then the attempt is dropped. The provider logs these messages and leaves
  them to LogonUI.
- Disconnecting the console session before the seat signs in avoids the
  question and the consent entirely; `WTSConnectSession` puts it back once
  the seat signed in. About 2.3 s end to end, no prompts.
- `import_cred.ps1` moves a password stored with `spike.ps1 setcred` into the
  service's store without displaying it.
