cmake_minimum_required(VERSION 3.25)
project(Multiseat LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(NOT WIN32)
  message(FATAL_ERROR "Splitseat targets Windows only.")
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

add_subdirectory(src/shared)        # multiseat_core: protocol, pipe, config, logging
add_subdirectory(src/shared/probes) # multiseat_probes: device/system probes
add_subdirectory(src/service)       # MultiseatService.exe (session 0, owns the pipe)
add_subdirectory(src/agent)         # MultiseatAgent.exe (one per seat session)
add_subdirectory(src/app)           # MultiseatFrontend.exe: the Splitseat app
add_subdirectory(src/compositor)    # MultiseatCompositor.exe (seat screens on the console's monitors)
add_subdirectory(src/credprov)      # MultiseatCredProv.dll (unlocks a seat session the service has put back)
add_subdirectory(src/provider)      # MultiseatProtocol.dll (seat session provider, loaded by Remote Desktop Services)
add_subdirectory(src/tools/vinput)  # MultiseatVInputCtl.exe (dev: virtual keyboard/mouse control)
add_subdirectory(src/tools/access)  # MultiseatAccessCtl.exe (dev: device-access filter control)
add_subdirectory(src/tools/input)   # MultiseatInputCtl.exe (dev: input filter / router control)
add_subdirectory(src/tools/net)     # MultiseatNetCtl.exe (dev: seat network addresses, socket probe)
add_subdirectory(src/tools/testsource) # MultiseatTestSource.exe (dev: synthetic seat screen, account test:N)
add_subdirectory(src/tools/padview) # MultiseatPadView.exe ("Splitseat Controller Test": what a session sees of its controllers)

# Kernel drivers are WDK MSBuild projects. They join the Visual Studio solution
# when the WDK is installed; with Ninja, build them via `python build.py`.
# km\ntddk.h ships only with the WDK (vhf.h alone is in the SDK's shared folder).
file(GLOB MULTISEAT_WDK_VHF "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/Include/*/km/ntddk.h")
if(MULTISEAT_WDK_VHF AND CMAKE_GENERATOR MATCHES "Visual Studio")
  file(GLOB MULTISEAT_DRIVER_PROJECTS "${CMAKE_SOURCE_DIR}/src/drivers/*/*.vcxproj")
  foreach(proj ${MULTISEAT_DRIVER_PROJECTS})
    get_filename_component(name ${proj} NAME_WE)
    include_external_msproject(${name} ${proj} TYPE 8BC9CEB8-8B4A-11D0-8D11-00A0C91BC942 PLATFORM x64)
    set_target_properties(${name} PROPERTIES FOLDER "drivers")
  endforeach()
elseif(NOT MULTISEAT_WDK_VHF)
  message(STATUS "WDK not found: drivers are skipped (see src/drivers/README.md)")
endif()
