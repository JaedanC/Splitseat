# multiseat_core: protocol, wire encoding, pipe channel, config model, logging.
# Used by the service, the seat agent and the frontend.
add_library(multiseat_core STATIC
  src/config.cpp
  src/display_layout.cpp
  src/driver_report.cpp
  src/filter_clients.cpp
  src/hotkey.cpp
  src/log.cpp
  src/net_redirect.cpp
  src/own_network.cpp
  src/pipe.cpp
  src/snapshot.cpp
  src/strings.cpp
  src/vinput_client.cpp
  src/xusb.cpp)
target_include_directories(multiseat_core PUBLIC include)
target_link_libraries(multiseat_core PUBLIC advapi32 shell32 setupapi newdev cfgmgr32 wtsapi32 fwpuclnt ws2_32 rpcrt4 iphlpapi)
set_target_properties(multiseat_core PROPERTIES FOLDER "libs")
