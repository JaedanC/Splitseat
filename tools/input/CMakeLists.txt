# MultiseatInputCtl.exe: installs and drives the input filter / router.
add_executable(multiseat_inputctl main.cpp)
target_link_libraries(multiseat_inputctl PRIVATE multiseat_core setupapi cfgmgr32 advapi32)
set_target_properties(multiseat_inputctl PROPERTIES
  OUTPUT_NAME "MultiseatInputCtl"
  FOLDER "tools")
