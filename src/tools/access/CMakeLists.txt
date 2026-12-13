# MultiseatAccessCtl.exe: installs and drives the device-access filter.
add_executable(multiseat_accessctl main.cpp)
target_link_libraries(multiseat_accessctl PRIVATE multiseat_core setupapi cfgmgr32 advapi32)
set_target_properties(multiseat_accessctl PROPERTIES
  OUTPUT_NAME "MultiseatAccessCtl"
  FOLDER "tools")
