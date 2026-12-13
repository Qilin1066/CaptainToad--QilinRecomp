# Shared system fonts (docs/engine-map.md "Fonts", docs/runtime-interfaces.md section 5b). toad_font: finding and
# decoding fonts, no runtime. toad_font_hle: the nn::pl functions, registered with NX_HLE at static initialisation,
# so an object library: the program links every object of it.
add_library(toad_font STATIC src/shared_font.cpp)
target_include_directories(toad_font PUBLIC include)
target_link_libraries(toad_font PRIVATE qilin_rt qilin_warnings)

if(TOAD_CORE)  # (the core's nx/cpu.h: GNU extensions, not MSVC's compiler)
    add_library(toad_font_hle OBJECT src/hle_pl.cpp)
    target_include_directories(toad_font_hle PUBLIC include ${PROJECT_SOURCE_DIR}/runtime/include)
    target_link_libraries(toad_font_hle PUBLIC toad_font PRIVATE qilin_warnings)
endif()

add_executable(toad_font_test tests/font_test.cpp)
target_link_libraries(toad_font_test PRIVATE toad_font qilin_rt qilin_warnings)
add_test(NAME toad_font_test COMMAND toad_font_test)
