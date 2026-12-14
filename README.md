# Splitseat

One Windows PC, several players: up to eight independent seats (the Desktop and seven more), each one a real
Windows logon session with its own keyboard, mouse, controllers, screen, sound
and Steam, shown on the PC's monitors. The full design is in
[docs/design-notes.md](docs/design-notes.md).

(The programs, the service and the drivers keep their original "Multiseat"
names, so installed PCs update in place; Splitseat is what people see.)

## Layout

```
README.md
docs/            design notes, SETUP.md (installing on a real PC)
src/
  app/           the Splitseat app (MultiseatFrontend.exe)
  service/       MultiseatService.exe
  agent/         MultiseatAgent.exe
  compositor/    MultiseatCompositor.exe
  provider/      MultiseatProtocol.dll, the seat session provider (+ its research scripts)
  drivers/       input filter, access filter, virtual keyboards/mice, seat display
  shared/        multiseat_core (protocol, pipe, config, logging) and probes/ (device tree, sessions, ...)
  tools/         command-line tools for the drivers and a test frame source (development)
scripts/         build.py, setup.py, vm.py (test VM), dist/ (what the zip adds), make_icon.py
third_party/     Dear ImGui, docking branch (git submodule)
build/           generated, git-ignored: release/bin (every program), package/ (what setup.py installs), the zips
```

## The programs, and why each is its own

The rule behind the split: a process boundary wherever Windows draws one (session 0 against a
user's session, a DLL that Remote Desktop Services loads, a process inside each seat), and a
crash in the drawing code or the UI must never leave the keyboards routed away. People only ever
start the app; Windows starts the service, and the service and the app start the rest.

| Program | Who starts it | Why it is separate |
| --- | --- | --- |
| `MultiseatFrontend.exe` | you | The app. Closing it turns seats off, so nothing stays on without a window to stop it. |
| `MultiseatService.exe` | Windows | Runs as SYSTEM in session 0: only it may talk to the drivers, keep seat passwords and sign seats in. |
| `MultiseatCompositor.exe` | the app | Draws each seat's screen on the monitors, so a GPU or driver hiccup cannot freeze the app. |
| `MultiseatAgent.exe` | the service | Runs inside each seat's session and reports what that seat really sees (only answerable from inside). |
| `MultiseatProtocol.dll` | Remote Desktop Services | Creates the seat sessions; Windows requires a COM DLL there. |
| `MultiseatAccessCtl.exe`, `MultiseatInputCtl.exe`, `MultiseatVInputCtl.exe` | developers | One driver each from the command line, for debugging and the VM tests. |
| `MultiseatTestSource.exe` | developers | Publishes fake seat screens, to test the compositor without seat sessions. |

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
the service's active config. Agents report what their seat can reach (Advanced >
Sessions).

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

**Real seats on a PC:** `python scripts/setup.py install` builds and installs (and later updates or fully uninstalls) the service,
drivers and seat session provider, journalling every change; see
[docs/SETUP.md](docs/SETUP.md).

## Building

Requirements: Visual Studio 2022 or 2026 with the **Desktop development with C++**
workload. CMake and Ninja come with VS, so you don't need separate installs.

Python 3 runs the build and setup scripts.

```powershell
git clone --recursive <repo>      # or: git submodule update --init --recursive
python scripts/build.py                   # everything: release programs + drivers -> build\package
python scripts/build.py --debug --run     # debug programs -> build\debug\bin, then start the frontend
python scripts/build.py --sln             # Visual Studio solution: build\vs\Multiseat.slnx (Debug + Release), opens VS
python scripts/setup.py install           # build what changed, then install/update this PC (docs/SETUP.md)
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
    its seat and its port, a green dot while it is in use, and a tag (recognised
    by its serial number) or plug icon (recognised by its USB port). Hubs nest
    under controllers. Bluetooth, onboard
    audio and displays have their own section; software devices (virtual
    audio cables, synthetic gamepads) are in a collapsed section.
  - *Full PnP tree*: the raw SetupDi tree for debugging.

  Drag a device or a whole hub onto a seat in **Drop onto a seat**, or
  right-click it. Everything plugged into an assigned hub inherits its seat
  (shown as "via hub").
  The tree refreshes by itself when devices are plugged in or removed.
- **Room** (the main page): a column per seat holding its devices' tiles, its account,
  sound, network and CPU cores, and a **Not assigned** tray. Drag a tile onto a seat to give it
  that seat, or into the tray to free it. A tile's border is its seat's colour; a green dot shows
  it is in use; small icons show how it is recognised (tag: serial number, plug: USB port) and how
  it is shared; **+** opens its parts (a sound device's outputs and microphone, a hub's devices),
  each of which can be dragged to a seat of its own (the + gets a dot in that seat's colour).
  Click a tile to see it work in the **Device** panel beside: the keys held on a keyboard, a
  mouse's path (zoomed to fit) and its five buttons and wheel, a controller's sticks, triggers,
  bumpers and buttons, each sound output's and
  microphone's level (with a test sound), plus its seat, how it is recognised and how it is
  shared. A keyboard or mouse routed to a seat while Splitseat is on does not reach the app, so
  its live view is empty then. Under its devices, each seat has a row for where its sound plays
  (an output of the sound devices given to it), its network address and its CPU cores. The seats
  stepper (top bar, next to Start) sets how many seats there are (up to
  7 besides the Desktop); the gear by the screens picture opens the Screens page; drag a seat's
  name onto a monitor in the picture to show it there. The **Desktop** is this PC's own desktop (whoever is signed in here, with
  this window); **Seat 1-7** pick a Windows account (or create one) and store its password so
  Splitseat can sign them in. While Splitseat is on, **Ctrl+Alt+PageUp** hides or shows the seat
  screens (hidden: every keyboard and mouse types into the Desktop) and **Ctrl+Alt+PageDown**
  moves this PC's keyboard and mouse to the next signed-in seat and back; both can be changed
  (Options > Shortcuts; the top bar's large buttons show both, and click through them too). **Pair device** assigns the next device you press a key or
  click on (Raw Input with `RIDEV_INPUTSINK`), climbing from the HID interface
  up to the physical USB device.
- **Device Inspector** (Advanced): the Device panel with every property.
- **Drop onto a seat** (Advanced): a drop target per seat for rows dragged from the device tree.
- **Input Monitor**: live raw-input stream per physical device.
- **Sessions**: WTS sessions (the future seats).
- **Global Objects**: `\BaseNamedObjects` vs. this session's namespace
  (NtQueryDirectoryObject). Names that exist in both are highlighted.
- **Network**: each seat's own address with its live state, the virtual
  switch, adapters, listening sockets with the seat that owns them.
- **Compositor Preview**: layout mock-up (windowed, split 2/4, KVM) until IddCx
  lands.
- **Virtual Input**: create and drive virtual keyboards and mice through the
  `src/drivers/vinput` driver (test machines; run the frontend elevated). See
  [src/drivers/README.md](src/drivers/README.md).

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

The Network page links to **Network Connections** (Control Panel > Network and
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

A shared device's tile shows the sharing mode's icon and a coloured bar for each other seat it
feeds; those seats' columns list it too. The tree's Seat column shows the owner badge plus a
coloured chip for each extra seat.

### Seat networking

A seat can have an IP address of its own on your network, so games and the
router see it as a PC of its own, and servers in two seats can use the same
port. It works like ForceBindIP, but nothing is injected into games: the
`MultiseatNet` driver (a Windows Filtering Platform callout) moves the sockets
of the seat's Windows account onto its address while Splitseat is on. Choose it
on the seat card or the **Network** page:

- **Shared: this PC's address**: as without Splitseat. Servers on the same port
  clash between seats.
- **Own address on this PC**: an address the PC has, or **New address...**: an
  address of your choice on one of its adapters. Splitseat adds it while it is
  on and removes it when it is off, as a "skip as source" address, so the PC's
  own traffic keeps its usual address. On a DHCP adapter it first switches on
  Windows' DHCP/static coexistence (Windows 10 2004 or later). The dialog
  suggests a free-looking address and can ask the network whether a device
  already uses it. Pick one outside the router's DHCP range.
- **Own virtual adapter**: the seat gets a virtual NIC with its own MAC, so the
  router gives it its own lease. This needs a Hyper-V external virtual switch
  with a host vNIC per seat, so the **Hyper-V role must be enabled** (Windows
  Pro, Enterprise or Education). WSL2/Docker's Virtual Machine Platform is not
  enough. It also needs **wired Ethernet**: a Wi-Fi client can only use its own
  MAC, so most routers won't hand out separate leases over Wi-Fi. The Network
  page shows the setup commands.

The Desktop's address applies to whoever is signed in at the PC. What to expect:

- `localhost` in a seat reaches that seat's own servers: the driver remembers
  the ports it moved a seat's servers onto and sends the seat's connections to
  127.0.0.1 on those ports to the seat's address. Other loopback services
  (Steam's, local tools) are left alone. To join another seat's server, use
  that seat's address.
- Exception: UDP sent with `sendto` to 127.0.0.1 (no `connect` first) fails in
  Windows before the driver sees it, because a seat's UDP sockets sit on the
  seat's address. If a game cannot join its own seat's server through
  localhost, use the seat's address.
- A seat can join another seat's server on this PC. Over TCP that server may
  see this PC's own address for it, because the connection stays inside
  Windows and its source cannot be changed. UDP shows the seat's address.
- Addresses in other networks (ZeroTier, Hamachi, Radmin VPN) are left alone.
- IPv6 keeps the PC's IPv6 address. **Dual-stack servers too** (Network page)
  also moves servers that listen on IPv6 and IPv4 at once (Java, so Minecraft;
  .NET DualMode; Godot). It is off by default, because a program that opens an
  IPv6-only socket cannot start with it on.
- The Network page's **Listening sockets** show which address each seat's
  servers are on. `MultiseatService --drivers` prints each seat's address and
  how many connections were moved.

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
