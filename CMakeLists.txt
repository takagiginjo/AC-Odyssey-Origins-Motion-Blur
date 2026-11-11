cmake_minimum_required(VERSION 3.20)
project(acmotionblur LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# fxc comes with the Windows SDK. Outside a developer prompt, take the newest
# SDK installed in the default place.
file(GLOB SDK_BIN LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64")
list(SORT SDK_BIN)
list(REVERSE SDK_BIN)
find_program(FXC fxc REQUIRED HINTS "$ENV{WindowsSdkVerBinPath}x64" ${SDK_BIN})

set(header ${CMAKE_CURRENT_BINARY_DIR}/shaders/motionblur.h)
add_custom_command(
    OUTPUT ${header}
    COMMAND ${FXC} /nologo /T cs_5_0 /E main /O3 /Vn motionblur_cs /Fh ${header} ${CMAKE_CURRENT_SOURCE_DIR}/shaders/motionblur.hlsl
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/motionblur.hlsl
    COMMENT "Compiling motionblur.hlsl")

# One source, one add-on per game. The leading 00- makes ReShade load the
# add-on before the DLSS mod (it loads them in name order), so it still sees
# the TAA draw when the DLSS mod takes that draw over.
function(add_motionblur target output game mode)
    add_library(${target} SHARED src/motionblur.cpp ${header})
    target_include_directories(${target} PRIVATE
        deps/reshade/include
        deps/imgui
        ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(${target} PRIVATE d3d11 dxgi d3dcompiler)
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE _CRT_SECURE_NO_WARNINGS "ACMB_GAME=\"${game}\"" ACMB_DEFAULT_MODE=${mode})
    target_compile_options(${target} PRIVATE /W3 /utf-8)
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${output} SUFFIX ".addon64")
endfunction()

# Odyssey: blur right after the TAA pass. Origins: at the composite, which
# also works when DLSS upscales. Either can be changed in the overlay.
add_motionblur(mb_odyssey "00-ACOdyssey-MotionBlur" "Odyssey" 0)
add_motionblur(mb_origins "00-ACOrigins-MotionBlur" "Origins" 1)
