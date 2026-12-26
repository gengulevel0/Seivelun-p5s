cmake_minimum_required(VERSION 3.25)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5 CACHE STRING "" FORCE)
cmake_policy(SET CMP0141 NEW)
set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded" CACHE STRING "" FORCE)
project(Seivelun-p5s VERSION 1.5.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Seivelun-p5s must be built for x64 (64-bit Windows).")
endif()

include(FetchContent)

# ------------------------------------------------------------------------------
# Dependencies: MinHook & Dear ImGui (prefer local third_party/ if present)
# ------------------------------------------------------------------------------
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook/CMakeLists.txt")
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook" "${CMAKE_BINARY_DIR}/_deps/minhook-build")
else()
    FetchContent_Declare(
        minhook
        GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
        GIT_TAG        v1.3.4
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(minhook)
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui/imgui.cpp")
    set(imgui_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
else()
    FetchContent_Declare(
        imgui
        GIT_REPOSITORY https://github.com/ocornut/imgui.git
        GIT_TAG        v1.91.8
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(imgui)
endif()

add_library(imgui_core STATIC
    ${imgui_SOURCE_DIR}/imgui.cpp
    ${imgui_SOURCE_DIR}/imgui_draw.cpp
    ${imgui_SOURCE_DIR}/imgui_tables.cpp
    ${imgui_SOURCE_DIR}/imgui_widgets.cpp
)
target_include_directories(imgui_core PUBLIC
    ${imgui_SOURCE_DIR}
)
target_compile_definitions(imgui_core PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)

add_library(imgui_dx11 STATIC
    ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
    ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui_dx11 PUBLIC
    ${imgui_SOURCE_DIR}/backends
)
target_compile_definitions(imgui_dx11 PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
target_link_libraries(imgui_dx11 PUBLIC imgui_core)

# ------------------------------------------------------------------------------
# Shared Mod Core (used by both Seivelun.asi and standalone xinput1_3.dll)
# ------------------------------------------------------------------------------
add_library(P5SModCore STATIC
    src/core/logger.hpp
    src/core/logger.cpp
    src/core/config.hpp
    src/core/config.cpp
    src/core/memory.hpp
    src/core/memory.cpp
    src/hooks/hook_manager.hpp
    src/hooks/hook_manager.cpp
    src/hooks/d3d11_hook.hpp
    src/hooks/d3d11_hook.cpp
    src/hooks/d3d11_pipeline_tracer.hpp
    src/hooks/d3d11_pipeline_tracer.cpp
    src/hooks/fps_unlocker.hpp
    src/hooks/fps_unlocker.cpp
    src/hooks/p5s_highfps_engine.hpp
    src/hooks/p5s_highfps_engine.cpp
    src/hooks/p5s_render_scale.hpp
    src/hooks/p5s_render_scale.cpp
    src/hooks/p5s_display_features.hpp
    src/hooks/p5s_display_features.cpp
    src/hooks/p5s_highres_text.hpp
    src/hooks/p5s_highres_text.cpp
    src/mods/texture_hash.hpp
    src/mods/mod_manager.hpp
    src/mods/mod_manager.cpp
    src/mods/plugin_manager.hpp
    src/mods/plugin_manager.cpp
    src/mods/texture_override.hpp
    src/mods/texture_override.cpp
    src/mods/rdb_loose_loader.hpp
    src/mods/rdb_loose_loader.cpp
    src/ui/author_avatar_data.hpp
    src/ui/i18n.hpp
    src/ui/i18n.cpp
    src/ui/overlay.hpp
    src/ui/overlay.cpp
    src/upscaler/upscaler_interface.hpp
    src/upscaler/upscaler_manager.hpp
    src/upscaler/fsr4_dx12_backend.hpp
    src/upscaler/fsr4_dx12_backend.cpp
    src/upscaler/dlss_dx11_backend.hpp
    src/upscaler/dlss_dx11_backend.cpp
    src/upscaler/xess_dx12_backend.hpp
    src/upscaler/xess_dx12_backend.cpp
    src/upscaler/p5s_upscale_pipeline.hpp
    src/upscaler/p5s_upscale_pipeline.cpp
)

target_include_directories(P5SModCore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/sdk
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-sdk/Kits/FidelityFX/api/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-sdk/Kits/FidelityFX/upscalers/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/include
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/inc
)

target_compile_definitions(P5SModCore PUBLIC
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    SEIVELUN_VERSION="${PROJECT_VERSION}"
    SEIVELUN_GAME_ID="p5s"
    P5SMOD_VERSION="${PROJECT_VERSION}"
)

target_link_libraries(P5SModCore PUBLIC
    minhook
    imgui_dx11
    d3d11
    d3d12
    d3dcompiler
    dxgi
    winmm
    psapi
    shell32
    ole32
    windowscodecs
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/lib/Windows_x86_64/x64/nvsdk_ngx_s.lib"
)

# ------------------------------------------------------------------------------
# Target 1: Seivelun.asi (Recommended when coexisting with Ultimate ASI Loader + P5StrikersFix.asi)
# ------------------------------------------------------------------------------
add_library(P5SModASI SHARED
    src/dllmain.cpp
)
set_target_properties(P5SModASI PROPERTIES
    OUTPUT_NAME "Seivelun"
    PREFIX ""
    SUFFIX ".asi"
)
target_link_libraries(P5SModASI PRIVATE P5SModCore)

# ------------------------------------------------------------------------------
# Target 2: xinput1_3.dll (Standalone Proxy DLL; avoids dinput8.dll collisions)
# ------------------------------------------------------------------------------
add_library(P5SModProxy SHARED
    src/dllmain.cpp
    src/proxy/xinput1_3_proxy.hpp
    src/proxy/xinput1_3_proxy.cpp
    src/proxy/xinput1_3.def
)
set_target_properties(P5SModProxy PROPERTIES
    OUTPUT_NAME "xinput1_3"
    PREFIX ""
    SUFFIX ".dll"
)
target_compile_definitions(P5SModProxy PRIVATE P5SMOD_AS_PROXY=1)
target_link_libraries(P5SModProxy PRIVATE P5SModCore)

# ------------------------------------------------------------------------------
# Target 3: Official Native Plugin Mod - P5S-Persona-Editor.dll
# ------------------------------------------------------------------------------
add_library(P5SPersonaEditorPlugin SHARED
    plugins/P5S-Persona-Editor/p5s_game_api.hpp
    plugins/P5S-Persona-Editor/p5s_game_api.cpp
    plugins/P5S-Persona-Editor/persona_editor_plugin.cpp
)
set_target_properties(P5SPersonaEditorPlugin PROPERTIES
    OUTPUT_NAME "P5S-Persona-Editor"
    PREFIX ""
    SUFFIX ".dll"
)
target_include_directories(P5SPersonaEditorPlugin PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/sdk
)
target_compile_definitions(P5SPersonaEditorPlugin PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
target_link_libraries(P5SPersonaEditorPlugin PRIVATE
    imgui_core
)

# ------------------------------------------------------------------------------
# Compiler Flags & Static CRT
# ------------------------------------------------------------------------------
if(MSVC)
    foreach(tgt P5SModCore P5SModASI P5SModProxy P5SPersonaEditorPlugin)
        target_compile_options(${tgt} PRIVATE
            /W4
            /permissive-
            /utf-8
            /MP
            $<$<CONFIG:Release>:/O2 /Oi /GL>
        )
    endforeach()

    foreach(tgt P5SModASI P5SModProxy P5SPersonaEditorPlugin)
        target_link_options(${tgt} PRIVATE
            $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
        )
    endforeach()

    foreach(tgt P5SModCore P5SModASI P5SModProxy P5SPersonaEditorPlugin imgui_core imgui_dx11 minhook)
        set_property(TARGET ${tgt} PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endforeach()

    foreach(tgt imgui_core imgui_dx11 minhook)
        target_compile_options(${tgt} PRIVATE /utf-8)
    endforeach()
endif()

add_custom_command(TARGET P5SModProxy POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:P5SModProxy>/Seivelun"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-sdk/Kits/FidelityFX/signedbin/amd_fidelityfx_loader_dx12.dll"
        "$<TARGET_FILE_DIR:P5SModProxy>/Seivelun/amd_fidelityfx_loader_dx12.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ffx-sdk/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_dx12.dll"
        "$<TARGET_FILE_DIR:P5SModProxy>/Seivelun/amd_fidelityfx_upscaler_dx12.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss/lib/Windows_x86_64/rel/nvngx_dlss.dll"
        "$<TARGET_FILE_DIR:P5SModProxy>/Seivelun/nvngx_dlss.dll"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/third_party/xess/bin/libxess.dll"
        "$<TARGET_FILE_DIR:P5SModProxy>/Seivelun/libxess.dll"
    COMMENT "Copying FSR 4, DLSS 4, and Intel XeSS runtime DLLs into Seivelun/ subfolder"
)
