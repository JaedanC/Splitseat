# src/compositor/ — MultiseatCompositor

Puts the seats' screens on the console's physical monitors. Runs in the console session.

**Frames** come from the seat display driver (`src/drivers/seatdisplay`): every frame of a seat's
desktop is copied GPU to GPU into a ring of three shared textures and announced with an event
(`src/shared/include/multiseat/seatframes.h`). **Placement** comes from a `DisplayLayout`
(`src/shared/include/multiseat/display_layout.h`, the config's `[display]` section): a list of
views, back to front. A view shows one seat:

- in a rectangle of a monitor (fractions of the monitor, so it survives resolution changes):
  a borderless, topmost window; covering the whole monitor, Windows can scan it out directly;
- or in a normal framed window (test mode; moving it is reported back to the frontend).

Each view has a fit mode (letterbox, stretch, fill) and an optional KVM group (views in a
group share a place; only the group's active view is shown). A view with a fixed resolution
can keep that resolution's aspect ratio (`DisplayView::keepAspect`): the frontend's editor
keeps it while the view is resized (Shift does the same for any view), and a framed window
keeps it while its frame is dragged (`WM_SIZING`).

## Running: Splitseat on/off

Normally the frontend runs it. The **Splitseat: ON/OFF** switch in the frontend's menu bar:

- **On:** the service applies device routing and starts the seats' sessions; the compositor
  starts and shows the views.
- **Off:** seat sessions are signed out, drivers go back to pass-through, the compositor
  exits. Closing the frontend turns Splitseat off (it asks first if seats are running).

Nothing stays switched on: the service always starts **off** (so a restart gives a normal
PC), and the frontend starts the compositor with `--owner <its pid>`, so the views close by
themselves even if the frontend crashes. Safety while editing: the frontend stays above the
views (they are stacked just below its window; "Keep this window above the views"), and
**Ctrl+Alt+End** hides/shows every view from anywhere.

On its own:

```
MultiseatCompositor                      empty until a frontend connects
MultiseatCompositor --config x.mscfg     start with that config's seats and [display] layout
MultiseatCompositor --owner <pid>        exit when that process exits
```

Logs to the console and `%TEMP%\MultiseatCompositor.log`. One compositor per session (its
control pipe `\\.\pipe\MultiseatCompositor-<session>` is single-instance).
The shortcuts are not the compositor's: the input filter catches them on every filtered
keyboard (the frontend registers them too, for other keyboards) and the frontend tells the
compositor what to show. **Show/hide screens** (default Ctrl+Alt+PageUp) hides every view
(`CompositorHideViews`) so the Desktop underneath is visible; **next seat** (default
Ctrl+Alt+PageDown) moves the PC's own keyboard and mouse (`CompositorFocus`). Views marked
"only while this seat has the keyboard and mouse" are shown only then, and each KVM group shows
that seat's view. The Desktop (seat index 0) has no frames: views of it are never shown. **Ctrl+Alt+End** hides or
shows every view.

## How it draws (latency)

- One frame source per seat (shared by all views of that seat), opened on the adapter the
  frames live on; seats are found by their account (`SessionForAccount`).
- Each view is its own window + flip-model swap chain (FLIP_DISCARD, 2 buffers), at most one
  queued frame per device.
- A view is redrawn the moment its seat announces a frame; `Present` never blocks
  (`DXGI_PRESENT_DO_NOT_WAIT`): if a monitor is still busy, that view skips the frame, so one
  monitor never delays another and the newest frame always wins.
- Measured in the VM (Basic Render Driver): 58–62 fps, ~0.4 ms from the driver/test source
  publishing a frame to `Present`; a framed window composited by DWM shows fewer frames
  (skips) but the same latency.

Views without a picture show a dark tile with the seat's colour as border ("no signal": the
seat has a session but no frames; striped: no session).

## Control protocol (frontend <-> compositor)

`MsgType::CompositorLayout` (layout text + seat accounts), `CompositorKvmSwitch`,
`CompositorQuit`; the compositor sends `CompositorStatus` every 500 ms (per view: state,
session, frame size, fps, latency avg/max, drops, shown) and `CompositorWindowMoved`.

## Trying it without seats: Simulate seats

Tick **Simulate seats** in the Displays window: every seat N is then shown with an animated
test pattern from `src/tools/testsource` (MultiseatTestSource), published through exactly the
same path as the driver. The config is not changed. No drivers, services or elevation needed
(test sources use session-local object names). The pattern shows a sweeping bar
(smoothness/tearing) and a binary frame counter (drops). By hand:
`MultiseatTestSource N [WxH] [fps]` is shown for seats whose account is `test:N`.

## Seat monitors and native resolution

Each view shows one of its seat's monitors (`DisplayView::seatMonitor`): views of one seat
with different numbers extend its desktop across several monitors, views with the same number
mirror one. A seat monitor's resolution is native by default: the pixel size of the first view
showing it, so nothing is scaled (or a fixed resolution, scaled with the fit mode). The
compositor works out each seat's monitor list (`SeatMonitorSpecs`) and, once the layout has
been still for 0.6 s, asks the service to apply it (`MsgType::SetSeatMonitors`; the service
sends `IOCTL_MSSD_SET_MONITORS` to the seat's display). In the frontend, dropping a seat that
is already shown gives it a new monitor; a view's menu has "Shows seat monitor" and
"Resolution". While simulating, the test patterns are restarted at the seats' monitor sizes.

## Not yet

Launched by the service at sign-in (today: by the frontend); frame objects'
access limited to the compositor (today: interactive users); hardware cursor; tearing
(ALLOW_TEARING) for the very lowest latency on dedicated monitors; frames from a GPU other
than the monitor's (works through DWM, but with a cross-adapter copy).
