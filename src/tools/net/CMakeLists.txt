# MultiseatNetCtl.exe: drives the seat network address driver (drivers/net) and probes sockets.
add_executable(multiseat_netctl main.cpp)
target_link_libraries(multiseat_netctl PRIVATE multiseat_core ws2_32)
set_target_properties(multiseat_netctl PROPERTIES
  OUTPUT_NAME "MultiseatNetCtl"
  FOLDER "tools")
