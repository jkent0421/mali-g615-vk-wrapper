cmake_minimum_required(VERSION 3.22.1)
project(mali_g615_vk_wrapper VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(BUILD_WRAPPER_SHARED "Build the Android Vulkan wrapper shared library" ON)
option(BUILD_HOST_TESTS "Build standalone host tests for the SPIR-V optimizer" OFF)

# Core SPIR-V optimizer library (platform-independent, zero external deps)
add_library(mali_spirv_opt STATIC
    src/spirv_optimizer.cpp
    src/config.cpp
)
target_include_directories(mali_spirv_opt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(mali_spirv_opt PRIVATE
    -Wall -Wextra -Wpedantic -O3
)

if(ANDROID)
    target_compile_definitions(mali_spirv_opt PUBLIC MALI_PLATFORM_ANDROID=1)
    # Tune for Poco X6 Pro 5G (Dimensity 8300-Ultra: Cortex-A715 / A510, ARMv9)
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        target_compile_options(mali_spirv_opt PRIVATE -march=armv8.2-a+fp16+dotprod)
    endif()
endif()

if(BUILD_WRAPPER_SHARED AND ANDROID)
    add_library(vulkan_mali_g615 SHARED
        src/vulkan_wrapper.cpp
    )
    target_link_libraries(vulkan_mali_g615 PRIVATE
        mali_spirv_opt
        log
        dl
    )
    target_compile_options(vulkan_mali_g615 PRIVATE
        -Wall -Wextra -O3 -fvisibility=hidden
    )
    if(ANDROID_ABI STREQUAL "arm64-v8a")
        target_compile_options(vulkan_mali_g615 PRIVATE -march=armv8.2-a+fp16+dotprod)
    endif()
    # Export only Vulkan ICD / wrapper entry points
    set_target_properties(vulkan_mali_g615 PROPERTIES
        OUTPUT_NAME "vulkan_mali_g615"
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
elseif(BUILD_WRAPPER_SHARED AND NOT ANDROID)
    message(STATUS "Skipping Android Vulkan wrapper .so build on non-Android host. Use Android NDK toolchain to build libvulkan_mali_g615.so.")
endif()

if(BUILD_HOST_TESTS)
    enable_testing()
    add_executable(spirv_opt_cli tools/spirv_opt_cli.cpp)
    target_link_libraries(spirv_opt_cli PRIVATE mali_spirv_opt)
endif()
