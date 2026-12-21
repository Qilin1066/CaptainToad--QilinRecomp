# Image quality between the renderer and the window (runtime/post/include/nx/post/post.hpp): FXAA and the linear-light
# area downscale, on the host's Vulkan device. Needs the host layer (QILIN_HOST). The shaders are compiled into
# src/post_spv.inc by shaders/gen_spirv.py (committed: a build needs no shader compiler).
if(NOT TARGET qilin_host)
    return()
endif()

add_library(toad_post STATIC src/post.cpp)
target_include_directories(toad_post PUBLIC include PRIVATE src)
target_link_libraries(toad_post PUBLIC qilin_host PRIVATE qilin_warnings)

# Test patterns through the passes on a headless display, read back pixel by pixel: the area downscale, whole-multiple
# upscaling, FXAA on edges only (and in place), FSR 1 within range. Skips (exit 77) without a Vulkan 1.3 device.
add_executable(toad_post_test tests/post_test.cpp)
target_include_directories(toad_post_test PRIVATE ${PROJECT_SOURCE_DIR}/host/src)
target_link_libraries(toad_post_test PRIVATE toad_post qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_post_test COMMAND toad_post_test)
set_tests_properties(toad_post_test PROPERTIES SKIP_RETURN_CODE 77)
qilin_graphics_test_env(toad_post_test)
