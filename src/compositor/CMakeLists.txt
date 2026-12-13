# MultiseatCompositor.exe: puts seats' screens (frames published by the MultiseatSeatDisplay
# driver as shared textures) on the console's monitors, following a DisplayLayout that the
# frontend edits live over the compositor's control pipe.
add_executable(multiseat_compositor compositor.cpp)
target_link_libraries(multiseat_compositor PRIVATE multiseat_core multiseat_probes d3d11 dxgi d3dcompiler user32 ole32 cfgmgr32)
set_target_properties(multiseat_compositor PROPERTIES
  OUTPUT_NAME "MultiseatCompositor"
  FOLDER "compositor")
