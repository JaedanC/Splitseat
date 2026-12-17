add_executable(multiseat_service
  src/main.cpp
  src/server.cpp
  src/policy_engine.cpp
  src/seat_credentials.cpp
  src/steam_guard.cpp
  src/seat_audio.cpp
  src/seat_network.cpp
  src/seat_compartment.cpp
  src/gamepads.cpp)
target_link_libraries(multiseat_service PRIVATE multiseat_core multiseat_probes wtsapi32 setupapi cfgmgr32 netapi32 ole32 iphlpapi)
set_target_properties(multiseat_service PROPERTIES
  OUTPUT_NAME "MultiseatService"
  FOLDER "service"
  VS_DEBUGGER_COMMAND_ARGUMENTS "--console"
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:multiseat_service>")
