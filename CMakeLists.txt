cmake_minimum_required(VERSION 3.22)
project(fish_tycoon_recomp C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(FT_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH "Generated lifted C directory")
set(FT_ASSETS "" CACHE PATH "Path to unpacked Fish Tycoon Windows directory for host tests")

file(GLOB FT_LIFTED_TUS "${FT_GEN_DIR}/exe/recomp_*.c")
# recomp_dispatch.c and recomp_imports.c match recomp_*.c too; that's exactly what we want!
list(SORT FT_LIFTED_TUS)

set(FT_RUNTIME_SRCS
    runtime/dispatch.c
    runtime/ft_vfs.c
    runtime/win32_core.c
    runtime/ldw_sdl.c
    runtime/ldw_fmod.c
    runtime/ft_hooks.c
)

add_library(ft_core STATIC
    ${FT_LIFTED_TUS}
    ${FT_RUNTIME_SRCS}
)

target_include_directories(ft_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime"
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    "${FT_GEN_DIR}"
    "${FT_GEN_DIR}/exe"
)

target_compile_options(ft_core PRIVATE
    -O2
    -fno-strict-aliasing
    -Wno-unused-variable
    -Wno-unused-label
    -Wno-unused-function
    -Wno-unused-but-set-variable
    -Wno-implicit-function-declaration
    -Wno-int-conversion
)

option(FT_BUILD_ANDROID_APK "Build Android JNI shared library" OFF)

if(FT_BUILD_ANDROID_APK OR CMAKE_ANDROID_NDK)
    target_compile_definitions(ft_core PUBLIC FT_ANDROID_APP=1)
    add_library(fishtycoon SHARED
        android/app/src/main/cpp/android_main.c
    )
    target_link_libraries(fishtycoon PRIVATE
        ft_core
        android
        EGL
        GLESv2
        log
        m
        dl
        pthread
    )
else()
    target_link_libraries(ft_core PUBLIC m dl pthread)

    enable_testing()
    add_executable(ft_tests tests/test_suite.c)
    target_link_libraries(ft_tests PRIVATE ft_core m dl pthread)

    if(FT_ASSETS)
        add_test(NAME ft_audio_xm_wav COMMAND ft_tests audio "${FT_ASSETS}")
        add_test(NAME ft_boot_and_scenes COMMAND ft_tests scenes "${FT_ASSETS}" "${FT_GEN_DIR}/exe/image.bin")
        add_test(NAME ft_cheats_engine COMMAND ft_tests cheats "${FT_ASSETS}" "${FT_GEN_DIR}/exe/image.bin")
    endif()
endif()
