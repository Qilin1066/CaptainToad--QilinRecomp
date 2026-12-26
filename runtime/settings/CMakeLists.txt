# The player's settings: the settings file, the command line's and the environment's overrides, the controls'
# remapping (toad_settings, pure), what puts them to work (toad_settings_apply: the engine hooks, the input library,
# the audio renderer) and the in-game menu (toad_settings_menu: Dear ImGui over the host's window, when the host
# layer is built).
add_library(toad_settings STATIC src/settings.cpp src/controls.cpp src/menu_text.cpp)
target_include_directories(toad_settings PUBLIC include ${PROJECT_SOURCE_DIR}/host/include ${PROJECT_SOURCE_DIR}/runtime/include)
find_package(Threads REQUIRED)
target_link_libraries(toad_settings PUBLIC qilin_rt Threads::Threads PRIVATE qilin_warnings)

add_library(toad_settings_apply STATIC src/apply.cpp)
target_include_directories(toad_settings_apply PUBLIC
    ${PROJECT_SOURCE_DIR}/runtime/game/include ${PROJECT_SOURCE_DIR}/runtime/hid/include
    ${PROJECT_SOURCE_DIR}/runtime/audio/include ${PROJECT_SOURCE_DIR}/runtime/pacing/include)
target_link_libraries(toad_settings_apply PUBLIC toad_settings PRIVATE qilin_warnings)
foreach(lib toad_game toad_audio)
    if(TARGET ${lib})
        target_link_libraries(toad_settings_apply PUBLIC ${lib})
    endif()
endforeach()

if(TARGET qilin_imgui AND TARGET qilin_host)
    find_package(Threads REQUIRED)
    add_library(toad_settings_menu STATIC src/menu.cpp)
    target_link_libraries(toad_settings_menu PUBLIC toad_settings_apply qilin_host toad_save
                          PRIVATE toad_font qilin_imgui SDL3::SDL3-static qilin_warnings Threads::Threads)
    if(NOT MSVC)
        # Vulkan structures are written {sType} with the rest zeroed: the idiom, not a mistake.
        set_source_files_properties(src/menu.cpp PROPERTIES COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()
endif()

# The menu without a window: every page in every language drawn off screen and read back, then worked by keyboard, mouse
# and finger. It has a display of its own in place of the host's, so of qilin_host only what that doesn't define is taken.
if(TARGET toad_settings_menu AND NOT ANDROID AND NOT IOS)
    add_executable(toad_settings_menu_test tests/menu_test.cpp)
    target_link_libraries(toad_settings_menu_test PRIVATE toad_settings_menu qilin_imgui SDL3::SDL3-static qilin_warnings)
    if(NOT MSVC)
        target_compile_options(toad_settings_menu_test PRIVATE -Wno-missing-field-initializers)
    endif()
    add_test(NAME toad_settings_menu_test COMMAND toad_settings_menu_test)
    set_tests_properties(toad_settings_menu_test PROPERTIES SKIP_RETURN_CODE 77)
endif()

# The file (defaults, round trip, mistakes, versions, load and save), the overrides, the remapping.
add_executable(toad_settings_test tests/settings_test.cpp)
target_include_directories(toad_settings_test PRIVATE ${PROJECT_SOURCE_DIR}/runtime/game/include ${PROJECT_SOURCE_DIR}/runtime/pacing/include)
target_link_libraries(toad_settings_test PRIVATE toad_settings qilin_warnings)
add_test(NAME toad_settings_test COMMAND toad_settings_test)

# apply_settings against stand-ins for the engine's, the input library's and the audio renderer's setters.
add_executable(toad_settings_apply_test tests/apply_test.cpp src/apply.cpp)
target_include_directories(toad_settings_apply_test PRIVATE
    ${PROJECT_SOURCE_DIR}/runtime/game/include ${PROJECT_SOURCE_DIR}/runtime/hid/include
    ${PROJECT_SOURCE_DIR}/runtime/audio/include ${PROJECT_SOURCE_DIR}/runtime/pacing/include)
target_link_libraries(toad_settings_apply_test PRIVATE toad_settings qilin_warnings)
add_test(NAME toad_settings_apply_test COMMAND toad_settings_apply_test)
