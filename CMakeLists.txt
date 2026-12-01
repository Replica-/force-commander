cmake_minimum_required(VERSION 3.20)
project(forcecommander_wrapper LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "Build 32-bit (x86): the game is a 32-bit process. Use the x86 preset.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT so the launcher runs without a VC++ redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(FCLauncher WIN32
  src/launcher/main.cpp
  src/launcher/core.cpp
  src/launcher/gui.cpp
  src/launcher/launcher.h
  src/launcher/FCLauncher.manifest)
target_compile_definitions(FCLauncher PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
target_compile_options(FCLauncher PRIVATE /W4 /utf-8)
target_link_libraries(FCLauncher PRIVATE shell32 comctl32 ole32 uuid)

# fcfix.dll: loaded into focom.exe by the launcher.
add_library(fcfix SHARED src/fcfix/fcfix.cpp)
target_compile_definitions(fcfix PRIVATE _CRT_SECURE_NO_WARNINGS)
target_compile_options(fcfix PRIVATE /W4 /utf-8)
target_link_libraries(fcfix PRIVATE dxguid winmm ole32 dxgi windowscodecs)
