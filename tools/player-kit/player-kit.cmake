# The player kits' CMake side, as the family's other projects have it (the
# game's own lists are its CMakeLists.txt's). Included from CMakeLists.txt after the
# launcher's program (tools/player-kit/launcher/launcher.cmake), before the
# games:
#   qilin_player_kit(<game> LIBRARIES <targets...> [CXXFLAGS <flags...>] [STACK <bytes>] [FIXED_BASE])
# Everything but the lifted code in one archive, lib<game>_kit.a (target
# <game>_kit: the LIBRARIES merged, SDL3-static among them), beside it the
# runtime's headers, the recompiler and build-flags.txt: how the player's
# computer compiles (cxxflags: CXXFLAGS, what the game's library gives the
# lifted code here, so both sides of the link agree) and links (STACK: the
# Windows program's stack, default 8 MB) the code it lifts from its own game
# (tools/player-kit/launcher/build.cpp reads it); all as the install
# component <game>. <game>_kit_link_check links the archive with stand-ins
# for the lifted code (tools/player-kit/link_check.cpp). Windows:
# cross-compiled on Linux with llvm-mingw (tools/player-kit/package.sh).
# Linux: built with the zig the download bundles, so the library's libc++ is
# the one the player's compiles link with (package-linux.sh). macOS:
# universal, merged by Apple's libtool (macos.cmake). iOS: <game>_ios_kit
# (ios.cmake).

if(QILIN_IOS)
    include(${CMAKE_CURRENT_LIST_DIR}/ios.cmake)
elseif(APPLE)
    include(${CMAKE_CURRENT_LIST_DIR}/macos.cmake)
endif()

# The launcher's rebuild when the kit's CPU flags change (the ARM64 fix,
# MetropolisStreetRacer--QilinRecomp#4): the real launcher with stand-in
# children replaces an old program and ignores objects compiled with the
# previous flags.
if(TARGET qilin_launcher_stub)
    add_executable(qilin_arm64_upgrade_test ${CMAKE_CURRENT_LIST_DIR}/arm64_upgrade_test.cpp)
    target_link_libraries(qilin_arm64_upgrade_test PRIVATE qilin_launcher_core qilin_warnings)
    qilin_tool(qilin_arm64_upgrade_test)
    add_test(NAME qilin_arm64_upgrade_test COMMAND qilin_arm64_upgrade_test "$<TARGET_FILE:qilin_launcher_stub>")
    # About a second on an idle computer; minutes while other builds load every core (it starts a few dozen
    # processes), so the limit is generous, as the launcher's own build test's.
    set_tests_properties(qilin_arm64_upgrade_test PROPERTIES TIMEOUT 600)
endif()

function(qilin_player_kit game)
    # FIXED_BASE (Windows): no ASLR for the program, so nothing of the process's own lands in guest address ranges
    # reserved at fixed places.
    cmake_parse_arguments(PARSE_ARGV 1 kit "FIXED_BASE" "STACK" "LIBRARIES;CXXFLAGS")
    if(kit_UNPARSED_ARGUMENTS OR NOT kit_LIBRARIES)
        message(FATAL_ERROR "qilin_player_kit(${game} LIBRARIES <targets...> [CXXFLAGS <flags...>] [STACK <bytes>] [FIXED_BASE])")
    endif()
    if(NOT kit_STACK)
        set(kit_STACK 8388608)
    endif()
    if(QILIN_IOS)
        qilin_player_kit_ios(${game} "${kit_LIBRARIES}" "${kit_CXXFLAGS}")  # ios.cmake
        return()
    endif()
    if(APPLE)
        qilin_player_kit_macos(${game} "${kit_LIBRARIES}" "${kit_CXXFLAGS}")  # macos.cmake
        return()
    endif()
    if(NOT TARGET SDL3-static)
        message(FATAL_ERROR "the player kit needs SDL3 built statically (QILIN_HOST=ON)")
    endif()
    set(kit_dir "${CMAKE_BINARY_DIR}/kit/${game}")
    set(kit_archive "${kit_dir}/lib${game}_kit.a")
    set(mri "CREATE ${kit_archive}\n")
    foreach(library IN LISTS kit_LIBRARIES)
        string(APPEND mri "ADDLIB $<TARGET_FILE:${library}>\n")
    endforeach()
    string(APPEND mri "SAVE\nEND\n")
    file(GENERATE OUTPUT "${kit_dir}/kit.mri" CONTENT "${mri}")
    add_custom_command(OUTPUT "${kit_archive}"
        COMMAND "${CMAKE_COMMAND}" "-DAR=${CMAKE_AR}" "-DMRI=${kit_dir}/kit.mri" "-DOUT=${kit_archive}"
                -P "${CMAKE_SOURCE_DIR}/tools/player-kit/merge.cmake"
        DEPENDS ${kit_LIBRARIES} "${kit_dir}/kit.mri"
        COMMENT "Merging ${game}'s player kit" VERBATIM)
    add_custom_target(${game}_kit ALL DEPENDS "${kit_archive}")
    if(ANDROID)
        # SDL starts the game as a shared library. Check the Android runtime
        # with the same whole-archive link the player will use for lifted code.
        add_library(${game}_kit_link_check SHARED ${CMAKE_SOURCE_DIR}/tools/player-kit/link_check.cpp)
        target_include_directories(${game}_kit_link_check PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include)
        target_compile_options(${game}_kit_link_check PRIVATE ${kit_CXXFLAGS})
        target_link_libraries(${game}_kit_link_check PRIVATE
            -Wl,--whole-archive "${kit_archive}" -Wl,--no-whole-archive android log OpenSLES dl m)
        target_link_options(${game}_kit_link_check PRIVATE -Wl,--no-undefined -Wl,-z,max-page-size=16384)
        add_dependencies(${game}_kit_link_check ${game}_kit)
        return()
    endif()
    string(JOIN " " lifted_text ${kit_CXXFLAGS})
    if(WIN32)
        # The system libraries SDL3 and the runtime need (MinGW names).
        set(kit_system_libraries -lm -lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 -lversion -luuid -ladvapi32
            -lsetupapi -lshell32 -ldinput8 -lwinspool -lcomdlg32)
        set(kit_ldflags "-static -O2 -Wl,--stack,${kit_STACK}")  # lifted calls nest as deeply as the guest's
        if(kit_FIXED_BASE)
            string(APPEND kit_ldflags " -Wl,--no-dynamicbase")
        endif()
        set(kit_icon " $kit/lib/icon.o")
        set(kit_native "")  # the launcher's default, -march=native
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # SDL3 loads X11, Wayland, the sound servers and Vulkan at run time:
        # the game links only glibc's own libraries (and zig's libc++).
        set(kit_system_libraries -lm -ldl -lpthread -lrt)
        set(kit_ldflags "-O2")
        # -g0: zig c++ writes debug information of its own accord: a sixth to a third of a compile's time, and
        # objects nine times as large, so that its cache of them held far fewer builds.
        string(PREPEND lifted_text "-g0 ")
        set(kit_icon "")
        # Keep ARM64 portable, as the packaged runtime is. Native CPU-model
        # detection can enable SVE on Snapdragon cores whose firmware/kernel
        # does not expose it. Zig also builds C++ support libraries at link
        # time, so the same target must be passed to both commands
        # (MetropolisStreetRacer--QilinRecomp#4).
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
            set(kit_native "native = -mcpu=generic\n")
            string(APPEND kit_ldflags " -mcpu=generic")
        else()
            set(kit_native "native = -march=native\n")
        endif()
        # The system the game is compiled for, named: the C library this kit was built on, not the player's. Left
        # out, zig looks at the player's system (/usr/bin/env, its libc, /usr/include) at each call, and the game
        # asks for that C library's newest parts: it then stops starting where another one is in place (a Flatpak's
        # or Steam's container, Bazzite and Silverblue gone back to an earlier image).
        if(CMAKE_CXX_COMPILER MATCHES "zig")
            execute_process(COMMAND getconf GNU_LIBC_VERSION OUTPUT_VARIABLE kit_glibc ERROR_QUIET)
            if(NOT kit_glibc MATCHES "^glibc ([0-9]+\\.[0-9]+)")
                message(FATAL_ERROR "getconf names no glibc version (${kit_glibc}): the player kit's compiler needs it")
            endif()
            string(REPLACE arm64 aarch64 kit_target "-target ${CMAKE_SYSTEM_PROCESSOR}-linux-gnu.${CMAKE_MATCH_1}")
            string(PREPEND lifted_text "${kit_target} ")
            string(PREPEND kit_ldflags "${kit_target} ")
        endif()
    else()
        message(FATAL_ERROR "no player kit for ${CMAKE_SYSTEM_NAME} yet")
    endif()
    string(JOIN " " kit_system_text ${kit_system_libraries})
    # The archive is linked whole: the runtime's libraries register their host
    # functions and services from static constructors (NX_HLE,
    # ServiceRegistrar) that nothing else references, which a plain archive
    # link would drop.
    set(kit_whole_text "-Wl,--whole-archive $kit/lib/lib${game}_kit.a -Wl,--no-whole-archive")
    # Read by the launcher (tools/player-kit/launcher/build.cpp): `name = value`
    # lines, $kit the kit's folder.
    file(WRITE "${kit_dir}/build-flags.txt"
        "# Written by CMake for the player kit (QILIN_PLAYER_KIT).\n"
        "cxxflags = -O2 -DNDEBUG -std=c++23 -w ${lifted_text} -I$kit/include\n"
        "${kit_native}"
        "ldflags = ${kit_ldflags}\n"
        "libs = ${kit_whole_text}${kit_icon} ${kit_system_text}\n")
    # The kit's archive linked with stand-ins for the lifted code, as the
    # launcher links it: it's complete.
    add_executable(${game}_kit_link_check ${CMAKE_SOURCE_DIR}/tools/player-kit/link_check.cpp)
    target_include_directories(${game}_kit_link_check PRIVATE ${CMAKE_SOURCE_DIR}/runtime/include)
    target_compile_options(${game}_kit_link_check PRIVATE ${kit_CXXFLAGS})
    target_link_libraries(${game}_kit_link_check PRIVATE -Wl,--whole-archive "${kit_archive}" -Wl,--no-whole-archive ${kit_system_libraries})
    separate_arguments(kit_ldflags_list UNIX_COMMAND "${kit_ldflags}")  # as the launcher splits them
    target_link_options(${game}_kit_link_check PRIVATE ${kit_ldflags_list})
    add_dependencies(${game}_kit_link_check ${game}_kit)
    install(TARGETS qilin RUNTIME DESTINATION kit COMPONENT ${game})
    install(FILES "${kit_archive}" DESTINATION kit/lib COMPONENT ${game})
    if(WIN32)
        # The game's icon (the launcher's), linked into it on the player's PC.
        add_dependencies(${game}_kit qilin_game_icon)
        install(FILES $<TARGET_OBJECTS:qilin_game_icon> DESTINATION kit/lib RENAME icon.o COMPONENT ${game})
    endif()
    install(FILES "${kit_dir}/build-flags.txt" DESTINATION kit COMPONENT ${game})
    # The headers the lifted code includes (docs/runtime-interfaces.md): nx/cpu.h, nx/module.h.
    file(GLOB kit_headers ${CMAKE_SOURCE_DIR}/runtime/include/nx/*.h)
    install(FILES ${kit_headers} DESTINATION kit/include/nx COMPONENT ${game})
endfunction()
