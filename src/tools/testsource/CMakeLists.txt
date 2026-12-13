# MultiseatTestSource.exe: publishes an animated test pattern as a "seat" (account test:N), so
# the compositor and the frontend's Displays editor can be tried without drivers or seats.
add_executable(multiseat_testsource main.cpp)
target_include_directories(multiseat_testsource PRIVATE ${CMAKE_SOURCE_DIR}/src/shared/include)
target_link_libraries(multiseat_testsource PRIVATE d3d11 dxgi)
set_target_properties(multiseat_testsource PROPERTIES
  OUTPUT_NAME "MultiseatTestSource"
  FOLDER "tools")
