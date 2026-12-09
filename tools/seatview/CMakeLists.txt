# MultiseatSeatView.exe: the compositor (first cut). Shows seat sessions' frames, published by
# the MultiseatSeatDisplay driver as shared textures, in windows or full screen on a monitor.
add_executable(multiseat_seatview main.cpp)
target_include_directories(multiseat_seatview PRIVATE ${CMAKE_SOURCE_DIR}/shared/include)
target_link_libraries(multiseat_seatview PRIVATE d3d11 dxgi d3dcompiler user32)
set_target_properties(multiseat_seatview PROPERTIES
  OUTPUT_NAME "MultiseatSeatView"
  FOLDER "tools")
