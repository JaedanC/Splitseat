# Splitseat credential provider: unlocks a seat session the service has just put back (credprov.cpp).
add_library(multiseat_credprov SHARED credprov.cpp credprov.def)
target_link_libraries(multiseat_credprov PRIVATE multiseat_core ole32 advapi32 secur32)
set_target_properties(multiseat_credprov PROPERTIES
  OUTPUT_NAME "MultiseatCredProv"
  FOLDER "provider")
