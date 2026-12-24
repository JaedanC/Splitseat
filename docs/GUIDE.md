# Splitseat guide

The details behind the [README](../README.md): every page of the app, sharing modes, seat
networking, config files, and how the programs fit together. Installing: [SETUP.md](SETUP.md).
The full design and the Windows findings behind it: [design-notes.md](design-notes.md).

## The app, page by page

The sidebar has six pages: **Room**, **Screens**, **Network**, **Apps**, **Advanced** and
**About**. The top bar holds the **Start / Stop seats** switch, the seat count, and (while on) the
seat-screens and keyboards-and-mice switches.

- **Device Tree** (Advanced): two views of the live device tree.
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
  32 besides the Desktop); the gear by the screens picture opens the Screens page; drag a seat's
  name onto a monitor in the picture to show it there. The **Desktop** is this PC's own desktop (whoever is signed in here, with
  this window); **Seat 1-32** pick a Windows account (or create one) and store its password so
  Splitseat can sign them in. While Splitseat is on, **Ctrl+Alt+PageUp** hides or shows the seat
  screens (hidden: every keyboard and mouse types into the Desktop) and **Ctrl+Alt+PageDown**
  moves this PC's keyboard and mouse to the next signed-in seat and back; both can be changed
  (Options > Shortcuts; the top bar's large buttons show both, and click through them too). **Pair device** assigns the next device you press a key or
  click on (Raw Input with `RIDEV_INPUTSINK`), climbing from the HID interface
  up to the physical USB device.
- **Device Inspector** (Advanced): the Device panel with every property.
- **Drop onto a seat** (Advanced): a box per seat holding its device tiles, for rows dragged
  from the device tree.
- **Input Monitor** (Advanced): live raw-input stream per physical device.
- **Sessions** (Advanced): the Windows sessions, and what each seat's agent reports.
- **Global Objects** (Advanced): `\BaseNamedObjects` vs. this session's namespace
  (NtQueryDirectoryObject). Names that exist in both are highlighted.
- **Screens**: where each seat's screen goes on the monitors (full screen, split screen, a
  window, KVM groups), its resolution and refresh rate.
- **Network**: a picture of the router, this PC (click it to choose which adapter is "this
  PC's", e.g. Wi-Fi rather than ZeroTier) and every seat with the address the network sees it
  as; a column per seat with **Shared** or **Unique** (Static, Standalone or Virtual), its live
  state and the servers it is listening with; a details panel with what to expect, which to
  choose, the Standalone network settings, the virtual switch, adapters and every listening socket. See [Seat networking](#seat-networking).
- **Apps**: one Steam per seat, and the fix when a Windows service keeps the seats' sound from
  starting (e.g. the NVIDIA App's overlay service), with commands to copy or run.
- **About**: the version, the GitHub page and the build of every installed part (service,
  drivers, DLLs), so a stale install is easy to spot.
- **Virtual Input** (Advanced): create and drive virtual keyboards and mice through the
  `src/drivers/vinput` driver (test machines; run the frontend elevated). See
  [src/drivers/README.md](../src/drivers/README.md).

**Options** menu: shortcuts, the seat sound delay, **Show missing devices when loading a
config**, **Sign seats in together** (every seat signs in during one short disconnect of the
Desktop, instead of one per seat), **Keep seats signed in when stopped** (Stop disconnects the
seat sessions instead of signing them out, so the next Start brings them straight back), and
**Sign seats out now**.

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
feeds other seats. Set it in the device panel (How it is shared): every mode that fits the
device is shown, and the ones not built for it yet are greyed out with the reason in their
tooltip. A hub's mode applies to everything plugged into it.

| Mode | Devices | What it does | Built |
| --- | --- | --- | --- |
| Exclusive | any | Only the owner can use it. Keyboards and mice reach the seat through its virtual keyboard and mouse, so moving them does not look like an unplug. | yes |
| Mix | speakers / headset | Also plays the sound of every seat it also feeds, mixed. Each seat sets its own seat volume and balance under its sound row (right-click or double-click resets them); the device volume below them is Windows' volume for that device, the same for every seat on it. A seat with its own outputs plays there instead. | yes |
| Broadcast | keyboard, mouse, controller | Everything typed, moved or pressed goes to the owner and every seat it also feeds (the Desktop too) at the same time; the shortcuts are still caught once. While all keyboards and mice go to one seat (the top bar's step) a keyboard or mouse feeds only that seat; a controller feeds its seats always (each of them may open it; rumble from any of them reaches it). Keyboards and mice need the input driver from this version (`setup.py install`). | yes |
| Split keys | keyboard | Key subsets go to different seats (e.g. WASD vs arrows). | no |
| Fan-out | microphone | One capture is copied to each seat's microphone (needs seat microphones first). | no |
| Passthrough | input, audio, USB | The owner gets the real device; other seats are blocked. | no (for controllers, sound and USB devices Exclusive already works this way) |

Split-screen and one-at-a-time monitors are set on the Screens page (views and KVM groups),
not as a device's mode. Taking turns at one keyboard, mouse, headset and screen is a
**shared desk** (below).

### Shared desks (KVM)

A shared desk is a keyboard, mouse, sound device and screen that several seats take turns at,
like a KVM switch: **+ Shared desk (KVM)** under the seats adds one. Drag its devices onto it,
pick its screen, and tick the seats that share it (the Desktop included).

- Its devices belong to no seat: while it is the Desktop's turn, and while Splitseat is off,
  they work on this PC as normal.
- **Ctrl+Alt+Insert on the desk's own keyboard** moves the desk to the next of its seats, while
  the keyboards and mice go each to its own seat (pressed on another keyboard it does nothing;
  change it in Options > Shortcuts). Ctrl+Alt+PageDown stays the "all keyboards and mice" step on
  every keyboard, the desk's too. The seat buttons on the desk's card switch it as well.
- While Ctrl+Alt+PageDown has every keyboard and mouse on one seat, a desk that seat (or the
  Desktop) shares follows it: its screen shows that seat, its sound device plays that seat. Back
  to "each to its own seat", the desk returns to whoever's turn it was.
- After a switch, a short notice shows on the screens of the seat that got the desk and the
  seat that lost it (on the desk's screen when it is the Desktop's turn).
- During a seat's turn, the desk's keyboard and mouse type into that seat, its screen shows
  that seat full screen (mirroring the seat's main screen), and its sound device plays that
  seat's sound ahead of the seat's own outputs.

A shared device's tile shows the sharing mode's icon and a coloured bar for each other seat it
feeds; those seats' columns list it too. The tree's Seat column shows the owner badge plus a
coloured chip for each extra seat.

### Seat networking

Each seat is either **Shared** (this PC's address, as without Splitseat) or
**Unique** (an address of its own: games and the router see it as a PC of its
own, and two seats can host on the same port). Unique comes in three kinds.
Choose on the seat card or the **Network** page; **Network details > Which to
choose** has the same comparison as below.

- **Shared**: this PC's address and localhost (127.0.0.1), shared by every
  Shared seat. Right for most games, and for one Steam account in several
  seats. Two Shared seats cannot host on the same port.
- **Static**: an address the PC has, or **New address...**: an address of your
  choice on one of its adapters. It works like ForceBindIP, but nothing is
  injected into games: the `MultiseatNet` driver (a Windows Filtering Platform
  callout) moves the sockets of the seat's Windows account onto the address
  while Splitseat is on. Splitseat adds the address while it is on and removes
  it when it is off, as a "skip as source" address, so the PC's own traffic
  keeps its usual address. On a DHCP adapter it first switches on Windows'
  DHCP/static coexistence (Windows 10 2004 or later). The dialog suggests a
  free-looking address and can ask the network whether a device already uses
  it. Pick one outside the router's DHCP range. Works on Wi-Fi.
- **Standalone** (preview; switch it on in **Network details > Standalone
  network**): the seat gets a network stack of its own, like a separate PC: its
  own address, its own localhost and its own ports, so a game can also join its
  own server through 127.0.0.1. Needs the Windows feature **Containers**.
  Seats are either **bridged onto the LAN** (an address from the router; other
  PCs can join their servers; wired Ethernet, Wi-Fi experimental) or **behind
  this PC (NAT)** (172.31.250.x; works on any connection, but other PCs cannot
  reach the seats' servers). The first time a game hosts, Windows asks to allow
  it through the firewall: approve it with an administrator's login. Not for
  the Desktop.
- **Virtual**: the seat gets a virtual NIC with its own MAC, so the router
  gives it its own lease. This needs a Hyper-V external virtual switch with a
  host vNIC per seat, so the **Hyper-V role must be enabled** (Windows Pro,
  Enterprise or Education). WSL2/Docker's Virtual Machine Platform is not
  enough. It also needs **wired Ethernet** (bridging over Wi-Fi is
  experimental). Network details shows the setup commands. Standalone does the
  same and more where it is available.

| | Shared | Static | Standalone | Virtual |
|---|---|---|---|---|
| Setup | none | pick an address | Windows "Containers" | Hyper-V and a switch |
| Seen as a PC of its own | no | yes | yes | yes |
| Two seats host on one port | no | yes | yes | yes |
| Other PCs join its server | one seat per port | yes | bridged: yes, NAT: no | yes |
| Join own server via 127.0.0.1 | yes | TCP yes, some UDP no | yes | TCP yes, some UDP no |
| Works on Wi-Fi | yes | usually | NAT: yes, bridged: maybe | maybe (experimental) |
| One Steam account in several seats | yes | untested | untested | untested |

Good picks: **Shared** for playing together; **Standalone** (bridged, wired) for
several seats hosting or Sunshine in each seat, else **Static**; **Standalone**
for a game that joins its own server through 127.0.0.1 while other seats host
too; on Wi-Fi, **Static** or Standalone behind NAT.

The Desktop's address applies to whoever is signed in at the PC. What to expect
with **Static** and **Virtual**:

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
       └── IOCTLs to the drivers (routing, access, WFP), seat sign-ins via MultiseatProtocol.dll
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
[docs/SETUP.md](SETUP.md).

