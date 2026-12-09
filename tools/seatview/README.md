# seatview/ — MultiseatSeatView (compositor, first cut)

Shows seat sessions' desktops on the console's monitors. The seat display driver
(`drivers/seatdisplay`) copies every frame, GPU to GPU, into a ring of three shared textures
and signals an event; this tool opens them on the same adapter, waits on the event and
presents the newest frame straight away (D3D11, flip-model swap chain). Contract:
`shared/include/multiseat/seatframes.h`.

```
MultiseatSeatView                 every seat session found, each in a window (test mode)
MultiseatSeatView 7               session 7 in a window
MultiseatSeatView 7@2             session 7 full screen on monitor 2 (borderless, topmost)
MultiseatSeatView --monitors      list monitors (numbers for @N)
```

Run it in the console session (it uses the console's desktop and monitors). Esc closes a
seat's window. The title shows frames per second, the time from the driver publishing a
frame to `Present` returning, and frames the driver dropped because the compositor was
still reading that texture. Windows only sends a seat frame when its desktop changes, so the
numbers mean something only while the seat is busy.

Measured in the VM (Basic Render Driver, seat busy scrolling a console): 58 fps, 0.2 ms
average / 0.3 ms max publish-to-present, no drops. In a window the console's DWM adds up to
one refresh; full screen on its own monitor the swap chain can be scanned out directly.

Not yet: launched by the service per seat/monitor assignment (today: by hand), KVM and
split-screen modes, the frame objects' access limited to the compositor's account (today:
interactive users), cross-adapter seats (frames must be on the adapter that drives the
monitor; the tool opens them on the driver's render adapter), hardware cursor (the seat's
cursor is drawn into its frames).
