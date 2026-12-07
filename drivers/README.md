# drivers/ — kernel and UMDF drivers

Not started. Needs the WDK and a test-signing VM with a kernel debugger (milestone 1).

| Driver | Kind | Milestone |
| --- | --- | --- |
| Input filter (kbdclass / mouclass / HID upper filter; Interception as reference) | KMDF | 2 |
| Device-access filter (deny IRP_MJ_CREATE by `IoGetRequestorSessionId`, hide from enumeration) | KMDF | 3 |
| Virtual keyboard/mouse (VHF) and gamepad bus (ViGEm-style) | KMDF | 6 |
| Virtual display (IddCx) | UMDF | 7 |
| Virtual audio endpoint (PortCls) | KMDF | 8 |
| WFP callout: ALE bind/connect redirect by user SID | KMDF | 9 |
| Process-creation callback for per-seat job objects (optional) | KMDF | 10 |

Filters stay dormant (pass-through) whenever the service is stopped or has no config.
