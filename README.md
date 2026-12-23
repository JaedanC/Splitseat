# Splitseat

**One Windows PC, several players.** Splitseat turns a single PC into up to eight seats: the
normal desktop plus up to seven more, each a real Windows session with its own screen, keyboard
and mouse or controller, sound, and even its own network address. Made for LAN parties and
couch co-op with games that were never meant to share a PC.

![Four seats on one PC: the Desktop with the Splitseat app, and three seat sessions on the same monitor](docs/images/seats.png)

*One monitor, four seats: the Desktop (top left, running the Splitseat app) and three seat
sessions, each signed in to its own Windows account.*

> **Experimental.** Splitseat uses test-signed drivers, so it needs Secure Boot off and
> Windows test mode on, and games with kernel anti-cheat won't run while it's installed. Read
> [Caveats](#caveats) before installing.

## Features

- **Real seats, not split windows.** Each seat is its own Windows sign-in (via Remote Desktop
  Services' session machinery, entirely on this PC). Games, launchers and Steam run once per
  seat as if each player had their own PC.
- **Drag and drop devices.** Drag keyboards, mice, controllers, headsets and whole USB hubs onto
  a seat. Devices are recognised by serial number or by USB port, and assignments survive
  unplugging. Click a device to see it work: keys pressed, mouse movement, controller sticks and
  triggers, sound levels.
- **Screens anywhere.** A seat can have a whole monitor, half or a quarter of one (split
  screen), a window, or share a monitor KVM-style. The resolution and refresh rate follow the
  space it gets.
- **Per-seat sound.** Each seat's sound plays on its own headset or speakers.
- **Per-seat network addresses.** Give a seat an IP address of its own on your LAN, so two seats
  can host servers on the same port and games see separate PCs. Nothing is injected into games:
  a Windows Filtering Platform driver moves the seat's connections. `localhost` keeps working
  inside each seat.
- **Controllers stay put.** A gamepad given to a seat is invisible to every other seat, and one
  given to nobody belongs to the Desktop. After dragging it to another seat, turn the controller
  off and on (or replug it): programs that already had it open keep it until it reconnects.
  The **Splitseat Controller Test** tool (Start menu) shows what each seat sees.
- **One Steam per seat.** Each seat can run its own Steam, signed in to its own account.
- **KVM shortcuts.** Ctrl+Alt+PageDown sends every keyboard and mouse to the next seat, and
  Ctrl+Alt+PageUp hides the seat screens and gives you back the Desktop. Both work on any
  keyboard.
- **Hands-off sign-in.** Seats sign in by themselves with their stored passwords, all during
  one short blink of the Desktop. They can stay signed in between sessions, and come back
  unlocked.
- **Safe to try.** Splitseat is off after every restart, so a reboot always gives you a normal
  PC. The installer records every change it makes, and uninstalling undoes all of them.

![The Room page: a column per seat with its devices, account, sound, network and CPU cores](docs/images/room.png)

![The Network page: router, this PC and each seat's address, with Shared or Unique (Static, Standalone, Virtual) per seat](docs/images/network.png)

## Requirements

- **Windows 11** or **Windows 10 22H2**, **Pro, Enterprise or Education**, 64-bit. Home
  edition doesn't work.
- An administrator account, and one Windows account per extra seat (the app can create them).
- For each extra player: a keyboard and mouse or a controller, a screen or part of one, and
  ideally a headset.
- One GPU drives every seat. Budget for several games running at once.

## Caveats

- **Test-signed drivers: Secure Boot off, test mode on.** Splitseat's drivers aren't signed
  by Microsoft, so Windows only loads them in test-signing mode, which requires Secure Boot to
  be off. "Test Mode" shows in the corner of the desktop.
- **Kernel anti-cheat games won't start** while test mode is on: Valorant (Vanguard), FACEIT,
  some EA and Ubisoft titles. Uninstalling turns test mode off again.
- **BitLocker** asks for its recovery key after Secure Boot changes. Have the key ready and
  suspend BitLocker first (`Suspend-BitLocker -MountPoint C: -RebootCount 2`).
- **Client Windows allows one active sign-in at a time**, so the Desktop is disconnected for a
  moment while seats sign in (a single blink with Options > *Sign seats in together*).
- **Seat passwords** are stored as SYSTEM-only LSA secrets, and are used only to sign seats in
  and to unlock a seat that Splitseat has just reconnected. A seat locked with Win+L stays
  locked.
- **Seat sound** relies on Windows' Remote Desktop audio. A service that hangs on session
  notifications (seen: the NVIDIA App overlay's *FrameView SDK* service) can block it. The Apps
  page detects this and gives the fix.
- Hobby project, early days: expect rough edges. A restart always turns everything off.

## Installing

1. Download the latest zip from [Releases](../../releases). Right-click it, open
   **Properties**, tick **Unblock**, then unzip it somewhere permanent.
2. Run **Check.cmd**. It changes nothing and lists what the PC still needs, usually: turn off
   Secure Boot in the UEFI/BIOS setup (suspend BitLocker first).
3. Run **Install.cmd**. The first run turns test signing on; restart Windows.
4. Run **Install.cmd** again. It installs the programs, drivers and service, and finds Python
   and the Visual C++ runtime with winget if they're missing.
5. Open **Splitseat** from the Start menu.

To update, run Install.cmd from a newer zip; it updates in place. To remove everything, run
**Uninstall.cmd**; you can then turn Secure Boot back on. The zip's README.txt walks through
every step, and [docs/SETUP.md](docs/SETUP.md) has the details: what changes, recovery, and the
journal.

## Using it

1. **Seats**: set the number in the top bar. For each seat, pick a Windows account (or
   **New account...**) and set its password.
2. **Devices**: on the **Room** page, drag each player's keyboard, mouse, controller and
   headset onto their seat. Unassigned devices stay with the Desktop.
3. **Screens**: drag a seat's name onto a monitor in the picture, or lay out exact splits on the
   **Screens** page.
4. Press **Start seats**. The seats sign in and their screens appear.
   - **Ctrl+Alt+PageDown**: cycles every keyboard and mouse through each seat, then the
     Desktop, then back to each to its own seat.
   - **Ctrl+Alt+PageUp**: hides or shows the seat screens.
5. **Stop seats** (or closing the app) turns everything off.

[docs/GUIDE.md](docs/GUIDE.md) covers every page: sharing modes (broadcast, KVM, split keys,
mix), seat networking, config files and more.

## Building from source

Requirements: Visual Studio 2022 or 2026 with **Desktop development with C++** (CMake and Ninja
come with it), Python 3, and for the drivers the **Windows Driver Kit** matching SDK 10.0.26100.

```powershell
git clone --recursive https://github.com/JaedanC/Splitseat.git
cd Splitseat
python scripts/build.py            # release programs + drivers -> build\package
python scripts/build.py --dist     # ...and the release zips in build\
python scripts/build.py --debug --run   # debug build, then start the app
python scripts/build.py --sln      # Visual Studio solution (build\vs)
python scripts/setup.py install    # build what changed, then install/update this PC
```

`build.py` finds Visual Studio with vswhere and loads the x64 developer environment itself, so
any prompt works. Drivers only rebuild when their sources change.

## How it works

| Part | What it does |
| --- | --- |
| `MultiseatFrontend.exe` | The Splitseat app. |
| `MultiseatService.exe` | Windows service (SYSTEM): owns the config, drives the drivers, signs seats in. |
| `MultiseatProtocol.dll` | A Remote Desktop protocol provider: creates the seat sessions locally, with their screen, input and sound. |
| `MultiseatCredProv.dll` | Credential provider: unlocks a seat that Splitseat has just reconnected. |
| `MultiseatCompositor.exe` | Draws the seats' screens on the PC's monitors. |
| `MultiseatAgent.exe` | Runs in each seat and reports what that seat can see. |
| Seat display driver (IddCx) | A virtual monitor per seat, sized to its place on screen. |
| Input and access filters | Route each keyboard, mouse and controller to its seat; hide devices from other seats. |
| Virtual keyboards/mice | Each seat's own input devices, so devices can move between seats without an unplug. |
| `MultiseatNet` (WFP callout) | Moves each seat's network connections onto its own address. |

The original component names ("Multiseat") are kept so existing installs update in place. The
design and the Windows internals behind it are in [docs/design-notes.md](docs/design-notes.md);
the drivers are documented in [src/drivers/README.md](src/drivers/README.md).

```
docs/          GUIDE.md, SETUP.md, design notes, screenshots
src/app/       the Splitseat app          src/service/   the service
src/provider/  seat session provider      src/credprov/  seat unlock
src/compositor/ seat screens               src/agent/     per-seat agent
src/drivers/   input/access filters, virtual input, seat display, network
src/shared/    protocol, config, probes   src/tools/     driver command-line tools
scripts/       build.py, setup.py, vm.py (test VM), dist/ (what the zip adds)
third_party/   Dear ImGui (docking branch, submodule)
```

## Game notes

### Left 4 Dead 2

![Eight seats on two monitors playing Left 4 Dead 2 Versus, four Survivors against four Infected](docs/images/l4d2.jpg)

- Make sure each PC is using the shared IP. That allows Steam to run the same game twice using the same account
- Open L4D2 on each PC. Run these commands:

```source
sv_lan 1
sv_allow_lobby_connect_only 0
map c1m1_hotel
```

What if we want to switch characters?

`sb_takecontrol charcterName`, for example:

```source
sv_cheats 1
sb_takecontrol Rochelle
sv_cheats 0
```

Change the map as required.

- Dead Center: `c1m1_hotel`
- Dark Carnival: `c2m1_highway`
- Swamp Fever: `c3m1_plankcountry`
- Hard Rain: `c4m1_milltown_a`
- The Parish: `c5m1_waterfront_sndscape`
- The Passing: `c6m1_riverbank`
- The Sacrifice: `c7m1_docks`
- No Mercy: `c8m1_apartment`
- Crash Course: `c9m1_alleys`
- Death Toll: `c10m1_caves`
- Dead Air: `c11m1_greenhouse`
- Blood Harvest: `c12m1_hilltop`
- Cold Stream: `c13m1_alpinecreek`
- The Last Stand: `c14m1_junkyard`
- Day Break: `l4d2_daybreak01_hotel`
- Devil Mountain: map `dm1_suburbs`
- Diescraper: `l4d2_diescraper1_apartment_361`
- Urban Flight: `uf1_boulevard`
- WDG2Ravenholm: `l4d2_ravenholmwar_1`
- Yama: `l4d_yama_1`

On the extra seats, connect via IP Address to the server.

---

Alternatively, use SmartSteamEmulator. Note you must be in Shared IP Mode as connect 127.0.0.1 UDP is what L4D2 defaults to to connect to yourself.

Add L4D2.exe and use appid `2481`. The Shift + Tab menu in-game will then show LAN clients as if they were friends in Steam.

### Sunshine

- Make sure each seat has it's own IP Address
- Start a Sunshine instance (not service) on the seat you want to connect to. Add the IP address to Moonlight directly.
- If you want to connect more than one instance, you need to update the IP Address that Moonlight uses.
- If you want Moonlight to remember more than 1 IP Address, then each Sunshine instance needs a unique `sunshine_name = Desktop` in your sunshine instance `Sunshine/config/sunshine.conf`.
- If you want this seat to effectively be virtual, you can always hide the monitor in Splitseat, or set the resolution to a fixed (`e.g`) 1920 x 1080, and then scale it down to a little box and leave in the corner of your screen. In this way, you can create a grid of players who are all connected via sunshine.

### Noita

Noita Entangled Worlds just works. One player starts a server, the other player joins via IP. Same Steam account works.

### ETQW, Quake 3 Arena

One player hosts, the other player joins. Very simple.

## King Arthur's Gold

This comes with a dedicated server these days. One player runs `dedicatedserver.bat`. and the other player just connects using the IP of the server. This can be in shared IP mode too.

## Portal 2

Used shared IP Address so that Steam can be open with the same account.

- Host: Open the console and run `sv_lan 1`
- Client: Run connect <host_ip> (use the host's LAN IPv4 address, virtual VPN IP, or public IP if port-forwarded).
- Host: Load the co-op map with map `mp_coop_start` (or another `mp_coop_*` map, such as `mp_coop_lobby_2`). Note: Entering `map mp_coop_start` shortly after `connect <ip>` helps avoid a timeout drop.

## Terraria

Used shared IP Address so that Steam can be open with the same account.

One person hosts (without Steam networking), the other player joins via IP.
