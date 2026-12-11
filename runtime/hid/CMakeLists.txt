# nn::hid and nn::nfp (docs/runtime-interfaces.md, 5a). An object library: its NX_HLE registrations are static
# objects, which a static library would leave out of the program unless something else used their files.
# They include the core's nx/cpu.h (GNU extensions): built with the core (TOAD_CORE), not with MSVC's compiler.
if(NOT TOAD_CORE)
    return()
endif()
add_library(toad_hid OBJECT
    src/mapping.cpp src/motion.cpp src/vibration.cpp src/state.cpp
    src/hle_hid.cpp src/hle_vibration.cpp src/hle_nfp.cpp)
target_include_directories(toad_hid PUBLIC include ${PROJECT_SOURCE_DIR}/host/include ${PROJECT_SOURCE_DIR}/runtime/include)
target_link_libraries(toad_hid PRIVATE qilin_warnings)

# The mapping, the vibration player and graph, and the game's hid and nfp functions on a fake pad source, with
# the runtime core's functions stubbed (tests/runtime_stub.cpp).
add_executable(toad_hid_test tests/hid_test.cpp tests/runtime_stub.cpp)
target_link_libraries(toad_hid_test PRIVATE toad_hid qilin_warnings)
add_test(NAME toad_hid_test COMMAND toad_hid_test)
