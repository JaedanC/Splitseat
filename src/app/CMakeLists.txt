add_executable(multiseat_frontend WIN32
  src/main.cpp
  src/app.cpp
  src/app_devices.cpp
  src/app_displays.cpp
  src/app_network.cpp
  src/app_config.cpp
  src/app_identify.cpp
  src/app_service.cpp
  src/app_vinput.cpp
  src/app_applications.cpp
  src/app_room.cpp
  src/app_desks.cpp
  src/app_tiles.cpp
  src/app_inspector.cpp
  src/app_about.cpp
  src/view_notice.cpp
  src/audio_probe.cpp
  src/probe_rawinput.cpp
  src/screen_notice.cpp
  src/service_client.cpp
  src/frontend.rc)
target_link_libraries(multiseat_frontend PRIVATE imgui multiseat_core multiseat_probes
  d3d11 dxgi ole32 ntdll hid)
set_target_properties(multiseat_frontend PROPERTIES
  OUTPUT_NAME "MultiseatFrontend"
  FOLDER "frontend"
  # Run from the exe's folder so multiseat_frontend.ini lands beside it.
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:multiseat_frontend>")
