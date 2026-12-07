# companion: drive a second panel through a DRM lease (see include/companion.h).
cmake_minimum_required(VERSION 3.16)
project(companion LANGUAGES C CXX)

find_package(PkgConfig REQUIRED)
pkg_check_modules(COMPANION_DEPS REQUIRED IMPORTED_TARGET wayland-client libdrm gbm egl glesv2)
pkg_get_variable(COMPANION_WAYLAND_SCANNER wayland-scanner wayland_scanner)
if (NOT COMPANION_WAYLAND_SCANNER)
    find_program(COMPANION_WAYLAND_SCANNER wayland-scanner REQUIRED)
endif()

set(COMPANION_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/protocol")
file(MAKE_DIRECTORY "${COMPANION_GEN_DIR}")
set(COMPANION_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocol/drm-lease-v1.xml")
add_custom_command(
    OUTPUT "${COMPANION_GEN_DIR}/drm-lease-v1-client-protocol.h"
           "${COMPANION_GEN_DIR}/drm-lease-v1-protocol.c"
    COMMAND "${COMPANION_WAYLAND_SCANNER}" client-header "${COMPANION_XML}"
            "${COMPANION_GEN_DIR}/drm-lease-v1-client-protocol.h"
    COMMAND "${COMPANION_WAYLAND_SCANNER}" private-code "${COMPANION_XML}"
            "${COMPANION_GEN_DIR}/drm-lease-v1-protocol.c"
    DEPENDS "${COMPANION_XML}"
    VERBATIM
)

add_library(companion STATIC
    src/companion.cpp
    src/lease_client.cpp
    src/touch.cpp
    src/log.cpp
    "${COMPANION_GEN_DIR}/drm-lease-v1-protocol.c"
    "${COMPANION_GEN_DIR}/drm-lease-v1-client-protocol.h"
)
target_compile_features(companion PRIVATE cxx_std_17)
set_target_properties(companion PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden C_VISIBILITY_PRESET hidden)
target_include_directories(companion PUBLIC include PRIVATE src "${COMPANION_GEN_DIR}")
find_package(Threads REQUIRED)
target_link_libraries(companion PRIVATE PkgConfig::COMPANION_DEPS Threads::Threads)

# Small standalone test: draws a moving pattern and prints touches.
option(COMPANION_BUILD_DEMO "Build companion-demo" ON)
if (COMPANION_BUILD_DEMO)
    add_executable(companion-demo demo/demo.c)
    target_link_libraries(companion-demo PRIVATE companion PkgConfig::COMPANION_DEPS Threads::Threads)
    set_target_properties(companion-demo PROPERTIES LINKER_LANGUAGE CXX)
endif()
