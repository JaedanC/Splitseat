# MultiseatPadView.exe ("Splitseat Controller Test"): what controllers a session sees (no admin needed).
add_executable(multiseat_padview WIN32 main.cpp padview.rc)
target_link_libraries(multiseat_padview PRIVATE imgui multiseat_core d3d11 dxgi hid setupapi wtsapi32)
set_target_properties(multiseat_padview PROPERTIES
  OUTPUT_NAME "MultiseatPadView"
  FOLDER "tools")
