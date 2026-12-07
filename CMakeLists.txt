cmake_minimum_required(VERSION 3.25)
project(Multiseat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(NOT WIN32)
  message(FATAL_ERROR "Multiseat targets Windows only.")
endif()

add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
if(MSVC)
  add_compile_options(/utf-8 /permissive- /W4 /MP)
  # Full PDBs in Release too, so crash call stacks and dumps from either
  # configuration resolve to source lines. /OPT keeps Release binaries lean
  # despite /DEBUG.
  set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT ProgramDatabase)
  add_link_options(/DEBUG "$<$<CONFIG:Release>:/OPT:REF>" "$<$<CONFIG:Release>:/OPT:ICF>")
endif()

# Visual Studio solution: group helper targets, start the frontend on F5.
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set_property(DIRECTORY ${CMAKE_SOURCE_DIR} PROPERTY VS_STARTUP_PROJECT multiseat_frontend)

# Dear ImGui (docking branch, git submodule)
set(IMGUI_DIR ${CMAKE_SOURCE_DIR}/third_party/imgui)
if(NOT EXISTS ${IMGUI_DIR}/imgui.h)
  message(FATAL_ERROR "ImGui submodule missing. Run: git submodule update --init --recursive")
endif()
add_library(imgui STATIC
  ${IMGUI_DIR}/imgui.cpp
  ${IMGUI_DIR}/imgui_demo.cpp
  ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp
  ${IMGUI_DIR}/imgui_widgets.cpp
  ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
  ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
if(MSVC)
  target_compile_options(imgui PRIVATE /W0)
endif()
set_target_properties(imgui PROPERTIES FOLDER "third_party")

# Shared headers (IPC protocol, common types) used by service, agent and frontend.
add_library(multiseat_shared INTERFACE)
target_include_directories(multiseat_shared INTERFACE ${CMAKE_SOURCE_DIR}/shared/include)

add_subdirectory(frontend)
# service/, agent/ and drivers/ are added as their milestones land (see their READMEs).
