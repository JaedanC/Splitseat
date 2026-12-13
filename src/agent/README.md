# src/agent/ — MultiseatAgent

Runs inside one seat's Windows session and measures what that seat can
actually reach, then reports it to the service, which relays it to the
frontend's **Assigned vs Seen** view. One agent per session: a `Local\`
mutex (session-private by design) prevents duplicates.

```powershell
MultiseatAgent.exe          # connect to the service; check every 2 s, report on change (15 s heartbeat)
MultiseatAgent.exe --once   # print one measurement and exit
```

## Ground truth measured

| What | How | Why it matters |
| --- | --- | --- |
| Raw Input devices | `GetRawInputDeviceList` | What games using Raw Input see |
| HID interfaces, openable or refused | SetupDi + `CreateFile` with zero access | Exactly what the device-access filter will block for other seats |
| XInput slots | `XInputGetState` 0–3 | XInput is not session-aware |
| Audio endpoints | MMDevice API, render and capture | Which speakers/mics the seat can use |
| Displays | DXGI adapters and outputs | Which outputs the seat renders to |
| Listening sockets | TCP/UDP tables filtered to this session | Per-seat IP binding checks |

Logs go to `%ProgramData%\Multiseat\logs\agent-session<N>.log`.

## Still to come

- Start automatically in each seat session (seat logon), hidden.
- Named-object probe of the session namespace, and opt-in game hooks
  (`Global\` renaming, DXGI adapter order) from milestone 10.
