# Research spike: Remote Desktop protocol provider (see protocol.cpp, README.md).
add_library(multiseat_protocol_spike SHARED protocol.cpp protocol.def)
target_link_libraries(multiseat_protocol_spike PRIVATE multiseat_core ole32 advapi32 crypt32 setupapi cfgmgr32)
set_target_properties(multiseat_protocol_spike PROPERTIES
  OUTPUT_NAME "MultiseatProtocol"
  FOLDER "provider")
