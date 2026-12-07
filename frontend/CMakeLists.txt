add_executable(multiseat_frontend WIN32
  src/main.cpp
  src/app.cpp
  src/app_devices.cpp
  src/app_network.cpp
  src/app_config.cpp
  src/app_identify.cpp
  src/audio_probe.cpp
  src/probe_devices.cpp
  src/probe_rawinput.cpp
  src/probe_system.cpp
  src/service_client.cpp)
target_link_libraries(multiseat_frontend PRIVATE imgui multiseat_shared
  d3d11 dxgi ole32 setupapi cfgmgr32 wtsapi32 iphlpapi ws2_32 ntdll)
set_target_properties(multiseat_frontend PROPERTIES
  OUTPUT_NAME "MultiseatFrontend"
  FOLDER "frontend"
  # Run from the exe's folder so multiseat_frontend.ini lands beside it.
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:multiseat_frontend>")
