# toad_gpu: Maxwell shaders as SPIR-V (from the installer's shader pack), block-linear textures, ASTC and BCn
# decoding, NVN formats as Vulkan formats. No Vulkan device, no window, no threads (runtime/gpu/README.md).
#
# Added by the top-level CMakeLists.txt; it also builds on its own, for working on the library alone:
#   cmake -S runtime/gpu -B build-gpu && cmake --build build-gpu -j2 && ctest --test-dir build-gpu
cmake_minimum_required(VERSION 3.25)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(toad_gpu LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 23)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
    if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
    endif()
    enable_testing()
endif()
if(NOT TARGET qilin_warnings)
    add_library(qilin_warnings INTERFACE)
    if(MSVC)
        target_compile_options(qilin_warnings INTERFACE "$<$<COMPILE_LANGUAGE:C,CXX>:/W4;/permissive-;/utf-8;/Zc:__cplusplus>")
    else()
        target_compile_options(qilin_warnings INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
    endif()
    if(QILIN_WERROR)
        target_compile_options(qilin_warnings INTERFACE $<IF:$<CXX_COMPILER_ID:MSVC>,/WX,-Werror>)
    endif()
endif()

add_library(toad_gpu STATIC
    src/astc.cpp
    src/astc_gpu.cpp
    src/bc.cpp
    src/bcdec_impl.c
    src/format.cpp
    src/sha256.cpp
    src/shader_pack.cpp
    src/tiling.cpp)
target_include_directories(toad_gpu PUBLIC include PRIVATE src third_party/bcdec)
find_package(Threads REQUIRED)  # (the shader pack's reading ahead)
target_link_libraries(toad_gpu PUBLIC Threads::Threads PRIVATE $<BUILD_INTERFACE:qilin_warnings>)
target_compile_features(toad_gpu PUBLIC cxx_std_23)
# The vendored bcdec is third-party code: its warnings are not ours. It reads signed BC4/BC5 endpoints through a
# plain char, which is unsigned on AArch64: compile it with a signed char everywhere.
if(MSVC)
    set_source_files_properties(src/bcdec_impl.c PROPERTIES COMPILE_OPTIONS "/W0")
else()
    set_source_files_properties(src/bcdec_impl.c PROPERTIES COMPILE_OPTIONS "-w;-fsigned-char")
endif()

# ---- Tests (synthetic data; the game-data check skips itself unless pointed at an installer work folder) ----
set(_toad_gpu_tests tiling astc bc format shader_pack)
foreach(t IN LISTS _toad_gpu_tests)
    add_executable(toad_gpu_${t}_test tests/${t}_test.cpp)
    target_link_libraries(toad_gpu_${t}_test PRIVATE toad_gpu qilin_warnings)
    target_include_directories(toad_gpu_${t}_test PRIVATE src)
    add_test(NAME toad_gpu_${t}_test COMMAND toad_gpu_${t}_test)
endforeach()
if(COMMAND qilin_tool)
    qilin_tool(toad_gpu_shader_pack_test)  # (std::barrier and std::atomic::wait: macOS 11)
endif()
# format_test checks the VkFormat numbers against vulkan_core.h when the build has Vulkan's headers.
if(TARGET Vulkan::Headers)
    target_link_libraries(toad_gpu_format_test PRIVATE Vulkan::Headers)
    target_compile_definitions(toad_gpu_format_test PRIVATE TOAD_GPU_HAVE_VULKAN_HEADERS=1)
elseif(TOAD_GPU_VULKAN_INCLUDE)
    target_include_directories(toad_gpu_format_test PRIVATE ${TOAD_GPU_VULKAN_INCLUDE})
    target_compile_definitions(toad_gpu_format_test PRIVATE TOAD_GPU_HAVE_VULKAN_HEADERS=1)
endif()

# The real game's shaders and textures: TOAD_SHADER_WORK = the work folder of tools/gpu/build_shader_cache.py
# (shaders.pack, jobs/), TOAD_TEXTURES = game_textures.py's output. Skipped (77) when they are not set.
add_executable(toad_gpu_game_check tests/game_check.cpp)
target_link_libraries(toad_gpu_game_check PRIVATE toad_gpu qilin_warnings)
target_compile_definitions(toad_gpu_game_check PRIVATE $<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
add_test(NAME toad_gpu_game_check COMMAND toad_gpu_game_check)
set_tests_properties(toad_gpu_game_check PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)

# NVN's alpha test as the translated fragment programs carry it, drawn on a Vulkan device of the test's own: needs
# volk (the top-level build's qilin_volk, or TOAD_GPU_VOLK_SOURCE with TOAD_GPU_VULKAN_INCLUDE in a build of this
# folder alone). Skipped (77) without a Vulkan 1.3 device. Its shaders: tools/gpu/gen_alpha_test_spv.py.
if(TARGET qilin_volk)
    set(_toad_gpu_volk qilin_volk)
elseif(TOAD_GPU_VOLK_SOURCE AND TOAD_GPU_VULKAN_INCLUDE)
    add_library(toad_gpu_volk STATIC ${TOAD_GPU_VOLK_SOURCE}/volk.c)
    target_include_directories(toad_gpu_volk SYSTEM PUBLIC ${TOAD_GPU_VOLK_SOURCE} ${TOAD_GPU_VULKAN_INCLUDE})
    target_compile_definitions(toad_gpu_volk PUBLIC VK_NO_PROTOTYPES)
    target_link_libraries(toad_gpu_volk PUBLIC ${CMAKE_DL_LIBS})
    set(_toad_gpu_volk toad_gpu_volk)
endif()
if(_toad_gpu_volk)
    add_executable(toad_gpu_alpha_test tests/alpha_test.cpp)
    target_link_libraries(toad_gpu_alpha_test PRIVATE toad_gpu ${_toad_gpu_volk} qilin_warnings)
    add_test(NAME toad_gpu_alpha_test COMMAND toad_gpu_alpha_test)
    set_tests_properties(toad_gpu_alpha_test PROPERTIES SKIP_RETURN_CODE 77)
    qilin_graphics_test_env(toad_gpu_alpha_test)
endif()
