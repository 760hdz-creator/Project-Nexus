cmake_minimum_required(VERSION 3.20)
project(ProjectM VERSION 0.0.1 LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

set(PM_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(RECOMP_ROOT "${PM_ROOT}/recomp")
set(GENERATED "${PM_ROOT}/generated")

# Portable baseline (no -march): generated code must also build for ARM64 later.
add_compile_options(-fno-strict-aliasing /fp:strict /Zi)
add_link_options(/DEBUG)

# Recompiled Broadway code (recomp/ output from config/brawl_config.toml).
file(GLOB PM_PPC_SOURCES CONFIGURE_DEPENDS "${GENERATED}/ppc_recomp.*.cpp")
add_library(brawl_ppc STATIC ${PM_PPC_SOURCES} "${GENERATED}/ppc_func_mapping.cpp")
target_include_directories(brawl_ppc PUBLIC "${GENERATED}" "${RECOMP_ROOT}/thirdparty/simde")
target_precompile_headers(brawl_ppc PRIVATE "${GENERATED}/ppc_recomp_shared.h")
target_compile_options(brawl_ppc PRIVATE -Wno-unused-label -Wno-unused-variable)
target_compile_definitions(brawl_ppc PRIVATE PPC_GUEST_TIMEBASE) # mftb = Wii 60.75 MHz timebase (src/timebase.cpp)

# Unit tests (ctest)
enable_testing()
add_executable(test_broadway tests/test_broadway.cpp)
target_include_directories(test_broadway PRIVATE "${GENERATED}" "${RECOMP_ROOT}/XenonUtils" "${RECOMP_ROOT}/thirdparty/simde")
add_test(NAME broadway COMMAND test_broadway)

# Runtime executable
file(GLOB PM_HLE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/hle/*.cpp")
add_executable(projectm src/main.cpp src/memory.cpp src/loader.cpp src/timebase.cpp src/guest_call.cpp src/scheduler.cpp ${PM_HLE_SOURCES}
    src/audio/axdsp.cpp src/audio/audio_out_win.cpp)
target_include_directories(projectm PRIVATE src)
target_link_libraries(projectm PRIVATE brawl_ppc winmm)
target_precompile_headers(projectm PRIVATE "${GENERATED}/ppc_recomp_shared.h")
