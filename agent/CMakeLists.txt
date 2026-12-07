add_executable(multiseat_agent
  src/main.cpp
  src/ground_truth.cpp)
target_link_libraries(multiseat_agent PRIVATE multiseat_core multiseat_probes
  setupapi ole32 dxgi xinput)
set_target_properties(multiseat_agent PROPERTIES
  OUTPUT_NAME "MultiseatAgent"
  FOLDER "agent"
  VS_DEBUGGER_WORKING_DIRECTORY "$<TARGET_FILE_DIR:multiseat_agent>")
