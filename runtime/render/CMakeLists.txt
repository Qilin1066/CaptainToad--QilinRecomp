# The renderer (runtime/render/include/nx/render/render.hpp): replays the game's command lists on the host's Vulkan
# device and presents its window textures. Needs the host layer (QILIN_HOST) and runtime/gpu.
if(NOT TARGET qilin_host OR NOT TARGET toad_gpu)
    return()
endif()

# The pipeline manifest (src/pipeline_store.hpp) is built into the library as text.
set(TOAD_PIPELINE_MANIFEST ${CMAKE_CURRENT_SOURCE_DIR}/data/pipelines.manifest)
set(TOAD_PIPELINE_MANIFEST_CPP ${CMAKE_CURRENT_BINARY_DIR}/pipeline_manifest_data.cpp)
add_custom_command(OUTPUT ${TOAD_PIPELINE_MANIFEST_CPP}
                   COMMAND ${CMAKE_COMMAND} -DIN=${TOAD_PIPELINE_MANIFEST} -DOUT=${TOAD_PIPELINE_MANIFEST_CPP}
                           -P ${CMAKE_CURRENT_SOURCE_DIR}/embed_manifest.cmake
                   DEPENDS ${TOAD_PIPELINE_MANIFEST} ${CMAKE_CURRENT_SOURCE_DIR}/embed_manifest.cmake
                   COMMENT "Embedding the pipeline manifest" VERBATIM)

add_library(toad_render STATIC src/renderer.cpp src/draw.cpp src/debug.cpp src/pipeline.cpp src/texture_data.cpp
            src/pipeline_cache.cpp src/pipeline_async.cpp src/pipeline_key.cpp src/pipeline_prebuild.cpp
            src/dynamic_state.cpp src/timing.cpp src/memstats.cpp src/memory_pool.cpp src/memory_ahead.cpp src/scene_motion.cpp src/spirv_patch.cpp src/cover.cpp src/row_crew.cpp
            src/texture_ahead.cpp src/kept_buffers.cpp src/recorder.cpp src/target_recovery.cpp
            ${TOAD_PIPELINE_MANIFEST_CPP})
target_include_directories(toad_render PUBLIC include ${PROJECT_SOURCE_DIR}/runtime/include
    PRIVATE src ${PROJECT_SOURCE_DIR}/host/src)
target_link_libraries(toad_render PUBLIC qilin_host toad_gpu PRIVATE toad_pacing qilin_rt qilin_warnings)

# Synthetic command lists on a headless display: clears (scissored), copies and blits, block-linear and pitch
# uploads, presents from another thread, draws and a dispatch with the test's own shaders (tests/shaders), read back
# from the display. Skips (exit 77) without a Vulkan 1.3 device.
add_executable(toad_render_test tests/render_test.cpp)
target_include_directories(toad_render_test PRIVATE src tests)
target_link_libraries(toad_render_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_render_test COMMAND toad_render_test)
set_tests_properties(toad_render_test PROPERTIES SKIP_RETURN_CODE 77)

# Random command lists (clears, draws, feedback, copies, views in other formats, layers, levels, depth and stencil) replayed
# whole and one command at a time, to the same texels: what the renderer merges, leaves out and puts off, against the
# replay that can do none of it. Skips (exit 77) without a Vulkan 1.3 device.
add_executable(toad_order_test tests/order_test.cpp)
target_include_directories(toad_order_test PRIVATE src tests)
target_link_libraries(toad_order_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_order_test COMMAND toad_order_test)
set_tests_properties(toad_order_test PROPERTIES SKIP_RETURN_CODE 77)

# The pipelines (src/pipeline_store.hpp): the cache file and the record round trip and survive damage, the worker
# queue under many threads, whole and linked pipelines drawing the same pixels, the dynamic state delta, and the
# renderer drawing a scene of 64 states the same without the cache, with it, built ahead and skipping draws while
# they build. Skips (exit 77) without a Vulkan 1.3 device.
add_executable(toad_pipeline_test tests/pipeline_test.cpp)
target_include_directories(toad_pipeline_test PRIVATE src tests)
target_link_libraries(toad_pipeline_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
qilin_tool(toad_pipeline_test)  # (std::atomic::wait: macOS 11)
add_test(NAME toad_pipeline_test COMMAND toad_pipeline_test)
set_tests_properties(toad_pipeline_test PROPERTIES SKIP_RETURN_CODE 77)

# The renderer's memory and its bounds (src/memory_pool.hpp, src/bounded.hpp): placement within a block, the upload
# chunks trimmed after a spike, the sampler cache's limit; then on a device of its own, images and buffers placed in
# shared blocks (never an image and a buffer in one), dedicated allocations where asked for or large, mapped bytes,
# blocks freed when empty. Skips the device part (exit 77) without a Vulkan 1.3 device.
add_executable(toad_memory_test tests/memory_test.cpp)
target_include_directories(toad_memory_test PRIVATE src tests)
target_link_libraries(toad_memory_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_memory_test COMMAND toad_memory_test)
set_tests_properties(toad_memory_test PROPERTIES SKIP_RETURN_CODE 77)

# Recorded frames of the game (src/recording.hpp) played without it, to measure the renderer: a tool. Its memory lies where
# the game's did, so it is laid out in its process as the game is (toad_fixed_base).
add_executable(toad_replay_bench tests/replay_bench.cpp)
target_include_directories(toad_replay_bench PRIVATE src tests)
target_link_libraries(toad_replay_bench PRIVATE toad_render toad_pacing qilin_host SDL3::SDL3-static qilin_warnings)
if(MSVC)
    target_link_options(toad_replay_bench PRIVATE /DYNAMICBASE:NO)
elseif(WIN32)
    target_link_options(toad_replay_bench PRIVATE -Wl,--no-dynamicbase)
endif()
# The recorder: some frames of a made-up scene recorded, then played by the tool to the same pictures.
add_executable(toad_recording_test tests/recording_test.cpp)
target_include_directories(toad_recording_test PRIVATE src tests)
target_link_libraries(toad_recording_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_recording_test COMMAND toad_recording_test $<TARGET_FILE:toad_replay_bench>)
set_tests_properties(toad_recording_test PROPERTIES SKIP_RETURN_CODE 77)
# What small scenes cost, in passes, loads, stores, copies and binds: savings that change no pixel, held to exact numbers.
add_executable(toad_one_step_test tests/one_step_test.cpp)
target_include_directories(toad_one_step_test PRIVATE src tests)
target_link_libraries(toad_one_step_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_one_step_test COMMAND toad_one_step_test)
set_tests_properties(toad_one_step_test PROPERTIES SKIP_RETURN_CODE 77)

add_executable(toad_work_test tests/work_test.cpp)
target_include_directories(toad_work_test PRIVATE src tests)
target_link_libraries(toad_work_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_work_test COMMAND toad_work_test)
# FSR 3's upscaled picture in the scene's place: read by its own draws, and copied by the game.
add_executable(toad_fsr3_scene_test tests/fsr3_scene_test.cpp)
target_include_directories(toad_fsr3_scene_test PRIVATE src tests)
target_link_libraries(toad_fsr3_scene_test PRIVATE toad_render qilin_host SDL3::SDL3-static qilin_warnings)
add_test(NAME toad_fsr3_scene_test COMMAND toad_fsr3_scene_test)
set_tests_properties(toad_fsr3_scene_test PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(toad_work_test PROPERTIES SKIP_RETURN_CODE 77)
qilin_graphics_test_env(toad_one_step_test toad_fsr3_scene_test toad_work_test toad_render_test toad_order_test toad_pipeline_test toad_memory_test toad_recording_test)

# The SPIR-V edits (spirv_patch.hpp) on a hand-made shader: no device.
add_executable(toad_spirv_patch_test tests/spirv_patch_test.cpp)
target_include_directories(toad_spirv_patch_test PRIVATE src tests)
target_link_libraries(toad_spirv_patch_test PRIVATE toad_render qilin_warnings)
add_test(NAME toad_spirv_patch_test COMMAND toad_spirv_patch_test)

# The pipelines against the game's shader pack (a path given at run time; not a test).
add_executable(toad_pipeline_bench tests/pipeline_bench.cpp)
target_include_directories(toad_pipeline_bench PRIVATE src tests)
target_link_libraries(toad_pipeline_bench PRIVATE toad_render qilin_host qilin_warnings)
