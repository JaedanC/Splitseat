# src/service/ — MultiseatService

Session-0 service that owns routing policy. The frontend and seat agents are
its clients over `\\.\pipe\multiseat.service` (protocol in
`src/shared/include/multiseat/protocol.h`).

## Running

```powershell
MultiseatService.exe --console    # development: the real service logic in a console, no install
MultiseatService.exe --status     # what is running: config revision, frontends, agents
MultiseatService.exe --get        # print the active config
MultiseatService.exe --drivers    # what the policy engine pushed to the drivers, with live counters
MultiseatService.exe --set-password N  # store seat N's account password (elevated, prompted)
MultiseatService.exe --start-seat N    # start seat N's session now (elevated; normally automatic)
MultiseatService.exe --apply F    # make config file F active (validated first)
MultiseatService.exe --install    # register + start as an auto-start Windows service (elevated)
MultiseatService.exe --uninstall  # stop + remove it (elevated)
```

Only one instance can own the pipe, so `--console` refuses to start while the
installed service runs (and vice versa). In Visual Studio the project debugs
with `--console`.

## What it does today

- Loads/saves the **active config** at `%ProgramData%\Multiseat\service.mscfg`.
  `SetConfig` is validated with the same parser the frontend uses, normalised,
  saved atomically, and broadcast to every connected frontend.
- Tracks **clients** with their session and process taken from the pipe
  (`GetNamedPipeClientSessionId`), not from what they claim.
- Relays **agent snapshots** (ground truth per seat) to frontends.
- Logs to `%ProgramData%\Multiseat\logs\service.log` (`service-console.log` in console mode).
- Pipe security: SYSTEM, Administrators and the owner have full access;
  interactive users (every seat) may connect; remote clients are refused.

## Policy engine: config -> drivers

`policy_engine.cpp` re-applies the active config on every change and every
3 seconds (catching hot-plug and logons), pushing only differences:

1. Each enabled seat gets its own **virtual keyboard and mouse** (vinput,
   indices 91-94: seat 1 = `KBD91` / `MOU91`). Disabled seats' are removed.
2. Each **assigned** device's keyboard/mouse collections get an **input route**
   into its seat's virtual keyboard/mouse (Passthrough: no redirect).
3. Assigned devices and seat virtual devices get an **access policy**: openable
   from the seat's session (matched by its account) plus session 0, where
   Windows services run (ShellHWDetection and friends open HID devices). A seat
   nobody is signed in to: no user session.
4. **Fail closed:** Windows delivers keyboard/mouse input to the console session
   only, so a seat that is not on the console has its input dropped rather than
   handed to whoever is. Per-session delivery is the session-creation milestone.
5. A `DriverReport` (routes, policies, live counters, notes) goes to every
   frontend when it changes (frontend: **Drivers** window; CLI: `--drivers`).

Stopping the service clears every route and policy and removes the seat
virtual devices: the drivers return to pass-through.

Shared modes other than Exclusive/Passthrough are reported as "not implemented
yet" and treated as Exclusive. Unassigned devices are left alone. v1 filters
only attach to Splitseat's virtual devices (`VID_1209`).

## Seat input for provider sessions

Seat sessions are created by the Splitseat protocol provider inside termsrv
(`src/provider`). When termsrv tells it the new session's ID
(`NotifySessionId`, before it asks for input handles), the provider sends
`SeatInputRequest {seat, session}` over the pipe (role `Provider`; the pipe
allows NETWORK SERVICE, and the service only answers a client whose process
is termsrv's). `PolicyEngine::PrepareSeatInput`, on the pipe thread (the
engine's own pass calls WTS APIs, which wait for termsrv during a logon):

1. tags the seat's virtual keyboard/mouse collections with the session
   (access filter: `DEVPKEY_Device_SessionId`, set when the stack is added;
   win32k scopes keyboards/mice by it, and other sessions cannot even
   enumerate the device) and recreates them;
2. opens them from kernel mode (`IOCTL_MSAC_OPEN_DEVICE`; kbdclass/mouclass
   accept no user-mode readers) and duplicates the handles into termsrv;
3. replies with the handle values; the provider returns them from
   `GetInputHandles`. The seat's routes then stop failing closed.

Between connections the engine keeps non-console seats' devices tagged 0, so
the console's win32k never claims them; a seat on the console has them
untagged. Verified: input typed on a device assigned to seat 2 arrives in
seat 2's session only, keyboard and mouse.

Known gaps: preparation waits up to 5 s for the old stacks to go; the
reconnect path (termsrv moving an existing session to a new connection) is
untested since the service took over; the sign-in prompt on client Windows.

## Seat sessions

```powershell
MultiseatService.exe --set-password 2   # elevated: store seat 2's account password (prompted, no echo)
MultiseatService.exe --start-seat 2     # elevated: start it now (normally automatic)
```

Passwords are LSA secrets (`L$MultiseatSeat<N>`, SYSTEM only), sent only to
termsrv's provider when a session starts, never logged. The provider keeps a
control connection to the service ("termsrv provider control"); the engine
asks for a session for every enabled seat with an account that nobody is
signed in to (at most once a minute per seat, and right away when a seat
session closes). `Server::StartSeatSession`:

1. **Everyone else disconnected.** Client Windows has one session licence:
   a sign-in while *any* other session is active (the console, or another
   seat) asks "Another user is signed in… sign in anyway?" (termsrv logs
   "No license is available"), and nobody answers it, so the seat never
   signs in. The check is made only at sign-in, so the console session and
   every active seat session are disconnected first (they keep running).
2. `StartSeatSession {seat, user, domain, password}` goes to the provider,
   which raises a connection; termsrv creates the session and signs in
   (input is prepared on the way, see above).
3. On the provider's `SeatSessionEvent` (signed in / connection closed), or
   after 90 s, the console session is reattached (`WTSConnectSession`, as
   `tscon` does) and the seats disconnected for it are put back, one at a
   time (`RestoreSeats`).
4. **Putting a seat back** (also any seat whose session is found
   disconnected; the engine tries every 15 s): a reconnect through LogonUI
   asks the same question, so instead the provider raises a connection
   *without* credentials (`StartSeatSession` with an empty user), and when
   termsrv reports its (LogonUI) session in the seat input request, the
   service moves the seat's session onto it with `WTSConnectSession`. The
   seat display is recreated at the provider's default size; the
   compositor notices frames at another size and sends the seat's monitors
   again.

Verified (Windows 11 VM, 2026-12-11): Desktop + 3 seats, all signed in about
35 s after On, no prompts; each sign-in blanks the seats already up for about
3-5 s. Earlier: seat 2 signed in about 1 s after the service asked; the
console was back about 2.3 s after it was disconnected; seat 2's devices type
and point into its session only; logging seat 2 off brings it back by itself.

Service restarts: stopping the service keeps the seat virtual devices of
running seat sessions (tagged for a live session), so those sessions keep
their keyboard/mouse; on start the engine sees the tags and resumes routing
to them. (Routes are cleared while the service is down, so input from
assigned physical devices pauses for those seconds.)

Known gaps: the console and the seats already signed in blank for a few
seconds whenever a seat signs in (at On, or when a seat's user signs out and
the seat signs in again); a game running in a seat may notice its display
going away and coming back.

## Still to come

- Per-seat displays (milestone 4).
- Filters attaching to real devices (by config, not `VID_1209`), hiding
  devices from other seats' enumeration, sharing modes.
- Change journal and dormant mode for clean disable (milestone 11).
