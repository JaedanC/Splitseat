# src/drivers/ — kernel and UMDF drivers

Develop and load drivers **in a test VM**, never on your main PC: a driver bug
is a bluescreen.

| Driver | Kind | Milestone | Status |
| --- | --- | --- | --- |
| `vinput/` Virtual keyboards, mice and game pads (VHF) | KMDF | 6 (and test tool now) | working in the VM |
| `access/` Device-access filter (deny user-mode opens by session) | KMDF | 3 | v1 working in the VM (virtual devices only) |
| `input/` Input filter + in-kernel router (below kbdclass / mouclass) | KMDF | 2 | v1 working in the VM (virtual devices only) |
| Virtual gamepad bus, IddCx display, PortCls audio | KMDF/UMDF | 6–8 | — |
| `net/` Seat network addresses: WFP bind/connect redirect by user SID | KMDF (non-PnP) | 9 | working in the VM |

## vinput: virtual keyboards and mice

`MultiseatVInput.sys` is a root-enumerated KMDF driver. Using the Virtual HID
Framework it creates, on request, separate HID keyboards and mice, each with
its own device node and instance ID (`HID\VID_1209&PID_0001...KBD01`). In a VM
that has no USB passthrough, they are the devices we pin to seats; later they
are the virtual devices each seat sees in routed mode.

The frontend's **Virtual Input** window (bottom tab group) does the same
interactively: create and remove devices, type text, press keys and combos,
move the pointer with direction buttons, click and scroll. Keyboard actions
and clicks fire after a countdown so you can focus the target window first.
It needs the frontend running elevated (it offers to restart as
administrator) and can install the driver if a built package is found.

`MultiseatVInputCtl.exe` (built with the rest of the solution) is the
command-line equivalent. The control interface is admin-only, so run it
elevated:

```powershell
MultiseatVInputCtl install MultiseatVInput.inf   # creates Root\MultiseatVInput and installs the driver
MultiseatVInputCtl demo                          # keyboard types into Notepad, mouse draws a square
MultiseatVInputCtl create keyboard 1             # -> id
MultiseatVInputCtl create mouse 2                # -> id
MultiseatVInputCtl type 1 "hello"
MultiseatVInputCtl key 1 win+r
MultiseatVInputCtl move 2 200 -50
MultiseatVInputCtl click 2 right
MultiseatVInputCtl list
MultiseatVInputCtl destroy all
MultiseatVInputCtl uninstall
```

### Virtual game pads

Two kinds, so both controller APIs can be tested without hardware (in a VM, in a seat):

| Kind | What Windows makes of it | Seen by |
| --- | --- | --- |
| **XInput pad** (`XPD01`) | HID pad in the Xbox Bluetooth layout, with the hardware IDs of a GIP pad's HID part (`VID_045E&PID_02FF&IG_00`), so `xinputhid.inf` puts Windows' xinputhid on it | XInput (an Xbox pad) and GameInput (a gamepad) |
| **GameInput pad** (`GPD01`) | plain HID gamepad, pid.codes `1209:0003` | GameInput (a controller, not a gamepad), raw input, DirectInput, browsers; not XInput |

The driver does not know pad layouts: the client sends the report descriptor
and hardware IDs (`IOCTL_MSVI_CREATE_HID`); the layouts and report packing are
in `src/shared/src/vinput_client.cpp`. Output reports (rumble) and feature
requests Windows sends a pad are kept and read back with `IOCTL_MSVI_OUTPUT`.
GameInput only maps a pad as a *gamepad* when xinputhid (or GIP) runs it: an
Xbox VID/PID alone (tried `045E:0B13`, `045E:02FD`) still reads as a raw controller.

In the Virtual Input window a pad is a drawn controller: hold buttons with the
mouse, drag sticks and triggers, right-click to keep a button held. Its Xbox
button shows the pad's virtual number, and so do its Room tile and device row
(`V1`). The pads show on the Room page unassigned, ready to drag onto a seat.

```powershell
MultiseatVInputCtl create xpad 1                 # XInput pad -> id
MultiseatVInputCtl create gpad 1                 # GameInput pad -> id
MultiseatVInputCtl pad 3 a+lb lx=20000 lt=200    # hold for 0.5 s
MultiseatVInputCtl paddemo 3
MultiseatVInputCtl probe 10                      # what XInput and GameInput see in THIS session
```

`probe` needs no elevation, so it can run inside a seat. GameInput cannot be
created in session 0 (an SSH shell): run it on a desktop.

## net: seat network addresses

`MultiseatNet.sys` is a non-PnP KMDF driver (a demand-start kernel service,
registered by setup.py, started by the Splitseat service). It registers four
Windows Filtering Platform callouts: bind redirect and connect redirect, IPv4
and IPv6. It holds no rules itself: the service adds them in a dynamic WFP
session that ends with the service, one filter per seat and layer, matched by
the seat account's SID, with the seat's address in the filter's provider
context. Without rules the callouts are never called.

What moves where, and why (`src/shared/include/multiseat/net_ioctl.h` has the
details; each rule was VM-tested):

- Binds to "any address" with a port (servers), and every UDP bind, go onto the
  seat's address. WFP cannot change a UDP socket's source after the bind.
- TCP client sockets stay unbound until they connect. Then the connect callout
  moves them, unless they go to 127.0.0.1 or to one of the PC's own addresses:
  those connections stay inside Windows, and changing their source fails.
- IPv6: IPv4 connections of dual-stack sockets move. `[::]` binds move only
  with the seat's "dual-stack servers" option, because an IPv6-only socket
  cannot bind an IPv4-mapped address.
- localhost per seat: the ports the driver moved a seat's servers onto are
  remembered (with the server's process, until the socket closes: the
  resource-release callouts). A connection from the same seat to 127.x on such
  a port is redirected to the seat's address, marked with the driver's redirect
  handle and the server's PID; Windows refuses it (WSAEACCES) without them.
  Unconnected UDP `sendto` to 127.x fails before WFP (WSAEADDRNOTAVAIL), so
  that case still needs the seat's address.

`MultiseatNetCtl.exe` drives it by hand when Splitseat is off. It needs
administrator rights:

```powershell
MultiseatNetCtl seat seat2 192.168.1.201 24 --for 60  # seat2's sockets on .201 for a minute
MultiseatNetCtl probe 192.168.1.1 80                  # what this process's sockets get
MultiseatNetCtl localhost                             # servers on "any address" reached through 127.0.0.1
MultiseatNetCtl status                                # connections moved per seat
```

## access: device-access filter

`MultiseatAccess.sys` is a class upper filter for Keyboard, Mouse and
HIDClass, placed after kbdclass/mouclass so it sees every open of those
stacks. It attaches only to Splitseat's virtual devices and to physical devices
assigned to a seat (see "Which devices the filters touch" below) and declines
everything else.

On an attached stack, a **user-mode** `IRP_MJ_CREATE` from a session not in
the device's policy fails with `STATUS_ACCESS_DENIED`. That blocks
DirectInput / HID / XInput-style direct opens from another seat. Devices
without a policy are unrestricted (dormant), and **kernel-mode opens are
always allowed**: win32k's raw input thread opens keyboards and mice that
way, so this filter does *not* stop Raw Input or window messages reaching
another session. Routing those per seat is the input filter's job.

### Game controllers

Every game controller collection (`HID_DEVICE_SYSTEM_GAME`: XInput pads through
xinputhid, plain HID pads) is attached to whenever its stack is built while
Splitseat is on, assigned or not; at On the service restarts the collections that
were already there (only the collection, so wireless pads stay connected). A
program holding a controller open (Chrome, Game Bar, TeamSpeak) can refuse that
restart (Kernel-PnP event 225 names it); the controller then stays unfiltered
until it reconnects, and its seat card says so.

The service only ever restarts the innermost filtered stacks (a keyboard's, a
mouse's or a controller's HID collection), never the USB or Bluetooth device
above them: restarting a keyboard's USB composite device restarts every part of
it, and a program holding another part open (TeamSpeak's push-to-talk) can refuse
that, which left a keyboard stopped until it was plugged in again (2026-12-23). On a
controller the filter checks **every read, write and IOCTL**, not only the open,
and kernel opens too (`MSAC_POLICY_INCLUDE_KERNEL`: win32k's raw input of another
seat's session). So a policy change applies to open handles at once. A changed
policy also switches the controller's HID and XInput interfaces off and on:
programs in every session see it leave and arrive and open it again under the new
policy. Moving a controller to another seat needs no replugging or restart.

The service's policy per controller (`PadAccess`, policy_engine.cpp):

| Controller | Works in |
| --- | --- |
| not assigned, or assigned to the Desktop | the Desktop only (Windows' GameInput service may read it) |
| assigned to a seat | that seat only, whatever the keyboard/mouse focus |

A focus switch pushes the controllers' policies at once. VM-verified with the
virtual pads: unassigned = Desktop only; dragged to Seat 1 while programs ran in
every seat, Seat 1's running XInput program got it and the Desktop's lost it;
moved on to Seat 2, likewise.

Known limits (VM): raw input inside a seat session never receives HID game
controllers, the seat's own ones included (also with `DEVPKEY_Device_SessionId`
set to the seat's session before the stack starts): games that read pads only
through raw input see none in a seat, though XInput and direct HID opens
(DirectInput) work. GameInput works in a seat for programs started there
normally (Explorer, Win+R); a program started as a scheduled task in the seat's
session gets 0xD0000034 from `GameInputCreate` instead.

`MultiseatPadView.exe` ("Splitseat Controller Test", in the Start menu for every
user) shows what a session sees: XInput players, GameInput devices, raw input, and
every controller on the PC with whether this session may open it.

```powershell
MultiseatAccessCtl install build\drivers\Debug\MultiseatAccess.sys  # then recreate/restart target devices
MultiseatAccessCtl status                  # attached devices, allowed/denied counters, policies
MultiseatAccessCtl allow KBD02 1           # only session 1 may open KBD02's HID collection
MultiseatAccessCtl allow KBD02 any         # remove the policy
MultiseatAccessCtl clear
MultiseatAccessCtl uninstall               # reboot to unload completely
```

Verified in the VM with the agent probing from session 0 (SSH) and session 1
(console): a device restricted to one session reports `DENIED, error 5` in
the other, while its keystrokes still arrive through Raw Input (expected,
see above). Policies are held in memory until the service pushes them.

## input: input filter and router

`MultiseatInput.sys` is a class upper filter for Keyboard and Mouse listed
**first** in UpperFilters, so it sits between the port driver (kbdhid,
mouhid...) and kbdclass/mouclass: the kbfiltr/moufiltr position. It hooks the
class connect IOCTL, so every input packet passes through it tagged with the
device that produced it, and a per-device route decides:

| Route | Effect |
| --- | --- |
| pass (default) | delivered as normal |
| drop | delivered to nobody |
| redirect → device | delivered through another device's class callback, so it appears to come from that device (a physical device feeding a seat's virtual device) |

On top of that route, **copy** routes (`MSIN_MODE_COPY`, driver version 2, `IOCTL_MSIN_VERSION`)
deliver the same packets into more devices' class callbacks too, one per (device, target); a
copy to the device itself means its own stream as well. That is Broadcast: one keyboard typing
into several seats. Each target gets a packet once, shortcuts are swallowed before any of them,
and a shortcut's modifier releases go to all of them. Clearing a device's route keeps its copies
(clear a copy by device + target; "" clears everything).

Redirects are same-kind only and fail closed (dropped, counted) if the
target is missing or a different kind; they call the target's class
callback directly, so routes cannot loop. Routes are in memory until the service pushes
them.

```powershell
MultiseatInputCtl install build\drivers\Debug\MultiseatInput.sys   # then recreate/restart target devices
MultiseatInputCtl status                  # per device: kind, route, packets passed/dropped/redirected
MultiseatInputCtl route KBD02 drop
MultiseatInputCtl route KBD02 to KBD01
MultiseatInputCtl route KBD02 pass
MultiseatInputCtl clear
```

Verified in the VM with `MultiseatAgent --listen` (counts Raw Input per
source device in the console session): with no route KBD02's keystrokes
arrive as KBD02; with `drop` they vanish; with `to KBD01` they arrive as
KBD01; a mouse redirected to a keyboard delivers nothing.

## Which devices the filters touch, and when (both filters)

- **Attach:** Splitseat's own virtual devices (`VID_1209`) and the physical devices the
  service lists in `AttachInstances` (REG_MULTI_SZ under the filter's
  `Services\<name>\Parameters`), while Splitseat is on: the devices assigned to a seat, and
  (while a seat besides the Desktop is enabled) the PC's own keyboards and mice, so the
  shortcuts can move them (`src/shared/include/multiseat/attach_list.h`). Everything else is declined, so its stack is
  exactly as without Splitseat. The list is read when a stack is built; the service restarts
  a device when it joins or leaves the list (`DIF_PROPERTYCHANGE`, like replugging it).
- **Registered:** the service lists the filters in the Keyboard/Mouse/HIDClass
  `UpperFilters` only while Splitseat is on, and removes them (and empties the list) on Off
  and whenever it starts. A normal boot therefore never loads them: a class filter that cannot
  load (say, after Secure Boot is turned back on) would otherwise leave every keyboard and
  mouse dead. Devices built while on (virtual devices, restarted listed devices) get them;
  devices that are not listed are never restarted and keep their unfiltered stacks.
- **Guard:** if every keyboard (or every mouse) would be taken away from the console, the
  service leaves those devices with the console (no filter, route or policy) and says so.

## Shortcuts (input filter)

On every filtered keyboard the input filter watches for the configured shortcuts (modifiers +
one key; PageDown-style keys with or without the E0 prefix): slot 1 **show/hide the seat
screens** (default Ctrl+Alt+PageUp), slot 0 **next seat** (default Ctrl+Alt+PageDown). The key's
press, repeats and release are swallowed. Once every modifier and the key are up, the slot's
counter goes up and the keyboard is remembered (`IOCTL_MSIN_HOTKEY_STATUS`), so whoever got
the modifier presses also got their releases and no key stays stuck. Checked before routing,
so they work whichever seat the keyboard feeds. The service sets them from the config
(`IOCTL_MSIN_SET_HOTKEY`; Ctrl+Alt+Del is refused) and polls the counters every 50 ms:

- show/hide (any keyboard): the seat screens are hidden and every route is cleared, so every
  keyboard and mouse types into the Desktop; again, and the routes come back.
- next seat (the PC's own keyboards only): the PC's own keyboards and mice are redirected into
  the next seat's virtual keyboard and mouse (seats whose session Splitseat started), and from
  the last seat back to the Desktop (no route).

`MultiseatInputCtl status` shows the counters. Verified in the VM with a virtual test keyboard:
next seat sent the Hyper-V keyboard and mouse to Seat 1's session, hide cleared every route,
next seat was refused while hidden, show restored the routes, next seat came back to the
Desktop; Off released everything.

`MultiseatInputCtl install` / `MultiseatAccessCtl install` still list the filters
permanently (development); the service takes them out again when it starts. For real PCs use
`python scripts/setup.py install` (see `docs/SETUP.md`).

## One-time setup

### 1. Windows Driver Kit (host)

Visual Studio's *Windows driver development* option only adds the MSBuild
integration; the **kit itself is a separate install**, and its version must
match your Visual Studio:

| Visual Studio | WDK + SDK | winget |
| --- | --- | --- |
| 2026 (MSBuild 18) | **10.0.28000** | `Microsoft.WindowsSDK.10.0.28000`, `Microsoft.WindowsWDK.10.0.28000` |
| 2022 (MSBuild 17) | 10.0.26100 | `Microsoft.WindowsSDK.10.0.26100`, `Microsoft.WindowsWDK.10.0.26100` |

(WDK 10.0.26100 only ships `Microsoft.DriverKit.Build.Tasks.17.0.dll`; with
VS 2026 the build fails with MSB4062 asking for `...Tasks.18.0.dll`.)

Install both kits silently (elevated):
`winget install --id Microsoft.WindowsSDK.10.0.28000 --silent` then
`winget install --id Microsoft.WindowsWDK.10.0.28000 --silent`.

Check: `python scripts/build.py` builds `build\drivers\Debug\MultiseatVInput\`
(sys, inf, cat), test-signed with the WDK test certificate
(`build\drivers\Debug\MultiseatVInput.cer`).

### 2. Hyper-V (host)

Windows 11 Pro includes it. Elevated PowerShell, then reboot:

```powershell
Enable-WindowsOptionalFeature -Online -FeatureName Microsoft-Hyper-V -All
```

This also provides the virtual switch needed later for DHCP per seat.

### 3. Test VM

1. Download the Windows 11 ISO (microsoft.com/software-download/windows11).
2. Hyper-V Manager → *New* → *Virtual Machine*: **Generation 2**, 8 GB RAM,
   64 GB disk, network *Default Switch*, install from the ISO. Before first
   boot: *Settings → Security*: keep **Secure Boot** on and tick **Enable
   Trusted Platform Module** (Windows 11 setup requires both); *Processor*: 4.
3. Install **Windows 11 Pro** (matching the target; activation is not needed
   for testing).
4. Shut the VM down, *Settings → Security* → untick **Secure Boot** (test
   signing does not work with it on), start it, and in an elevated prompt
   inside the VM:
   ```
   bcdedit /set testsigning on
   ```
   Reboot ("Test Mode" appears on the desktop).
5. Optional kernel debugging (recommended): inside the VM
   `bcdedit /debug on` and
   `bcdedit /dbgsettings net hostip:<host IP on the Default Switch> port:50000`
   (note the key it prints), reboot, then on the host WinDbg →
   *Attach to kernel* → *Net* with that port and key.
6. Take a **checkpoint** ("clean, test signing on") so a bad driver is a
   one-click revert.

**Testing input:** use a *basic* session (View → untick *Enhanced session*).
Enhanced session delivers input over RDP, which bypasses the paths we test.

### 4. Working with the VM from the host: `scripts/vm.py`

With the VM's OpenSSH server (key `~/.ssh/multiseatvm.key`, alias
`multiseatvm`) and your host account in *Hyper-V Administrators*:

```powershell
python scripts/vm.py ip                # after a host or VM restart: find the VM's new IP, update the SSH alias
python scripts/vm.py drivers           # copy uncommitted changes into the VM's clone, build the drivers, copy them back
python scripts/vm.py build             # ...and the programs (debug) in the VM
python scripts/vm.py run "build\debug\bin\MultiseatVInputCtl.exe list"
python scripts/vm.py session build\debug\bin\MultiseatFrontend.exe   # start on the VM desktop
python scripts/vm.py shot              # screenshot of the VM desktop
python scripts/vm.py checkpoint "before filter driver"; python scripts/vm.py restore "before filter driver"
```

Programs started with `session` cannot take the foreground (Windows blocks
focus stealing), so input tests should target a window explicitly.

### 5. Deploy to the VM

Build in the VM (or copy `build\drivers\Debug\MultiseatVInput\` and the
user-mode tools in), then, elevated:

```powershell
# Trust the WDK test certificate once, so installs need no prompt (test machines only)
certutil -addstore Root build\drivers\Debug\MultiseatVInput.cer
certutil -addstore TrustedPublisher build\drivers\Debug\MultiseatVInput.cer
build\debug\bin\MultiseatVInputCtl install build\drivers\Debug\MultiseatVInput\MultiseatVInput.inf
```

To update the driver: `MultiseatVInputCtl destroy all`, `uninstall`, rebuild,
`install` again.

**After a bugcheck**, registry changes from the last minute or so may be lost
(they had not been flushed): re-check that the certificate is still trusted
and the device installed. Analyse the dump with
`kd -z C:\Windows\MEMORY.DMP -c "!analyze -v;q"` (kernel dumps are enabled
in the VM; minidumps are in `C:\Windows\Minidump`).

### Lessons from the first run

- Every VHF child has the same device ID (`VHF\HID_DEVICE_SYSTEM_VHF`); only
  `VHF_CONFIG.InstanceID` keeps them apart, and its length must **include the
  NUL**. Two equal instance IDs are a duplicate PDO: bugcheck 0xCA, arg 1.
  The driver now refuses a repeated kind + index.

For extra checking: `verifier /standard /driver MultiseatVInput.sys`, reboot.
