# The renderer (runtime/render/include/nx/render/render.hpp): replays the game's command lists on the host's Vulkan
# device and presents its window textures. Needs the host layer (QILIN_HOST) and runtime/gpu.
if(NOT TARGET qilin_host OR NOT TARGET toad_gpu)
    return()
endif()

add_library(toad_render STATIC src/renderer.cpp src/draw.cpp src/debug.cpp src/pipeline.cpp src/texture_data.cpp)
target_include_directories(toad_render PUBLIC include PRIVATE src)
target_link_libraries(toad_render PUBLIC qilin_host toad_gpu PRIVATE qilin_warnings)

# Synthetic command lists on a headless display: clears (scissored), copies and blits, block-linear and pitch
# uploads, presents from another thread, draws and a dispatch with the test's own shaders (tests/shaders), read back
# from the display. Skips (exit 77) without a Vulkan 1.3 device.
add_executable(toad_render_test tests/render_test.cpp)
target_include_directories(toad_render_test PRIVATE src tests)
target_link_libraries(toad_render_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_render_test COMMAND toad_render_test)
set_tests_properties(toad_render_test PROPERTIES SKIP_RETURN_CODE 77)
