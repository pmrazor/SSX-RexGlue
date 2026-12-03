# ssx - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(ssx LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Sources
set(SSX_SOURCES
    src/main.cpp
    src/overrides.cpp
    src/auto_driver.cpp
    src/d3d_trace.cpp
    src/crash_handler.cpp
    src/native_renderer/native_graphics_system.cpp
    src/native_renderer/native_renderer.cpp
    src/native_renderer/native_renderer_draw.cpp
    src/native_renderer/gpu_timer.cpp
    src/native_renderer/state_decoder.cpp
    src/native_renderer/buffer_manager.cpp
    src/native_renderer/render_target_manager.cpp
    src/native_renderer/pipeline_cache.cpp
    src/native_renderer/texture_manager.cpp
    src/native_renderer/shader_manager.cpp
    src/native_renderer/shader_storage.cpp
    src/native_renderer/d3d_hooks.cpp
)

if(WIN32)
    add_executable(ssx WIN32 ${SSX_SOURCES})
else()
    add_executable(ssx ${SSX_SOURCES})
endif()

rexglue_setup_target(ssx GPU_PLUGINS xenos)
target_link_libraries(ssx PRIVATE rex::shader)

# Release builds on Windows emit a PDB (line tables only) so crash offsets in
# ssx_crash.txt can be symbolized with llvm-symbolizer.
if(WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(ssx PRIVATE $<$<CONFIG:Release>:-gline-tables-only -gcodeview>)
    target_link_options(ssx PRIVATE $<$<CONFIG:Release>:LINKER:/DEBUG>)
endif()

# rex/ui/renderdoc_api.h (pulled in by rex/ui/vulkan/*.h) includes <renderdoc_app.h>,
# which the SDK installs under include/renderdoc.
get_target_property(SSX_REX_INCLUDES rex::runtime INTERFACE_INCLUDE_DIRECTORIES)
foreach(inc IN LISTS SSX_REX_INCLUDES)
    if(EXISTS "${inc}/renderdoc/renderdoc_app.h")
        target_include_directories(ssx PRIVATE "${inc}/renderdoc")
    endif()
endforeach()

# One function with ~110k registration calls: optimizing it takes Apple clang
# far longer than the rest of the build combined, and it only runs once.
if(NOT WIN32)
    # The precompiled header is built with optimization, which clang refuses
    # to mix with -O0 (__OPTIMIZE__ differs), so this file goes without it.
    set_property(SOURCE generated/default/ssx_register.cpp APPEND PROPERTY COMPILE_OPTIONS -O0)
    set_property(SOURCE generated/default/ssx_register.cpp PROPERTY SKIP_PRECOMPILE_HEADERS ON)
    # On ARM64, -O0 uses GlobalISel, which also stalls on this function.
    if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64")
        set_property(SOURCE generated/default/ssx_register.cpp APPEND PROPERTY COMPILE_OPTIONS
                     -fno-global-isel)
    endif()
endif()
