# Splitseat

One Windows PC running up to four independent seats, each one a real Windows
logon session with its own pinned devices, LAN IP, named-object namespace,
CPU and GPU share. The full design is in
[`Splitseat Desktop Virtualisation — Design Notes.md`](./Multiseat%20Desktop%20Virtualisation%20—%20Design%20Notes.md).

## Layout

| Path | What | Status |
| --- | --- | --- |
| `frontend/` | `MultiseatFrontend.exe`: Dear ImGui config/debug UI, a client of the service | first pass done |
| `service/` | `MultiseatService.exe`: session-0 service, owns the pipe and the active config | IPC + config + agent relay ([README](service/README.md)) |
| `agent/` | `MultiseatAgent.exe`: per-seat ground-truth probe | reporting ([README](agent/README.md)) |
| `shared/` | `multiseat_core`: protocol, wire encoding, pipe channel, config model, logging | in use |
| `probes/` | `multiseat_probes`: device tree, sessions, network, monitors, named objects | in use |
| `drivers/` | Input filter, access filter, WFP callout, virtual devices | not started: needs WDK + test VM |
| `third_party/imgui` | Dear ImGui, `docking` branch (git submodule) | — |
| `tools/` | Dev helpers (`screenshot.ps1` captures the frontend window even when covered) | — |

## How the pieces talk

```
 MultiseatFrontend ──┐                       ┌── MultiseatAgent (Seat 1 session)
   (any session)     ├── \\.\pipe\multiseat ──┤
 MultiseatService ◄──┘   .service            └── MultiseatAgent (Seat 2 session)
   (session 0)  owns the active config, relays agents' ground truth to frontends
       │
       └── later: IOCTLs to the drivers (routing, access, WFP), session creation
```

The frontend edits a config document (`.mscfg`); **Service > Apply** makes it
the service's active config. Agents report what their seat can reach;
**Assigned vs Seen** compares that against the routing table.

## Running the stack in development

No install needed. From the build output folder:

```powershell
MultiseatService.exe --console   # or Frontend: Service > Start dev service
MultiseatAgent.exe               # one per session; or Frontend: Service > Start agent in this session
MultiseatFrontend.exe
MultiseatService.exe --status    # check what is connected
```

For a single-PC test, the agent in your own session stands in for one seat
(choose which under Sessions > Seat agents).

**Real seats on a PC:** `python setup.py install` builds and installs (and later updates or fully uninstalls) the service,
drivers and seat session provider, journalling every change; see
[tools/SETUP.md](tools/SETUP.md).

## Building

Requirements: Visual Studio 2022 or 2026 with the **Desktop development with C++**
workload. CMake and Ninja come with VS, so you don't need separate installs.

Python 3 runs the build and setup scripts.

```powershell
git clone --recursive <repo>      # or: git submodule update --init --recursive
python build.py                   # everything: release programs + drivers -> build\package
python build.py --debug --run     # debug programs -> build\debug\bin, then start the frontend
python build.py --sln             # Visual Studio solution: build\vs\Multiseat.slnx (Debug + Release), opens VS
python setup.py install           # build what changed, then install/update this PC (tools/SETUP.md)
```

`build.py` finds VS with vswhere, loads the x64 developer environment, runs the
CMake preset, and copies `compile_commands.json` to the repo root for clangd.
In the solution, `multiseat_frontend` is the startup project (F5) and runs from
its output folder. Both configurations write full PDBs next to the exe
(`build\vs\bin\<Config>\`). To share a crash or assertion, send the call stack
along with the matching `.exe` + `.pdb` (or a dump taken from the debugger:
Debug > Save Dump As). `build\` is generated and git-ignored, so regenerate
with `--sln` rather than committing it.

Driver work (milestone 2 onward) also needs the **Windows Driver Kit** matching
the installed SDK (10.0.26100), plus a test-signing VM with a kernel debugger.

## Frontend

Every view runs on real local data. The service and seat agents don't exist
yet, so the frontend runs the probes itself.

- **Device Tree**: two views of the live device tree.
  - *Physical devices* (default): one row per thing you can unplug, named by
    its USB product string, with what it provides (keyboard, mouse, audio...),
    its seat and its port. Hubs nest under controllers. `*` marks devices with
    no serial number: those are identified by their port. Bluetooth, onboard
    audio and displays have their own section; software devices (virtual
    audio cables, synthetic gamepads) are in a collapsed section.
  - *Full PnP tree*: the raw SetupDi tree for debugging.

  Drag a device or a whole hub onto a seat, or right-click it. Everything
  plugged into an assigned hub inherits its seat (shown as "via hub").
  The tree refreshes by itself when devices are plugged in or removed.
- **Seats**: per-seat cards for account/session, network, CPU affinity and
  assigned devices. The **Desktop** is this PC's own desktop (whoever is signed in here, with
  this window); **Seat 1-3** pick a Windows account (or create one) and store its password so
  Splitseat can sign them in. While Splitseat is on, **Ctrl+Alt+PageUp** hides or shows the seat
  screens (hidden: every keyboard and mouse types into the Desktop) and **Ctrl+Alt+PageDown**
  moves this PC's keyboard and mouse to the next signed-in seat and back; both can be changed
  (Seats > Shortcuts). **Pair device** assigns the next device you press a key or
  click on (Raw Input with `RIDEV_INPUTSINK`), climbing from the HID interface
  up to the physical USB device.
- **Device Inspector**: properties, sharing mode, and the follow-device vs.
  follow-port setting.
- **Assigned vs Seen**: routing table vs. what reaches the seat. This
  session's raw input stands in for one seat's agent; leaks show in red.
- **Input Monitor**: live raw-input stream per physical device.
- **Sessions**: WTS sessions (the future seats).
- **Global Objects**: `\BaseNamedObjects` vs. this session's namespace
  (NtQueryDirectoryObject). Names that exist in both are highlighted.
- **Network**: virtual switch status, seat → network plan with clash
  warnings, adapters, listening sockets with owning session.
- **Compositor Preview**: layout mock-up (windowed, split 2/4, KVM) until IddCx
  lands.
- **Virtual Input**: create and drive virtual keyboards and mice through the
  `drivers/vinput` driver (test machines; run the frontend elevated). See
  [drivers/README.md](drivers/README.md).

### Identifying speakers and monitors

- **Speakers**: select an audio device (or right-click it in the tree) and
  choose **Play test sound**. A short three-note chime plays on that output
  only (WASAPI, shared mode), so you can hear which physical speaker it is.
  Devices with several outputs list one button per output.
- **Monitors**: **Identify monitors** (Device Tree toolbar or View menu) shows
  a large number on each monitor for a few seconds, with the monitor's name,
  resolution, GPU and the seat it belongs to (tinted in the seat colour). The
  number matches Windows' Settings > Display and the tree's Port column
  ("Display 2"). A single monitor can be flashed from its Inspector or
  right-click menu.

The Network tab links to **Network Connections** (Control Panel > Network and
Internet > Network Connections), plus **Turn Windows features on or off** or
**Hyper-V Manager** depending on whether Hyper-V is enabled.

### Sharing modes

A device is **owned** by one seat. Its sharing mode decides whether it also
feeds other seats. Set it in the Device Inspector; only modes that fit the
device are offered. A hub's mode applies to everything plugged into it.

| Mode | Devices | What it does |
| --- | --- | --- |
| Exclusive | any | Only the owner sees it, through a virtual device, so it can be moved between seats without games seeing an unplug. |
| Broadcast | keyboard, mouse, gamepad | Input goes to the owner and every shared seat at the same time. |
| KVM | input, monitor | One seat at a time; a hotkey switches which. |
| Split keys | keyboard | Key subsets go to different seats (e.g. WASD vs arrows). |
| Split-screen | monitor | The compositor tiles the seats onto one monitor. |
| Mix | speakers / headset | The seats' audio is mixed into one device, with per-seat volume and panning. |
| Fan-out | microphone | One capture is copied to each seat's virtual mic. |
| Passthrough | input, audio, USB | The owner gets the real device; other seats are blocked. For force feedback, vendor tools and anti-cheat. Moving it looks like an unplug. |

Seat cards list **Owned devices** (with their mode and the other seats they
feed) and **Shared with this seat** (devices owned elsewhere). Its `x` stops
sharing with that seat only. The tree's Seat column shows the owner badge plus
a coloured chip for each extra seat.

### Seat networking

Each seat picks one of:

- **Shared**: the PC's normal address. Servers on the same port clash between seats.
- **DHCP**: the seat gets its own virtual NIC with its own MAC, so the router
  gives it its own lease. This needs a Hyper-V external virtual switch with a
  host vNIC per seat, so the **Hyper-V role must be enabled** (Windows Pro,
  Enterprise or Education). WSL2/Docker's Virtual Machine Platform is not
  enough. It also needs **wired Ethernet**: a Wi-Fi client can only use its own
  MAC, so most routers won't hand out separate leases over Wi-Fi. The Network
  tab shows the setup commands.
- **Static**: one of the addresses already configured on the PC. No virtual
  switch needed: add extra IPs to one adapter and pick one per seat.

### Config files

**File > Save / Save as / Open** (Ctrl+S, Ctrl+Shift+S, Ctrl+O) store seats,
assignments and device policies in a `.mscfg` text file. The default location
is `%ProgramData%\Multiseat\multiseat.mscfg` (the service will own it later).
With **Auto-load last config on startup** on (the default), the last file is
reopened on launch. The title bar shows `*` when there are unsaved changes, and
closing asks before discarding them.

Each assigned device is saved with its name, last port location and model
(VID/PID), so devices that are unplugged when a config loads are handled
safely:

- **Not connected**: the assignment is kept and becomes active again as soon as
  the device is plugged back in. These are listed on load and at the top of the
  Device Tree, with **Forget** to drop them.
- **Relink**: if a device that looks like the same one is connected (same model
  on another port, or a new instance ID in the same port), you get a **Relink**
  button to move the assignment to it.
- **Follow port** devices are re-matched automatically: whatever is now in that
  port gets the seat, and the load summary says so.
