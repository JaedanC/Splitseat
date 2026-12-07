# service/ — session-0 Multiseat service

Not started (milestone 5). Responsibilities, per the design notes:

- Device database keyed by serial number or USB location path (prefix match = hub inheritance).
- Routing table: physical device → one or more seats' virtual devices; sharing modes.
- Hot reassignment via `CM_Register_Notification`.
- Seat session creation (custom session type or RDP loopback, still an open question) and credential-provider auto-logon.
- Pushes policy to drivers over IOCTLs; journals every system change so disabling the service rolls it back.
- Named-pipe server at `multiseat::kServicePipeName` (`shared/include/multiseat/protocol.h`) for the frontend.
