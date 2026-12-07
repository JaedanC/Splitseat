# multiseat_probes: device tree, sessions, network, monitors, named objects.
# The frontend uses them for machine-wide views; the agent for seat ground truth.
add_library(multiseat_probes STATIC
  src/probe_devices.cpp
  src/probe_system.cpp)
target_include_directories(multiseat_probes PUBLIC include)
target_link_libraries(multiseat_probes PUBLIC multiseat_core
  ole32 setupapi cfgmgr32 wtsapi32 iphlpapi ws2_32)
set_target_properties(multiseat_probes PROPERTIES FOLDER "libs")
