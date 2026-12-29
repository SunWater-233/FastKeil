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
    src/ui/snippets.cpp
    src/ui/editor_assist.cpp
    src/ui/ui_dispatcher.cpp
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
# Keep the original index provider allowlist in sync with SwitchClangd.ps1.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/keil-manifest.json")
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/keil-manifest.json" KEIL_MANIFEST)
configure_file(src/abi/manifest.h.in generated/manifest.h @ONLY)

add_library(keil_abi STATIC
    src/abi/keil_version.cpp
    src/abi/abi_v543.cpp
    src/abi/index_provider.cpp
)
target_include_directories(keil_abi PUBLIC src/abi)
target_link_libraries(keil_abi PUBLIC FastKeil.ClangdBridge.Core version crypt32)

add_library(FastKeil.ClangdBridge SHARED
    src/abi/exports.cpp
    src/version.rc
    FastKeil.ClangdBridge.def
)

# Ship the editable JSON as a resource so a standalone DLL can seed the user's file.
set_property(SOURCE src/version.rc APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/snippets.json")
target_include_directories(FastKeil.ClangdBridge PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated" "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(FastKeil.ClangdBridge PRIVATE keil_abi)

include(CTest)
if(NOT BUILD_TESTING)
    return()
endif()

add_executable(bridge_test tests/bridge_test.cpp)
target_link_libraries(bridge_test PRIVATE keil_abi)
add_dependencies(bridge_test FastKeil.ClangdBridge)

add_executable(bridge_regression tests/regression_test.cpp)
target_include_directories(bridge_regression PRIVATE src/abi)
target_link_libraries(bridge_regression PRIVATE FastKeil.ClangdBridge.Core)
add_dependencies(bridge_regression FastKeil.ClangdBridge)
foreach(test IN ITEMS bridge_test bridge_regression)
    set(scratch "${CMAKE_CURRENT_BINARY_DIR}/scratch/${test}")
    file(MAKE_DIRECTORY "${scratch}")
    add_test(NAME ${test} COMMAND ${test})
    set_tests_properties(${test} PROPERTIES TIMEOUT 60 WORKING_DIRECTORY "${scratch}"
        ENVIRONMENT "LOCALAPPDATA=${scratch};TEMP=${scratch};TMP=${scratch};FASTKEIL_KEIL_ABI=auto")
endforeach()

# Exercise the 5.33 adapter with no optional editor hooks installed.
set(no_hooks "${CMAKE_CURRENT_BINARY_DIR}/scratch/bridge_v533")
file(MAKE_DIRECTORY "${no_hooks}/FastKeil")
file(WRITE "${no_hooks}/FastKeil/clangd-bridge.ini"
    "log_level=2\nsnippets_enabled=0\nauto_retrigger_completion=0\nauto_function_parens=0\n")
add_test(NAME bridge_v533 COMMAND bridge_regression)
set_tests_properties(bridge_v533 PROPERTIES TIMEOUT 60 WORKING_DIRECTORY "${no_hooks}"
    ENVIRONMENT "LOCALAPPDATA=${no_hooks};TEMP=${no_hooks};TMP=${no_hooks};FASTKEIL_KEIL_ABI=v533;FASTKEIL_TEST_NO_HOOKS=1")

# Exercise the production forwarding path in isolation. The mock's hash and both
# DLLs live in a separate test directory, never in the deployable bridge.
set(fixture "${CMAKE_CURRENT_BINARY_DIR}/index-fixture")
add_library(index_mock SHARED tests/index_fixture.cpp)
set_target_properties(index_mock PROPERTIES OUTPUT_NAME "UVAC.Original" RUNTIME_OUTPUT_DIRECTORY "${fixture}")
set(header "${fixture}/$<CONFIG>/manifest.h")
add_custom_command(OUTPUT "${header}"
    COMMAND "${CMAKE_COMMAND}" "-DPROVIDER=$<TARGET_FILE:index_mock>" "-DHEADER=${header}"
            "-DTEMPLATE=${CMAKE_CURRENT_SOURCE_DIR}/src/abi/manifest.h.in"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/fixture_manifest.cmake"
    DEPENDS index_mock tests/fixture_manifest.cmake src/abi/manifest.h.in VERBATIM)
add_library(index_bridge SHARED src/abi/exports.cpp FastKeil.ClangdBridge.def "${header}")
target_include_directories(index_bridge PRIVATE "${fixture}/$<CONFIG>")
target_link_libraries(index_bridge PRIVATE keil_abi)
set_target_properties(index_bridge PROPERTIES OUTPUT_NAME "UVAC" RUNTIME_OUTPUT_DIRECTORY "${fixture}")
add_executable(index_test tests/index_test.cpp)
target_link_libraries(index_test PRIVATE index_bridge)
set_target_properties(index_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${fixture}")
add_test(NAME index_forward COMMAND index_test)
add_test(NAME index_reject COMMAND index_test reject)
set_tests_properties(index_forward index_reject PROPERTIES TIMEOUT 30
    ENVIRONMENT "LOCALAPPDATA=${fixture};FASTKEIL_KEIL_ABI=auto")
set_property(TEST index_reject APPEND PROPERTY ENVIRONMENT "FASTKEIL_KEIL_ABI=v533")
