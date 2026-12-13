# Installing Splitseat for real seats (`setup.py`)

One script builds and installs everything a real seat needs, updates it, and removes all of it
again. Every change it makes is written down first (a journal), so uninstalling puts the PC back
the way it was. It needs Python 3 (python.org or `winget install Python.Python.3.12`).

## Before you start

Splitseat's drivers are **test-signed** for now (properly signed drivers need a paid
certificate and Microsoft's signing service). Windows only loads test-signed drivers in
**test-signing mode**, and that needs **Secure Boot off**. What that means:

- **Games with kernel anti-cheat** (Valorant/Vanguard, FACEIT, some EA and Ubisoft titles)
  refuse to start while test signing is on. Uninstalling turns it off again.
- **BitLocker**: changing Secure Boot makes BitLocker ask for the recovery key at the next
  start. Have the key (account.microsoft.com/devices/recoverykey), and suspend BitLocker first:
  `Suspend-BitLocker -MountPoint C: -RebootCount 2` (elevated).
- "Test Mode" is shown at the bottom right of the desktop while it is on.

`python scripts/setup.py check` tells you what your PC still needs. It changes nothing.

## Installing and updating

From any prompt in the repository (no need to "Run as administrator": setup asks Windows for
administrator rights itself and does that part in a new window). In a package folder or the
unzipped download, setup.py is at the top: `python setup.py ...`, or double-click Install.cmd.

```powershell
python scripts/setup.py check      # what is still needed
# Secure Boot on? Suspend BitLocker, turn Secure Boot off in the UEFI/BIOS setup, start Windows.
python scripts/setup.py install    # 1st time: turns test signing on -> restart Windows
python scripts/setup.py install    # 2nd time: builds, then installs everything
python scripts/setup.py install    # later: builds what changed and updates the installed copy in place
```

`install` first builds what changed (`python scripts/build.py`: the programs, and the drivers only if
their sources changed). An update turns Splitseat off (seat sessions are signed out), replaces
the programs and drivers, and keeps the config, stored passwords and journal; if a driver is in
use it is replaced at the next restart, and setup says so.

**The Desktop and the seats.** The **Desktop** is this PC's own desktop: whoever is signed in
at the PC, with the Splitseat window. Use it to run Splitseat, or to play as well. It has no
account of its own and Splitseat never signs it in or out. **Seat 1, Seat 2, Seat 3** are extra
sessions, each with its own Windows account; the compositor shows their screens on top of the
Desktop wherever the Displays layout puts them.

Then open **Splitseat** from the Start menu. On Seat 1's card pick its **Account** (or
**New account...**, which needs an administrator) and **Set password...**. Windows checks the
password first; Splitseat keeps it as a SYSTEM-only secret and uses it only to sign the seat in
by itself. Place Seat 1's screen in the Displays window (right-click a monitor for full screen
or split presets), assign it a keyboard and mouse or gamepad if it has its own (drag them onto
the seat), and switch **Splitseat: ON**.

Example, two players on one monitor: Seats menu > "Seats besides the Desktop" = 2;
right-click the monitor > Split: top and bottom (Seat 1 / Seat 2); give each seat its own
keyboard and mouse (or controller); switch on.

**Shortcuts** (change them under Seats > Shortcuts...; they work on every keyboard):

- **Ctrl+Alt+PageUp: show / hide the seat screens.** Hidden, you see the Desktop and every keyboard
  and mouse types into it (the seats' own ones too); the seats keep running. Showing them again
  gives each keyboard and mouse back to its own seat. The menu bar says **Seat screens: HIDDEN**
  while they are hidden.
- **Ctrl+Alt+PageDown: every keyboard and mouse to the next stop of the cycle**: all to Seat 1,
  all to Seat 2, ..., all to the Desktop, then back to "each to its own seat" (Assigned). The menu
  bar shows where they are; a message on each seat screen says so at every change.

Devices assigned to a seat go only to that seat (the Desktop does not get them). Devices not
assigned anywhere stay with the Desktop.

In a Hyper-V VM use a basic session (View > Enhanced Session off): an enhanced session's
keyboard is Remote Desktop's, which the filter does not see.


What `install` does:

| Change | Undone by uninstall |
| --- | --- |
| A system restore point "Before Splitseat install" | (stays, like any restore point) |
| Programs in `C:\Program Files\Multiseat`, a Start menu entry | removed |
| Trusts the drivers' test certificate (Root, TrustedPublisher) | removed (if setup added it) |
| Drivers: virtual keyboards/mice, the seat display, the input and access filters | removed |
| The seat session provider, registered with Remote Desktop Services | removed |
| Remote Desktop: connections allowed (needed for seat sessions), the RDP listener itself turned off | both put back |
| The Splitseat service (starts with Windows, always **Off**) | removed |
| Test signing (only if it was off) | turned off again |

## Why it is safe to try

- **Off after every restart.** The service always starts Off. Off signs the seats out and
  puts every device back. If anything goes wrong, restarting the PC gives you a normal PC.
- **Your keyboard and mouse are never filtered at boot.** The keyboard/mouse filter drivers
  are installed but not registered for any device. The service registers them only while
  Splitseat is On: for devices you assigned to a seat, and for the PC's own keyboards and mice
  so Ctrl+Alt+PageDown can move them to a seat (each is restarted once when Splitseat turns on
  and once when it turns off, like replugging it). So even a broken filter driver could not take
  your keyboard away at start-up.
- **The console keeps a keyboard and a mouse.** If every keyboard (or every mouse) is
  assigned to a seat, Splitseat leaves them with the console and tells you to plug in
  another one.
- **Closing or killing the Splitseat app turns Splitseat Off.** Ctrl+Alt+PageUp hides every seat
  screen and gives every keyboard and mouse to the Desktop at any time, from any keyboard.
- **Emergency removal without a keyboard:** `C:\ProgramData\Multiseat\install\recovery.cmd`.
  Start the Windows Recovery Environment (hold Shift while clicking Restart, or let Windows
  fail to start twice), Troubleshoot > Advanced options > Command Prompt, then run
  `D:\ProgramData\Multiseat\install\recovery.cmd` (in there Windows is often on D: or E:; the
  script finds it). It takes the filters off every keyboard and mouse. Then Continue to start
  Windows and run `python scripts/setup.py uninstall`. The restore point is the other way back.

## Seat sound

Each seat gets its own sound device ("Remote Audio", its only one and its default), so the
seats never share Windows' default output. Splitseat plays it on an output of a sound device
assigned to the seat: pick it under the seat's **Sound output** in the Seats window (Automatic =
headphones, then speakers, then the rest such as a monitor's HDMI/DisplayPort audio). The seat
card's **Sound** line shows where it plays; hover it for the format and the current delay.

- **Delay:** Windows sends a seat's sound in blocks of about 186 ms. **Seat sound delay** at the
  top of the Seats window (default 250 ms) caps how much more is queued; lower is less lag, but
  below about 200 ms it turns choppy.
- **"Sound: not connected"** on a signed-in seat: Windows never told Remote Desktop's redirector
  (UmRdpService) that the seat connected, so no sound channel opened. Windows hands those
  session notifications to services in turn, and a service that accepts them but never answers
  holds them up for everyone. The seat card names it. Seen so far: **NVIDIA FrameView SDK
  service (FvSvc)**, part of the NVIDIA App's performance overlay. End it as administrator, then
  turn Splitseat off and on:
  ```powershell
  Stop-Process -Id ((((sc.exe queryex FvSvc) | Select-String 'PID') -split ':')[1].Trim()) -Force
  ```
  If it keeps coming back, disable the overlay's performance monitoring in the NVIDIA App or set
  the service to Disabled.
- **Off switch:** registry value `SeatAudio` = 0 (DWORD) under
  `HKLM\SYSTEM\CurrentControlSet\Control\Terminal Server\WinStations\Multiseat` makes seats play
  on this PC's devices again (then they share Windows' default output).

## Uninstalling

```powershell
python scripts/setup.py uninstall          # from the repository, or:
python "C:\Program Files\Multiseat\setup.py" uninstall
```

It turns Splitseat off (signs seats out), forgets the stored seat passwords, removes the
service, drivers, provider, certificate, files and data (`C:\ProgramData\Multiseat`), puts
back every setting it changed, and turns test signing off if it turned it on. Restart
afterwards. Options:

- `--remove-seat-accounts`: also delete the seat accounts setup created, **with their files
  and game logins**. Without it they are kept.
- `--keep-data`: keep `C:\ProgramData\Multiseat` (config, logs).
- `--keep-test-signing`: leave test signing on.

After uninstalling you can turn Secure Boot back on in the UEFI/BIOS setup.

Besides the journal, uninstall sweeps for anything Splitseat leaves behind (filter entries,
driver packages, the provider), so it also cleans up after development installs and after an
install that stopped halfway.

`python scripts/setup.py status` shows what is installed.

## For developers: building

```powershell
python scripts/build.py            # everything: release programs + drivers -> build\package
python scripts/build.py --debug    # debug programs only (development), --run starts the frontend
```

The drivers need the Windows Driver Kit: with it installed on this PC they are built here,
otherwise in the test VM (`python scripts/vm.py drivers`: sync the VM's clone, build there, copy
back to `build\drivers-vm`). They are rebuilt only when their sources change. `--vm` builds
them in the VM even with a local WDK.

`build\package` (`setup.py`, this file, `bin\`, `drivers\`, `SHA256SUMS.txt`) can be copied to
another PC with Python and installed there with `python setup.py install` (no build tools needed).

**Tested in the VM** (2026-12-11): `install` updating an install made by the old setup.ps1 (in
place, no restart), `uninstall` (no files, services, filters, driver packages or settings left),
a first `install` after a restart (restore point, drivers, filters, provider, service), and
Splitseat on/off on it. Not yet tested: `recovery.cmd` in WinRE.

**Windows 10** (22H2, tested 2026-12-11 in a Win10 Pro VM): seat sign-in, seat screen and seat
input work. Two things differ from Windows 11 and are handled for you: Remote Desktop Services
starts the seat listener on Windows 10 Pro only with TermService's `fForceRDVHLicensing = 1`,
which `install` sets when the listener does not come up (and uninstall removes), and the seat
display's driver version must have a major below 21 (see `src/drivers/seatdisplay/README.md`).
Updating an older install removes its seat display driver packages first.
