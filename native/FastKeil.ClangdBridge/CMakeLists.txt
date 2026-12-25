cmake_minimum_required(VERSION 3.20)
project(FastKeilClangdBridge LANGUAGES CXX RC)

if(NOT MSVC)
    message(FATAL_ERROR "FastKeil.ClangdBridge must be built with 32-bit MSVC (/MT) to match UV4.exe STL ABI.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "FastKeil.ClangdBridge must be built for 32-bit x86 (pointer size must be 4 bytes).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Force static CRT (/MT) matching UV4.exe (MSVC 14.29 /MT, _ITERATOR_DEBUG_LEVEL=0)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

add_library(FastKeil.ClangdBridge SHARED
    src/encoding.cpp
    src/mini_json.cpp
    src/config.cpp
    src/clangd_client.cpp
    src/scintilla_bridge.cpp
    src/editor_assist.cpp
    src/completion_service.cpp
    src/syntax_service.cpp
    src/bridge.cpp
    src/version.rc
    FastKeil.ClangdBridge.def
)

target_include_directories(FastKeil.ClangdBridge PRIVATE src)
target_compile_definitions(FastKeil.ClangdBridge PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    _ITERATOR_DEBUG_LEVEL=0
)
target_compile_options(FastKeil.ClangdBridge PRIVATE
    /W4
    /utf-8
    /EHsc
    /Zc:__cplusplus
)
target_link_libraries(FastKeil.ClangdBridge PRIVATE
    kernel32
    user32
    advapi32
    shlwapi
)

add_executable(bridge_test
    tests/bridge_test.cpp
    src/encoding.cpp
    src/mini_json.cpp
    src/config.cpp
    src/scintilla_bridge.cpp
    src/editor_assist.cpp
    src/completion_service.cpp
)
target_include_directories(bridge_test PRIVATE src)
target_compile_definitions(bridge_test PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    _ITERATOR_DEBUG_LEVEL=0
)
target_compile_options(bridge_test PRIVATE /W4 /utf-8 /EHsc /Zc:__cplusplus)
target_link_libraries(bridge_test PRIVATE kernel32 user32 advapi32 shlwapi)
add_dependencies(bridge_test FastKeil.ClangdBridge)
