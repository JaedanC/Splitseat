# Installing Multiseat for real seats (`tools/setup.ps1`)

One script installs everything a real seat needs, and removes all of it again. Every change
it makes is written down first (a journal), so uninstalling puts the PC back the way it was.

## Before you start

Multiseat's drivers are **test-signed** for now (properly signed drivers need a paid
certificate and Microsoft's signing service). Windows only loads test-signed drivers in
**test-signing mode**, and that needs **Secure Boot off**. What that means:

- **Games with kernel anti-cheat** (Valorant/Vanguard, FACEIT, some EA and Ubisoft titles)
  refuse to start while test signing is on. Uninstalling turns it off again.
- **BitLocker**: changing Secure Boot makes BitLocker ask for the recovery key at the next
  start. Have the key (account.microsoft.com/devices/recoverykey), and suspend BitLocker first:
  `Suspend-BitLocker -MountPoint C: -RebootCount 2` (elevated).
- "Test Mode" is shown at the bottom right of the desktop while it is on.

`setup.ps1 check` tells you what your PC still needs. It changes nothing and runs without
admin rights.

## Installing

From an elevated PowerShell (Run as administrator), in the package folder (or the repo):

```powershell
powershell -ExecutionPolicy Bypass -File setup.ps1 check     # what is still needed
# Secure Boot on? Suspend BitLocker, turn Secure Boot off in the UEFI/BIOS setup, start Windows.
powershell -ExecutionPolicy Bypass -File setup.ps1 install   # 1st time: turns test signing on -> restart
powershell -ExecutionPolicy Bypass -File setup.ps1 install   # 2nd time: installs everything
```

**The Desktop and the seats.** The **Desktop** is this PC's own desktop: whoever is signed in
at the PC, with the Multiseat window. Use it to run Multiseat, or to play as well. It has no
account of its own and Multiseat never signs it in or out. **Seat 1, Seat 2, Seat 3** are extra
sessions, each with its own Windows account; the compositor shows their screens on top of the
Desktop wherever the Displays layout puts them.

Then open **Multiseat** from the Start menu. On Seat 1's card pick its **Account** (or
**New account...**, which needs an administrator) and **Set password...**. Windows checks the
password first; Multiseat keeps it as a SYSTEM-only secret and uses it only to sign the seat in
by itself. Place Seat 1's screen in the Displays window (right-click a monitor for full screen
or split presets), assign it a keyboard and mouse or gamepad if it has its own (drag them onto
the seat), and switch **Multiseat: ON**.

Example, two players on one monitor: Seats menu > "Seats besides the Desktop" = 2;
right-click the monitor > Split: top and bottom (Seat 1 / Seat 2); give each seat its own
keyboard and mouse (or controller); switch on.

**Shortcuts** (change them under Seats > Shortcuts...; they work on every keyboard):

- **Ctrl+Alt+PageUp: show / hide the seat screens.** Hidden, you see the Desktop and every keyboard
  and mouse types into it (the seats' own ones too); the seats keep running. A message at the top
  of the screen says so, then stays as a small pill ("Seat screens hidden - Ctrl+Alt+PageUp or click
  to show") until they are shown again; the menu bar says **Seat screens: HIDDEN** too.
- **Ctrl+Alt+PageDown: this PC's keyboard and mouse to the next seat** (the ones not assigned to
  a seat), and from the last one back to the Desktop. The menu bar shows who has them. A seat's
  screen can be marked "only while this seat has the keyboard and mouse" (Displays, off by
  default): then it appears only with them.

In a Hyper-V VM use a basic session (View > Enhanced Session off): an enhanced session's
keyboard is Remote Desktop's, which the filter does not see.

`setup.ps1 add-seat -Seat 1 -Account seat1` does the account part from PowerShell instead: it
creates the account if needed (you type its password; it goes straight to Windows), lets it
sign in as a seat (Remote Desktop Users) and stores the password.

What `install` does:

| Change | Undone by uninstall |
| --- | --- |
| A system restore point "Before Multiseat install" | (stays, like any restore point) |
| Programs in `C:\Program Files\Multiseat`, a Start menu entry | removed |
| Trusts the drivers' test certificate (Root, TrustedPublisher) | removed (if setup added it) |
| Drivers: virtual keyboards/mice, the seat display, the input and access filters | removed |
| The seat session provider, registered with Remote Desktop Services | removed |
| Remote Desktop: connections allowed (needed for seat sessions), the RDP listener itself turned off | both put back |
| The Multiseat service (starts with Windows, always **Off**) | removed |
| Test signing (only if it was off) | turned off again |

## Why it is safe to try

- **Off after every restart.** The service always starts Off. Off signs the seats out and
  puts every device back. If anything goes wrong, restarting the PC gives you a normal PC.
- **Your keyboard and mouse are never filtered at boot.** The keyboard/mouse filter drivers
  are installed but not registered for any device. The service registers them only while
  Multiseat is On: for devices you assigned to a seat, and for the PC's own keyboards and mice
  so Ctrl+Alt+PageDown can move them to a seat (each is restarted once when Multiseat turns on
  and once when it turns off, like replugging it). So even a broken filter driver could not take
  your keyboard away at start-up.
- **The console keeps a keyboard and a mouse.** If every keyboard (or every mouse) is
  assigned to a seat, Multiseat leaves them with the console and tells you to plug in
  another one.
- **Closing or killing the Multiseat app turns Multiseat Off.** Ctrl+Alt+PageUp hides every seat
  screen and gives every keyboard and mouse to the Desktop at any time, from any keyboard.
- **Emergency removal without a keyboard:** `C:\ProgramData\Multiseat\install\recovery.cmd`.
  Start the Windows Recovery Environment (hold Shift while clicking Restart, or let Windows
  fail to start twice), Troubleshoot > Advanced options > Command Prompt, then run
  `D:\ProgramData\Multiseat\install\recovery.cmd` (in there Windows is often on D: or E:; the
  script finds it). It takes the filters off every keyboard and mouse. Then Continue to start
  Windows and run `setup.ps1 uninstall`. The restore point is the other way back.

## Uninstalling

```powershell
powershell -ExecutionPolicy Bypass -File "C:\Program Files\Multiseat\setup.ps1" uninstall
```

It turns Multiseat off (signs seats out), forgets the stored seat passwords, removes the
service, drivers, provider, certificate, files and data (`C:\ProgramData\Multiseat`), puts
back every setting it changed, and turns test signing off if it turned it on. Restart
afterwards. Options:

- `-RemoveSeatAccounts`: also delete the seat accounts setup created, **with their files
  and game logins**. Without it they are kept.
- `-KeepData`: keep `C:\ProgramData\Multiseat` (config, logs).
- `-KeepTestSigning`: leave test signing on.

After uninstalling you can turn Secure Boot back on in the UEFI/BIOS setup.

Besides the journal, uninstall sweeps for anything Multiseat leaves behind (filter entries,
driver packages, the provider), so it also cleans up after development installs and after an
install that stopped halfway.

`setup.ps1 status` shows what is installed.

## For developers: making a package

The drivers need the WDK, so they are built in the VM; user-mode parts can be built anywhere.

```powershell
.\tools\vm.ps1 build -Drivers
scp -r multiseatvm:C:/Users/jaeca/Projects/Multiseat-Claude/build/drivers/Debug/* build\drivers-vm\
.\build.ps1 -Preset release
.\tools\setup.ps1 package -Bin build\release\bin -Drivers build\drivers-vm   # -> build\package
```

The package folder has `setup.ps1`, this file, `bin\`, `drivers\` and `SHA256SUMS.txt`.

**Tested in the VM** (2026-12-10): uninstalling a development install with no journal (18
old driver packages, filters on every keyboard and mouse), install, a seat session coming up
with the RDP listener off (frames from the installed seat display driver), the
last-mouse guard, a listed physical mouse getting the filter, a service restart releasing it,
Off/On repeated, the journalled uninstall, and after a restart: no files, services, filters or
driver packages left, every setting back, no problem devices. **Not yet tested:** `add-seat`
(needs a password typed), the test-signing on/off path (the VM already has it on), and
`recovery.cmd` inside the recovery environment.
