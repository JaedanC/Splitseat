# MultiseatVInputCtl.exe: installs and drives the virtual keyboard/mouse driver.
add_executable(multiseat_vinputctl main.cpp)
target_include_directories(multiseat_vinputctl PRIVATE ${CMAKE_SOURCE_DIR}/shared/include)
target_link_libraries(multiseat_vinputctl PRIVATE setupapi newdev cfgmgr32)
set_target_properties(multiseat_vinputctl PROPERTIES
  OUTPUT_NAME "MultiseatVInputCtl"
  FOLDER "tools")
