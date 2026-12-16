# =============================================================================
# HiveShock for Dusklight
#
#   cmake -B build -S .
#   cmake --build build --config Release --target hiveshock_package
#
# Output: build/mods/hiveshock.dusk
#
# The SDK is fetched automatically (see cmake/FetchDusklight.cmake). To build against a
# local Dusklight checkout instead:  cmake -B build -S . -DDUSKLIGHT_DIR=D:/path/to/dusklight
# =============================================================================
cmake_minimum_required(VERSION 3.25)

# macOS: oldest version the mod loads on — same as Dusklight's own macOS build. Must be set
# before project(). Ignored on other platforms.
set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version (matches Dusklight)")

project(hiveshock CXX)

# Dusklight commit this mod is built and tested against (v2.0.0).
# The mod reads game structs directly, so keep this in step with the Dusklight you run.
if (NOT DUSKLIGHT_VERSION)
    set(DUSKLIGHT_VERSION "e9b120544cb75e81b5aa36777f1688fa61f2d9e8")
endif ()
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/FetchDusklight.cmake")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_subdirectory("${DUSKLIGHT_DIR}/sdk" dusklight-sdk EXCLUDE_FROM_ALL)

add_mod(hiveshock
    FEATURES game fmt
    SOURCES
        src/mod.cpp
        src/net_bridge.cpp
        src/effects.cpp
        src/settings.cpp
        src/menu.cpp
    MOD_JSON mod.json
    RES_DIR res
)

# The version lives in mod.json only.
file(READ mod.json _mod_json)
string(JSON _mod_version GET "${_mod_json}" version)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS mod.json)
target_compile_definitions(hiveshock PRIVATE HIVESHOCK_VERSION="${_mod_version}")

# Engine-free tests:  cmake --build build --target hiveshock_tests && build/hiveshock_tests
add_executable(hiveshock_tests EXCLUDE_FROM_ALL tests/admission_test.cpp)
target_compile_features(hiveshock_tests PRIVATE cxx_std_20)

# Platform-specific link libraries for the TCP networking module.
if (WIN32)
    target_link_libraries(hiveshock PRIVATE Ws2_32 Iphlpapi)
endif ()
