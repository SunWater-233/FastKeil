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

# ---------------------------------------------------------------------------
# Layer 1: Keil-version-agnostic Core Engine + UI Assist (static library)
# Intentionally does NOT include src/abi so core code cannot couple to any
# Keil binary struct layout.
# ---------------------------------------------------------------------------
add_library(FastKeil.ClangdBridge.Core STATIC
    src/core/encoding.cpp
    src/core/mini_json.cpp
    src/core/config.cpp
    src/core/clangd_client.cpp
    src/core/completion_service.cpp
    src/core/syntax_service.cpp
    src/core/bridge_engine.cpp
    src/ui/scintilla_bridge.cpp
    src/ui/editor_assist.cpp
)

target_include_directories(FastKeil.ClangdBridge.Core PUBLIC
    src/core
    src/ui
)
target_compile_definitions(FastKeil.ClangdBridge.Core PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    _CRT_SECURE_NO_WARNINGS
    _ITERATOR_DEBUG_LEVEL=0
)
target_compile_options(FastKeil.ClangdBridge.Core PUBLIC
    /W4
    /utf-8
    /EHsc
    /Zc:__cplusplus
)
target_link_libraries(FastKeil.ClangdBridge.Core PUBLIC
    kernel32
    user32
    advapi32
    shlwapi
)

# ---------------------------------------------------------------------------
# Layer 2: Keil ABI Adapter & DLL Exports (shared library)
# ---------------------------------------------------------------------------
add_library(FastKeil.ClangdBridge SHARED
    src/abi/keil_version.cpp
    src/abi/abi_v543.cpp
    src/abi/exports.cpp
    src/version.rc
    FastKeil.ClangdBridge.def
)

target_include_directories(FastKeil.ClangdBridge PRIVATE src/abi)
target_link_libraries(FastKeil.ClangdBridge PRIVATE
    FastKeil.ClangdBridge.Core
    version
)

# ---------------------------------------------------------------------------
# Unit & End-to-End Integration Tests
# ---------------------------------------------------------------------------
add_executable(bridge_test
    tests/bridge_test.cpp
    src/abi/keil_version.cpp
    src/abi/abi_v543.cpp
)
target_include_directories(bridge_test PRIVATE src/abi)
target_link_libraries(bridge_test PRIVATE
    FastKeil.ClangdBridge.Core
    version
)
add_dependencies(bridge_test FastKeil.ClangdBridge)
