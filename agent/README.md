# agent/ — per-seat agent

Not started (milestone 5 for the probe, 10 for hooks). One instance runs inside each seat session:

- Ground-truth probe: Raw Input device list, SetupDi/CM enumeration, XInput slots, DXGI adapters/outputs,
  audio endpoints, session object namespace, bound sockets. Reports to the service for the frontend's
  "Assigned vs Seen" view. The frontend's `probe_*.cpp` files are the starting point.
- Opt-in per-game hooks: `Global\` object renaming, DXGI adapter reordering.
