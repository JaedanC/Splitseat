# Splitseat Desktop Virtualisation — Design Notes

Dec 7, 2026 · @Jaedan

## Goals and requirements

One Windows PC runs up to eight independent seats (the Desktop and seven more), like ASTER or SoftXpand. Each seat knows only the devices, network address and named objects assigned to it. Built in C++ on the Win32 API and WDK, with a Dear ImGui frontend.

- **Strict device pinning:** a seat sees only its own keyboards, mice, gamepads, audio endpoints and monitors. Fixes the ASTER problem where one keyboard or mouse drives several seats.
- **Device sharing on purpose:** one device may feed several seats: a keyboard in broadcast, KVM or split-key mode; a monitor in KVM or split-screen mode; an audio device that mixes the seats' streams.
- **Stable device identity:** remember devices by serial number or USB location path, so hubs behave as expected; assign a whole hub to a seat.
- **Reassign on the fly** without restarting games.
- **Per-seat IP:** each seat binds and sends from its own LAN IP, so servers run on 192.168.0.10:666 and 192.168.0.11:666 at once. The WAN IP stays shared.
- **Per-seat named objects:** mutexes and other single-instance checks are unique per seat.
- **CPU and GPU sharing:** per-seat core affinity and per-seat GPU choice where several GPUs exist.
- **Testing without extra monitors:** seats shown as windows on one screen.
- **Clean disable:** turning the program off returns the PC to normal single-user use. Only the seat user accounts and their settings remain, so seats resume where they left off.
- **Debug visibility:** ImGui views of what is connected, how it is mapped, which global objects exist, and what each seat actually sees.

## Core architecture: one Windows session per seat

Each seat is a real Windows logon session with its own user account. Single-session hooks and per-game VMs are borrowed from only where they help.

| Approach | Examples | Isolation | Drawbacks |
| --- | --- | --- | --- |
| Session per seat (chosen) | ASTER, SoftXpand, Windows MultiPoint Server | Per-session desktops, window system and Local\\ object namespace come free | Display and input plumbing must be built; devices are still global |
| One session, hooked per game | Nucleus Co-op, Universal Split Screen | Faked per process by injected DLLs | Tuned game by game; anti-cheat dislikes injection |
| VM per seat | Hyper-V with GPU partitioning | Total: separate OS, IP, devices | Anti-cheat often blocks VMs; a Windows licence per VM; input passthrough is awkward |

**How ASTER does it:** its extra workplaces are additional user sessions on one Windows install. They report as sessions named "Splitseat" with status WTSDisconnected; the first workplace is the normal "Console" session. So ASTER uses its own session type, not Remote Desktop ([Veyon forum](https://veyon.nodebb.com/post/3830), [IBIK](https://www.ibik.ru/computer-multiple-users)).

**What a session gives for free:** a separate window station and desktop, separate async key state, and a private `\Sessions\N\BaseNamedObjects` namespace for `Local\` and unprefixed object names.

**What it does not give:** device objects, `Global\` objects, network ports and the GPU are shared by all sessions. Most of this project is about closing those gaps.

**Session creation:** extra interactive sessions on client Windows are not available out of the box. Options to prototype: our own session type (as ASTER does), or local RDP loopback. Do not patch termsrv.dll (the RDP Wrapper approach); Windows updates break it. A custom credential provider auto-logs each seat in.

## Process and component layout

A session-0 service owns all routing and policy; drivers enforce it, and seats only ever talk to virtual devices. C++20, Win32 and WDK throughout; Dear ImGui (docking branch) for the frontend.

&#91;embedded content: component layout · 4 layers\]

- **Kernel drivers:** input filter (kbdclass / mouclass / HID), device-access filter (allow or deny by session), WFP callout (per-seat IP), optional process-creation callback for job assignment.
- **Virtual device drivers:** IddCx virtual display (UMDF), VHF keyboard and mouse, ViGEm-style gamepad bus, PortCls virtual audio endpoint (kernel).
- **Main service (session 0):** device database, config, routing tables, session creation; pushes policy to drivers over IOCTLs.
- **Seat agent (one per seat):** ground-truth probe of what the seat sees; opt-in game hooks (Global\\ object renaming, DXGI adapter order).
- **Compositor + audio mixer:** puts seat frames on physical monitors (dedicated, KVM, split-screen, windowed) and mixes seat audio.
- **ImGui frontend:** client of the service over a named pipe; restartable, can run remotely.

## Device routing model

No seat touches a physical device in routed mode. Seats see only virtual devices, and a router decides which physical devices feed them:

**Physical device → router (driver + service) → one or more virtual devices per seat**

This one mechanism covers exclusive assignment (one feeds one), sharing (one feeds many), hot reassignment (change the routing table; the game keeps its virtual device and never sees an unplug) and isolation (physical devices hidden from every seat).

**Passthrough mode** is the second mode: a seat gets the real device and every other seat is blocked from opening it. Needed for force feedback, RGB control, vendor tools, and anti-cheat that rejects virtual devices.

### Sharing modes

(Status 2026-12: Exclusive, Mix and Broadcast (keyboards and mice: input filter copy routes;
controllers: the access filter lets every fed seat's session open the pad) are built; KVM is
built as **shared desks**, see the guide; split-screen is the Screens page's views. Split keys,
Fan-out and Passthrough for keyboards and mice are not built: the device panel shows them
greyed out with why.)

| Device | Mode | How it works |
| --- | --- | --- |
| Keyboard / mouse | Broadcast | Input copied to every seat sharing the device |
| Keyboard / mouse | KVM | A hotkey switches which seat gets input |
| Keyboard | Split keys | Key subsets go to different seats, e.g. WASD to seat 1, arrows to seat 2 |
| Monitor | KVM | Shows one seat at a time; hotkey switches |
| Monitor | Split-screen | Compositor tiles 2–4 seats onto one monitor |
| Speakers / headset | Mix | Seats' streams mixed, per-seat volume, optional per-seat panning |
| Microphone | Fan-out | One capture copied to each seat's virtual mic |

**Virtual device tech:** keyboards and mice via the Virtual HID Framework (VHF); gamepads via a ViGEm-style bus driver (virtual XUSB / DS4); displays via IddCx; audio via a virtual PortCls endpoint.

## Input pinning and isolation

Device objects in Windows are global, not per-session, so routing input through the window system alone leaks. Isolation needs a driver on each device stack.

**How games read input, and whether session routing covers it:**

| Input path | Covered by session routing? |
| --- | --- |
| Window messages, GetAsyncKeyState | Yes |
| Raw Input (WM\_INPUT) | Only if the routing driver is done properly |
| DirectInput, or opening HID devices directly | No: sees every device |
| XInput | No: not session-aware, every controller in every seat |

**Driver pieces:**

- **Input filter:** upper filter on kbdclass / mouclass and the HID stacks (the open-source Interception driver is a reference). Captures each device's packets and hands them to the router.
- **Device-access filter:** on each device stack, check the opener's session (`IoGetRequestorSessionId`) in IRP\_MJ\_CREATE and deny the wrong session. Also hide those devices when other seats enumerate hardware (SetupDi / CM APIs).
- The same filtering applies to the XInput driver (xusb22) stacks.

**Diagnosing the ASTER leak:** run a small raw-input logger in seat 2, then type on seat 1's keyboard. If the logger sees the keys, ASTER's routing leaks. If not but the game still responds, the game reads devices through DirectInput, HID or XInput.

## Device identity, hubs and hot reassignment

Key each device by serial number when it has one, and by USB location path when it does not. Let a whole hub be assigned so everything below it inherits the seat.

- A USB device with a serial number keeps the same instance ID on any port.
- A device without one gets an instance ID derived from its parent hub and port, which is why moved devices "forget" their assignment.
- Record `DEVPKEY_Device_LocationPaths`, e.g. `PCIROOT(0)#PCI(1400)#USBROOT(0)#USB(2)#USB(1)`, plus VID/PID, serial and container ID.
- Per-device policy: **follow the device** (serial) or **follow the port** (location path).
- Hub assignment: a hub's location path is a prefix of every downstream device's path, so inheritance is a prefix match. Windows MultiPoint worked this way; Linux logind multiseat tags devices to seats by sysfs path and is worth studying.
- Hot reassignment: `CM_Register_Notification` reports arrival and removal. The service updates the routing table and the access filter, then forces the device to reconnect (passthrough mode) or just re-routes (routed mode).
- Pairing flow in the UI: "press a key on the device you want for this seat".

## Display

Each extra seat renders to its own virtual display, and a compositor puts those frames on physical monitors. Normally only the console session drives physical monitors.

- **Virtual display:** an Indirect Display Driver (IddCx, UMDF) exposes N virtual monitors. The driver receives each seat's frames through its swapchain and passes them to the compositor as cross-process shared D3D11 textures.
- **Dedicated monitor:** the compositor shows one seat full-screen on one physical monitor (D3D11 flip model).
- **KVM:** one monitor, a hotkey switches which seat is shown.
- **Split-screen:** each seat renders at a fraction of the monitor's resolution; the compositor tiles 2–4 seats. Cost: about one extra frame copy.
- **Testing without monitors:** the compositor shows each seat in a window on one screen. Four seats can be developed with one physical monitor.
- **Status (Dec 2026):** working. The seat display driver hands frames to `MultiseatCompositor` as shared textures; the layout (views on monitor rectangles or in windows, fit modes, KVM groups) lives in the config and is edited live from the frontend's Displays window, with live thumbnails. `MultiseatTestSource` stands in for seats (account `test:N`) so the compositor can be tried without drivers. See `src/compositor/README.md`.
- **Alternative to prototype:** owning the display path directly, as ASTER appears to. Local RDP loopback is a fallback with weaker GPU performance and added latency.

## Audio

Each seat gets a virtual audio endpoint, and a mixer service routes or mixes those streams to physical devices. Windows audio already runs per session, which helps.

- **Virtual endpoint per seat:** a kernel-mode PortCls driver (VB-Cable style), set as that seat's default device.
- **Mixer:** captures each seat's endpoint with WASAPI and renders to the assigned physical device. Supports per-seat volume, mixing several seats into one device, and panning (seat 1 left, seat 2 right).
- **Microphones:** one physical capture copied to each sharing seat's virtual mic.
- **Passthrough alternative:** give a seat the real endpoint and hide other endpoints. Uses the undocumented per-app routing API that EarTrumpet and SoundSwitch use, or filtering of the endpoint list. Undocumented, so prototype before relying on it.

## Networking: one LAN IP per seat

A Windows Filtering Platform (WFP) callout driver redirects each seat's binds and connections to that seat's IP, so servers run on 192.168.0.10:666 and 192.168.0.11:666 at the same time. The WAN IP stays shared; online servers see one public address.

- **IPs per seat:** either several static IPs on one adapter, or one virtual adapter per seat with its own MAC (e.g. Hyper-V virtual switch vNICs). Separate MACs let the router give each seat its own DHCP lease and see it as its own device.
- **Bind redirect:** the ALE bind-redirect layer rewrites seat 2's bind to `0.0.0.0:666` into `192.168.0.11:666`. Both servers can use port 666 without clashing.
- **Connect redirect:** the ALE connect-redirect layer sets the source IP for outbound traffic.
- **Rules by seat:** WFP ALE layers expose the process's user SID, and each seat is a different user, so no DLL injection is needed.
- **Seat-to-seat traffic** on the same PC loops back inside Windows and works.
- **Test early:** LAN discovery by UDP broadcast. A socket bound to one IP may not receive broadcasts the way a game expects. Also test `SO_EXCLUSIVEADDRUSE` behaviour.
- **ForceBindIP, for reference:** an injected DLL hooking `bind`, `connect` and `sendto`. Fragile and disliked by anti-cheat; WFP replaces it.
- **Built (2026-12-14):** `src/drivers/net` + `src/service/src/seat_network.cpp`. Addresses on the PC are added while on, as skip-as-source addresses. On a DHCP adapter Windows needs `dhcpstaticipcoexistence` first: without it, adding an address turns DHCP off, and the PC loses its leased address. VM findings that shaped the rules:
  - WFP marks no bind as implicit, so TCP client binds (any address, port 0) are left to the connect callout.
  - The connect callout cannot change UDP's source, so UDP binds move at bind time. A seat's UDP therefore cannot reach 127.0.0.1.
  - Changing the source of a connection to the PC's own address fails with WSAEACCES. The service passes the PC's addresses so those connections are skipped.
  - An IPv6-only socket cannot bind `::ffff:a.b.c.d`, so moving `[::]` binds is opt-in.
  - localhost per seat: a connect to 127.x redirected to the seat's own server needs `localRedirectHandle` (FwpsRedirectHandleCreate0) and `localRedirectTargetPID` (the server's PID, remembered at bind), and the source must be left to Windows; otherwise WSAEACCES. Unconnected UDP `sendto` 127.x from a socket on the seat's address fails before WFP (WSAEADDRNOTAVAIL). Fixing that would mean leaving UDP clients unbound and setting their source per datagram (inject with IP_PKTINFO at the datagram layer).

## Mutexes and single-instance checks

Separate sessions already isolate `Local\` and unprefixed object names; only `Global\` names and a few other checks need work.

- **Global\\ objects:** the seat agent hooks create/open for mutexes, events, semaphores and file mappings and appends a per-seat suffix to `Global\` names. Opt-in per game.
- **Nucleus Co-op's cruder method, for reference:** enumerate handles, then close the game's mutex with `DuplicateHandle(DUPLICATE_CLOSE_SOURCE)` so the next copy starts.
- **Other single-instance checks:** FindWindow by class name, lock files, named pipes, hard-coded ports. Per-user AppData, per-seat IPs and per-seat Steam accounts cover most.
- **Advanced option:** Windows server silos give a private object namespace and network compartment per container. Largely undocumented on client Windows; research only.

## CPU and GPU sharing

Job objects split the CPU per seat; per-user GPU preferences plus a DXGI hook pick each seat's GPU.

- **CPU:** one job object per seat with group affinity and a CPU-rate cap. The service assigns processes at start via a kernel process-creation callback (`PsSetCreateProcessNotifyRoutineEx`) or ETW. CPU Sets are a softer alternative. On hybrid CPUs, split P-cores fairly.
- **Memory and I/O:** job memory limits and I/O priority per seat, optional.
- **GPU preference:** Windows lets you pick a specific GPU per app ([The Windows Club](https://thewindowsclub.com/choose-different-gpu-for-different-apps-windows-10)). It is stored per user under `HKCU\Software\Microsoft\DirectX\UserGpuPreferences`, so it can differ per seat.
- **Games that ignore it** and take adapter 0: hook DXGI adapter enumeration so the seat's GPU comes first.
- **Monitor placement:** plug each seat's monitor into the GPU that seat renders on, avoiding cross-adapter copies.
- **Single shared GPU** also works: WDDM time-slices it between seats; hardware-accelerated GPU scheduling helps.

## ImGui frontend and debug views

The key view compares what was assigned with what each seat actually sees, measured from inside that seat. Use the ImGui docking branch with multi-viewport enabled.

**Ground-truth probe (in each seat agent):**

- Raw Input device list, SetupDi / CM enumeration, XInput slots
- DXGI adapters and outputs, audio endpoints
- Named objects in the session namespace and `\BaseNamedObjects`, via `NtQueryDirectoryObject`
- Sockets with bound IP and port, via `GetExtendedTcpTable` / `GetExtendedUdpTable`

**Driver event log:** ETW events for every device open allowed or denied, every bind or connect redirected, every process assigned to a job.

**Views:**

- Device tree (controllers → hubs → devices) with drag-and-drop of single HIDs or whole hubs onto seats
- Assigned vs seen per seat, side by side, leaks highlighted in red
- Live input stream per device, and an input heatmap
- Global object list with owner seat and conflicts
- Network view: seat → IP → bound ports
- Sharing-mode editor per device (broadcast, KVM, split keys, split-screen layout, audio mix)
- Pairing flow: "press a key on the device for this seat"

**Process model:** the frontend is a client of the service over a named pipe, so it can restart freely or run on another machine.

## Disable, revert, signing and risks

Disabling returns the PC to normal use; only the seat user accounts and their profiles remain.

- **Dormant drivers:** filters stay installed but pass everything through when the service is stopped or has no config. A full uninstall removes them.
- **Change journal:** every registry or system change is journalled and rolled back on disable.
- **No system file patches** (no termsrv.dll edits).
- **Config** lives in ProgramData; seat accounts (e.g. seat1–seat4) keep their own profiles, Steam logins and settings.

**Driver signing:** test-signing mode for development. Release needs an EV code-signing certificate and Microsoft attestation signing.

**Risks:**

| Risk | Impact | Mitigation |
| --- | --- | --- |
| Anti-cheat refuses test signing, injection or virtual devices | Some games unusable in some modes | Properly signed drivers; passthrough mode; hooks opt-in per game |
| Extra interactive sessions on client Windows | Hardest technical piece | Prototype session creation first |
| Windows licensing for concurrent users on Home/Pro | Legal exposure | Check terms before distributing |
| Undocumented APIs (audio routing, silos) | Break on Windows updates | Prefer documented paths; isolate behind interfaces |
| Kernel driver bugs | Bluescreens | Test VM with kernel debugger; Driver Verifier |

## Proposed milestones and open questions

Start with input isolation: it fixes the pinning problem and the rest of the design depends on it. No dates set yet.

1. **Dev setup:** VS + WDK, test-signing VM with kernel debugger, repo layout (src/drivers/, src/service/, src/agent/, src/app/).
2. **Input prototype:** kbdclass/mouclass filter that tags packets by device, plus a raw-input logger per session to verify.
3. **Device-access filter:** deny opens by session ID; hide devices from other seats' enumeration.
4. **Session creation:** second interactive session with auto-logon via credential provider.
5. **Service + ImGui frontend:** device database (serial / location path), routing table, named-pipe IPC, device tree with drag-and-drop.
6. **Virtual input devices:** VHF keyboard/mouse and virtual gamepads; sharing modes (broadcast, KVM, split keys).
7. **Display:** IddCx virtual monitors, compositor (dedicated, KVM, split-screen, windowed test mode).
8. **Audio:** per-seat virtual endpoints and mixer.
9. **Network:** WFP bind/connect redirect by user SID; per-seat IPs or vNICs.
10. **Objects, CPU, GPU:** Global\\ renaming hooks, job objects, GPU preference + DXGI hook.
11. **Revert and packaging:** dormant mode, change journal, signed release.

**Open questions:**

- [ ] Our own session type (as ASTER) or RDP loopback for extra sessions?
- [ ] Target Windows editions: Windows 10, 11, or both?
- [ ] Several static IPs on one adapter, or one vNIC per seat?
- [ ] Which games form the test set (raw input, DirectInput, XInput, LAN broadcast)?

## Ideas (backlog)

Not planned yet; kept so they are not lost. The goal stays LAN parties: an idea belongs here if it makes a LAN party easier, not because Splitseat could do it.

### Seats played over the network (Sunshine / Moonlight)

**The idea:** a player brings a laptop instead of a keyboard, mouse and screen. Moonlight on the laptop connects to a seat on the Splitseat PC over wired LAN. The seat's picture streams to the laptop, and the laptop's keyboard, mouse and pad drive that seat. The seat may also be invisible: on no monitor at all, only streamed.

Example: four players on their own laptops, each streaming one seat. The TV shows all four seats in quadrants (the compositor's split-screen), so the team and spectators see every view. Weak laptops play games the one strong PC renders.

**First test:** run Sunshine inside a seat session and connect Moonlight to it.
- Capture: does Sunshine's capture (Desktop Duplication / Windows.Graphics.Capture) work on a seat's display? That display is our IddCx monitor in a non-console session, and Desktop Duplication has been picky about non-console sessions.
- Keyboard and mouse: Sunshine injects them with SendInput in its own session. That should land in the right seat with no routing work.
- Controllers: Sunshine creates virtual pads (ViGEm) machine-wide. Splitseat would have to assign each new virtual pad to its seat (the access filter already does this for physical pads).
- Several Sunshine instances on one PC: each needs its own ports and its own pairing state.

**If it works, the better long-term shape:** the compositor already receives every seat's frames (seatframes.h). Splitseat could encode and stream those itself, speaking the Moonlight protocol or its own, without running a Sunshine per seat. One process would then own every stream and know which seat each one is, and input could go straight into the seat's virtual keyboard, mouse and pads (vinput), so no SendInput or ViGEm is needed.

**Costs:**
- Bandwidth is the small part. Wired gigabit carries several 1080p60 streams at 20-50 Mbit/s each.
- The real limits are the encoder and the GPU. NVIDIA caps concurrent NVENC sessions on consumer cards, and every stream encodes on the same GPU that renders every seat's game. Mixing a few low-bitrate H.264/HEVC streams with one higher-quality stream fits that.
- PyroWave (https://github.com/Themaister/pyrowave) is a GPU wavelet codec built for very low latency at high bandwidth on a LAN. It could be the codec for the one "main" stream, but it has no Moonlight client, so it means a client of our own. Worth a look after the Sunshine test, not before.

### Per-game profiles, and one install for every seat (compared with Nucleus Co-op)

Nucleus Co-op runs several copies of a game in one Windows session. That needs per-game handlers: hooks, renamed mutexes, input and window juggling, and a "copy" of the game folder made of symlinks, so each instance has its own writable files.

Splitseat starts from separate Windows sessions and accounts, so most of that comes free:
- every seat has its own AppData, HKCU registry, Local\ objects, window station, input and audio;
- many games run in several seats from one install with nothing extra.

What is left for a profile to cover:
- **Global\ objects** some games use as "already running" locks (the agent's opt-in renaming hook, already in the plan above).
- **Files the game writes into its own install folder** (saves, configs, logs, lock files). Answer: Nucleus's trick, automated. A per-seat folder that mirrors the install with hard links (same volume, no admin, no extra disk) or symlinks (the service is SYSTEM, so creating them is no problem). Only the files the game writes are real per-seat copies, so no second physical install. The profile lists which files to copy.
- **Per-seat launch**: arguments, player name, ports, which seat's folder to start.
- **Launchers that allow one copy per PC** (Steam already handled by SteamGuard; others case by case).

A profile would be a small declarative file per game, not code. It would hold: copied files, Global\ names to rename, launch command per seat, and notes. Splitseat applies it when a seat starts that game. Start with the games the user actually plays, one at a time, and only add a profile when a game needs one.
