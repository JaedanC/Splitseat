# service/ — MultiseatService

Session-0 service that owns routing policy. The frontend and seat agents are
its clients over `\\.\pipe\multiseat.service` (protocol in
`shared/include/multiseat/protocol.h`).

## Running

```powershell
MultiseatService.exe --console    # development: the real service logic in a console, no install
MultiseatService.exe --status     # what is running: config revision, frontends, agents
MultiseatService.exe --get        # print the active config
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

## Still to come

- Device database, hot-plug (`CM_Register_Notification`), and pushing routing /
  access policy to the drivers over IOCTLs (marked in `server.cpp`).
- Seat session creation and credential-provider auto-logon (milestone 4).
- Change journal and dormant mode for clean disable (milestone 11).
