include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/ABCFrameworkRenderShaders.cmake")

function(abc_configure_render)
    if(ABC_SDK_PRODUCT_ROOT AND EXISTS "${ABC_SDK_PRODUCT_ROOT}/cmake/RenderIdentity.cmake")
        include("${ABC_SDK_PRODUCT_ROOT}/cmake/RenderIdentity.cmake")
    endif()
    set(_abc_render_defaults
        ABC_RENDER_ENABLE_DX11 ON
        ABC_RENDER_ENABLE_DX12 ON
        ABC_RENDER_ENABLE_FRAME_AUX OFF
        ABC_RENDER_PLATFORM_LOG_FILE_W test-platform.log
        ABC_RENDER_IMGUI_INI_FILE_W test-imgui.ini
        ABC_RENDER_IME_MESSAGE_W Test.EmbeddedIme.Update.v1
        ABC_RENDER_DISCOVERY_WINDOW_CLASS_W TestGraphicsHookProbe
        ABC_RENDER_HOOK_OWNER test.render.embedded
        ABC_RENDER_GAME_EXTENSION_METRIC game_extension
        ABC_RENDER_COMPATIBILITY_METRIC platform_ui_compatibility_snapshot
        ABC_RENDER_USE_IME ON
        ABC_RENDER_POLLING_INTEREST_INPUT OFF
        ABC_RENDER_SKIP_HIDDEN_UI OFF
        ABC_RENDER_POLL_IMGUI_INPUT_EVERY_FRAME OFF
        ABC_RENDER_WAIT_FOR_VISIBLE_PROCESS_WINDOW OFF
        ABC_RENDER_PROGRESS_DIAGNOSTICS OFF)
    while(_abc_render_defaults)
        list(POP_FRONT _abc_render_defaults _abc_key _abc_value)
        if(NOT DEFINED ${_abc_key})
            set(${_abc_key} "${_abc_value}")
        endif()
    endwhile()
    set(_abc_engines "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines")
    configure_file("${_abc_engines}/render_common/render_config.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/render_config.hpp" @ONLY)

    file(GLOB _abc_common_sources CONFIGURE_DEPENDS "${_abc_engines}/render_common/*.cpp")
    if(TARGET abc_render_shader_bytecode)
        list(FILTER _abc_common_sources EXCLUDE REGEX "/(liquid_glass_internal|imgui_shader_shim|imgui_win32_loader)\\.cpp$")
    endif()
    abc_static_library(abc_render_common ${_abc_common_sources})
    target_include_directories(abc_render_common PUBLIC "${_abc_engines}/render_common/include")
    target_link_libraries(abc_render_common PUBLIC abc_ui abc_hook abc_platform_windows
        PRIVATE imm32 user32 gdi32 dwmapi.lib)
    abc_configure_render_shaders(abc_render_common)

    if(ABC_RENDER_ENABLE_DX11)
        file(GLOB _abc_dx11_sources CONFIGURE_DEPENDS "${_abc_engines}/render_dx11/*.cpp")
        if(TARGET abc_ui_materials)
            list(FILTER _abc_dx11_sources EXCLUDE REGEX "/liquid_glass\\.cpp$")
        endif()
        abc_static_library(abc_render_dx11 ${_abc_dx11_sources})
        target_include_directories(abc_render_dx11 PUBLIC "${_abc_engines}/render_dx11/include")
        target_link_libraries(abc_render_dx11 PUBLIC abc_render_common abc_ui abc_imgui
            PRIVATE d3d11 dxgi dxguid)
        abc_configure_render_shaders(abc_render_dx11)
    endif()
    if(ABC_RENDER_ENABLE_DX12)
        get_target_property(_abc_imgui_type abc_imgui TYPE)
        if(_abc_imgui_type STREQUAL "STATIC_LIBRARY")
            get_target_property(_abc_imgui_source abc_imgui ABC_IMGUI_SOURCE_DIR)
            target_sources(abc_imgui PRIVATE "${_abc_imgui_source}/backends/imgui_impl_dx12.cpp")
            target_link_libraries(abc_imgui PRIVATE d3d12)
        endif()
        file(GLOB _abc_dx12_sources CONFIGURE_DEPENDS "${_abc_engines}/render_dx12/*.cpp")
        if(TARGET abc_ui_materials)
            list(FILTER _abc_dx12_sources EXCLUDE REGEX "/liquid_glass\\.cpp$")
            target_sources(abc_ui_materials PRIVATE "${_abc_engines}/render_dx12/liquid_glass.cpp")
            target_include_directories(abc_ui_materials PRIVATE "${_abc_engines}/render_dx12/include")
            target_link_libraries(abc_ui_materials PRIVATE d3d12)
        endif()
        list(FILTER _abc_dx12_sources EXCLUDE REGEX "/frame_aux[^/]*\\.cpp$")
        abc_static_library(abc_render_dx12 ${_abc_dx12_sources})
        target_include_directories(abc_render_dx12 PUBLIC "${_abc_engines}/render_dx12/include")
        target_link_libraries(abc_render_dx12 PUBLIC abc_render_common abc_ui abc_imgui
            PRIVATE d3d12 dxgi dxguid)
        if(ABC_RENDER_ENABLE_DX11)
            target_link_libraries(abc_render_dx12 PRIVATE abc_render_dx11)
        endif()
        abc_configure_render_shaders(abc_render_dx12)
        if(ABC_RENDER_ENABLE_FRAME_AUX)
            abc_static_library(abc_render_dx12_aux
                "${_abc_engines}/render_dx12/frame_aux.cpp"
                "${_abc_engines}/render_dx12/frame_aux_payload.cpp")
            target_include_directories(abc_render_dx12_aux PUBLIC "${_abc_engines}/render_dx12/include")
            target_link_libraries(abc_render_dx12_aux PUBLIC abc_render_dx12 PRIVATE bcrypt)
            abc_configure_frame_aux_shader(abc_render_dx12_aux)
        endif()
    endif()
    set(ABC_RENDER_SHADER_HEADERS "${ABC_RENDER_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()
