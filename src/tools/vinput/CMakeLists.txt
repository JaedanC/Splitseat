# MultiseatVInputCtl.exe: installs and drives the virtual keyboard/mouse driver.
add_executable(multiseat_vinputctl main.cpp)
target_link_libraries(multiseat_vinputctl PRIVATE multiseat_core setupapi)
set_target_properties(multiseat_vinputctl PROPERTIES
  OUTPUT_NAME "MultiseatVInputCtl"
  FOLDER "tools")
