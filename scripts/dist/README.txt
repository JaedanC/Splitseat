SPLITSEAT - several people playing on one PC
=============================================

Splitseat turns one Windows PC into up to 32 "seats". Each friend gets their own Windows session
with their own screen (a monitor, or half of one), their own keyboard and mouse or controller,
and their own sound, all running at once on the same PC. The person at the PC keeps the normal
desktop (the "Desktop").

This is an EXPERIMENTAL build. Read "Before you start" fully before installing.


WHAT YOU NEED
-------------
- Windows 10 (22H2) or Windows 11: Pro, Enterprise or Education (64-bit). Home edition does
  NOT work. (Settings > System > About > Windows specifications shows the edition.)
- ALREADY INSTALLED AN EARLIER COPY? Run Install.cmd from this one: it updates in place. Older
  copies could not sign seats in on Windows 10 (the seat's frame stayed orange).
- An administrator account on the PC.
- For each extra player: a keyboard and mouse or a controller, a screen (or a split of one),
  and ideally a headset (USB or Bluetooth) so their sound goes to them.
- Internet for the first run: the installer fetches Python and the Visual C++ runtime with
  winget if they are missing (it asks first). Nothing else needs installing; no SDKs or
  Visual Studio.


BEFORE YOU START (important)
----------------------------
Splitseat's drivers are "test-signed" (properly signed drivers cost money and need Microsoft's
signing service). Windows only loads test-signed drivers in TEST MODE, which needs SECURE BOOT
OFF. What that means for you:

  * Games with KERNEL ANTI-CHEAT will not start while test mode is on: Valorant (Vanguard),
    FACEIT, some EA and Ubisoft titles, and others. Check the games you plan to play at the LAN.
    Uninstalling turns test mode off again.
  * BITLOCKER: if the drive is encrypted, turning Secure Boot off makes Windows ask for the
    BitLocker recovery key at the next start. Get the key first
    (https://account.microsoft.com/devices/recoverykey), then suspend BitLocker in an
    administrator PowerShell:
        Suspend-BitLocker -MountPoint C: -RebootCount 2
  * "Test Mode" text appears at the bottom right of the desktop while it is on. That is normal.

It is designed to be safe to try:
  * Splitseat is always OFF after a restart. Restarting the PC always gives you a normal PC.
  * Every change the installer makes is recorded, and Uninstall.cmd undoes all of it.
  * A system restore point is made before the first install.


INSTALLING (about 15 minutes, two restarts)
-------------------------------------------
If the zip was downloaded or came by chat/e-mail: right-click it > Properties > tick "Unblock"
> OK, before unzipping (otherwise Windows SmartScreen blocks the .cmd files; "More info > Run
anyway" also works). Unzip it somewhere permanent-ish (e.g. Documents\Multiseat). Then:

 1. Double-click  Check.cmd.  It changes nothing; it lists what the PC still needs.

 2. If it says Secure Boot is on:
      - suspend BitLocker if it is on (see above),
      - restart into the UEFI/BIOS setup (Settings > System > Recovery > Advanced startup >
        Restart now > Troubleshoot > Advanced options > UEFI Firmware Settings),
      - find "Secure Boot" (often under Boot or Security) and set it to Disabled,
      - save and start Windows.

 3. Double-click  Install.cmd.  Approve the administrator prompt; a second window opens and
    asks to turn test signing on. Say yes, then RESTART Windows.

 4. Double-click  Install.cmd  again. It installs everything (drivers, service, the Splitseat
    app). Windows may ask whether to install the drivers: choose Install.

 5. Open  Splitseat  from the Start menu.


SETTING UP SEATS (in the Splitseat app)
---------------------------------------
 - "Seats" in the top bar: how many extra players (up to 32).
 - On each seat's card: Account > "New account..." (makes a Windows account for that seat),
   then "Set password...". Splitseat signs the seat in by itself with it.
 - Displays window: place each seat's screen. Right-click a monitor for "full screen" or split
   presets (e.g. Split: top and bottom = Seat 1 / Seat 2 on one monitor).
 - Drag each player's keyboard, mouse, controller and headset onto their seat. Devices you
   assign go only to that seat.
 - Each seat card's "Sound output" picks where that seat's sound plays (one of its assigned
   sound devices). The Seats window's "Seat sound delay" trades lag against choppiness
   (default 250 ms; below ~200 ms it gets choppy).
 - Switch  Splitseat: ON  (top bar). The seats sign in and their screens appear.

Example, two players on one monitor: Seats = 2; right-click the monitor >
Split: top and bottom; give each seat its own keyboard and mouse (or controller); switch on.


SHORTCUTS (work on every keyboard; change them under Seats > Shortcuts...)
--------------------------------------------------------------------------
  Ctrl+Alt+PageUp     Hide / show the seat screens. Hidden: you see the Desktop and every
                      keyboard and mouse types into it (the seats keep running). Showing them
                      again gives each player their own devices back.
  Ctrl+Alt+PageDown   Move ALL keyboards and mice: to Seat 1, Seat 2, ..., the Desktop, then
                      back to "each to its own seat". Handy for fixing something in a seat.
A message on each screen says where input went.

If you ever get stuck: Ctrl+Alt+PageUp, then turn Splitseat OFF, or close the Splitseat app
(closing it turns Splitseat off), or just restart the PC.


GOOD TO KNOW
------------
 - STEAM: each seat can run its own Steam (the app handles that; see the Applications window),
   but every seat must sign in to a DIFFERENT Steam account. The same account in two seats
   kicks one of them offline. Games still need to be owned by (or family-shared to) each account.
 - Each seat is a separate Windows account: it has its own files, settings and game logins.
   The first sign-in of a new account takes a minute or two.
 - Performance: all players share one CPU and GPU. Several lighter or older games run fine;
   several demanding new games at once will not.
 - "Sound: not connected" on a seat card (red): a Windows service is holding up the seat's
   sound. Hover it to see which one. Seen so far: the NVIDIA App's performance overlay service
   (FvSvc). End it in an administrator PowerShell, then turn Splitseat off and on:
       Stop-Process -Id ((((sc.exe queryex FvSvc) | Select-String 'PID') -split ':')[1].Trim()) -Force
 - Controllers: assign them to a seat like a keyboard, then turn the controller off and on
   (or unplug it and plug it back in). Programs that already had it open (Steam, a browser,
   Game Bar) keep it until it reconnects. A controller nobody is given works on the Desktop only.
   "Splitseat Controller Test" in the Start menu shows which controllers a seat sees: run it
   inside that seat.
 - Logs (useful if something goes wrong): C:\ProgramData\Multiseat\


UNINSTALLING
------------
Double-click  Uninstall.cmd.  It asks whether to also delete the seat accounts it made (with
their files and game logins), then removes everything and turns test mode off. Restart
Windows afterwards. Then you can turn Secure Boot back on in the UEFI/BIOS setup (and
BitLocker resumes by itself).

EMERGENCY (keyboard or mouse not working after a crash, which should not happen):
restart the PC; Splitseat starts OFF. If that still does not help, start the Windows Recovery
Environment (hold Shift while clicking Restart) > Troubleshoot > Advanced options > Command
Prompt and run:
    C:\ProgramData\Multiseat\install\recovery.cmd
(in there Windows is often on D: or E:, e.g. D:\ProgramData\Multiseat\install\recovery.cmd).
The restore point "Before Splitseat install" is the other way back.

More detail: SETUP.md in this folder.
