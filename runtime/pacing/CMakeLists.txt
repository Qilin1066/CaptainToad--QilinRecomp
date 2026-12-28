# Frame pacing (nx/pacing/pacing.hpp): the guest's vsync and present schedules, the 60 Hz logic steps per host
# frame, and the presentation policy. No nx::CPU and nothing of the host's: the core (the vsync event, NVN's
# presents) and the engine hooks (runtime/game) call it.
add_library(toad_pacing STATIC src/pacing.cpp)
target_include_directories(toad_pacing PUBLIC include)
target_link_libraries(toad_pacing PRIVATE qilin_warnings)
find_package(Threads REQUIRED)
target_link_libraries(toad_pacing PUBLIC Threads::Threads)

# The schedules and the steps on a simulated clock: hosts of 60 to 240 Hz, the caps, hitches, replays.
add_executable(toad_pacing_test tests/pacing_test.cpp)
target_link_libraries(toad_pacing_test PRIVATE toad_pacing qilin_warnings)
add_test(NAME toad_pacing_test COMMAND toad_pacing_test)

function(toad_pacing_env_test name value first_unpaced)
    add_test(NAME toad_pacing_env_${name}
             COMMAND ${CMAKE_COMMAND} -E env "TOAD_PACING=${value}" $<TARGET_FILE:toad_pacing_test>
                     --unpaced-after ${first_unpaced})
endfunction()
toad_pacing_env_test(off off 0)
toad_pacing_env_test(from_present off@3 3)
toad_pacing_env_test(missing_present off@ never)
toad_pacing_env_test(invalid_present off@2extra never)
