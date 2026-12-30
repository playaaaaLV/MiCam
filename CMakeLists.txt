cmake_minimum_required(VERSION 3.20)
project(MiCam LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(core STATIC src/util.cpp src/crypto.cpp src/cloud.cpp src/cs2.cpp src/session.cpp)
target_include_directories(core PUBLIC src)
target_compile_definitions(core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _WIN32_WINNT=0x0A00)
target_compile_options(core PUBLIC /utf-8 /W3 /permissive- /EHsc)
target_link_libraries(core PUBLIC ws2_32 iphlpapi winhttp bcrypt crypt32 shell32 ole32)

add_executable(MiCam WIN32 src/main.cpp res/app.rc res/app.manifest)
target_include_directories(MiCam PRIVATE third_party/webview2)
target_link_options(MiCam PRIVATE /MANIFESTUAC:NO)
target_link_libraries(MiCam PRIVATE core ${CMAKE_SOURCE_DIR}/third_party/webview2/WebView2LoaderStatic.lib
  dwmapi version advapi32 user32 gdi32 shlwapi)
add_custom_target(ui ALL COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/ui ${CMAKE_BINARY_DIR}/ui)

add_executable(tests tests/tests.cpp)
target_link_libraries(tests PRIVATE core)
