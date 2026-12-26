cmake_minimum_required(VERSION 3.16)
project(Ruffle_PS4 C)

set(CMAKE_C_STANDARD 11)

if(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
    set(RUFFLE_TARGET_PS4 ON)
else()
    set(RUFFLE_TARGET_PS4 OFF)
endif()

file(GLOB RUFFLE_WASM_CHUNKS "${CMAKE_SOURCE_DIR}/generated/ruffle_core*.c")

set(RUFFLE_SRCS
    runtime/main.c
    runtime/raster.c
    runtime/wasi_host.c
    runtime/wasm_rt/wasm-rt-impl.c
    runtime/wasm_rt/wasm-rt-mem-impl.c
    runtime/wasm_rt/wasm-rt-exceptions-impl.c
    ${RUFFLE_WASM_CHUNKS}
)

# Match WASM f32 rounding at texture and gradient boundaries.
set_source_files_properties(runtime/raster.c PROPERTIES COMPILE_OPTIONS "-ffp-contract=off;-fno-math-errno")

if(RUFFLE_TARGET_PS4)
    list(APPEND RUFFLE_SRCS hal/hal_ps4.c hal/av_player.c hal/media.c)
    add_executable(ruffle_ps4.elf ${RUFFLE_SRCS})
    target_compile_definitions(ruffle_ps4.elf PRIVATE __PS4__=1 WASM_RT_USE_MMAP=0)
    target_include_directories(ruffle_ps4.elf PRIVATE
        ${CMAKE_SOURCE_DIR}/runtime
        ${CMAKE_SOURCE_DIR}/runtime/wasm_rt
        ${CMAKE_SOURCE_DIR}/generated
    )
    target_compile_options(ruffle_ps4.elf PRIVATE
        -O2 -fno-stack-protector
        -Wno-unused-variable -Wno-unused-function -Wno-unused-parameter
    )
    target_link_options(ruffle_ps4.elf PRIVATE
        -fuse-ld=lld
        -nostdlib
        "-Wl,-pie,--no-rosegment,--eh-frame-hdr,-z,max-page-size=0x4000"
        "-T${OO_PS4_TOOLCHAIN}/link.x"
        "-L${OO_PS4_TOOLCHAIN}/lib"
        "${OO_PS4_TOOLCHAIN}/lib/crt1.o"
    )
    target_link_libraries(ruffle_ps4.elf PRIVATE
        c kernel SceVideoOut ScePad SceUserService SceAudioOut SceSysmodule SceSystemService SceAvPlayer
    )
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SDL2 REQUIRED sdl2)

    list(APPEND RUFFLE_SRCS hal/hal_linux.c)
    add_executable(ruffle_linux ${RUFFLE_SRCS})
    target_include_directories(ruffle_linux PRIVATE
        ${CMAKE_SOURCE_DIR}/runtime
        ${CMAKE_SOURCE_DIR}/runtime/wasm_rt
        ${CMAKE_SOURCE_DIR}/generated
        ${SDL2_INCLUDE_DIRS}
    )
    target_compile_options(ruffle_linux PRIVATE -O2 -Wno-unused-variable -Wno-unused-function -Wno-unused-parameter)
    target_link_libraries(ruffle_linux PRIVATE ${SDL2_LIBRARIES} m pthread)
endif()
