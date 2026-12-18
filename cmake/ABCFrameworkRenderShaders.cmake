include_guard(GLOBAL)

function(abc_configure_render_shaders target)
    if(NOT TARGET abc_render_shaders)
        if(ABC_SDK_PRODUCT_ROOT AND EXISTS "${ABC_SDK_PRODUCT_ROOT}/cmake/RenderIdentity.cmake")
            include("${ABC_SDK_PRODUCT_ROOT}/cmake/RenderIdentity.cmake")
        endif()
        if(NOT DEFINED ABC_RENDER_ENABLE_DX12)
            set(ABC_RENDER_ENABLE_DX12 ON)
        endif()
        set(_abc_shader_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/render_common/shaders")
        set(_abc_shader_output "${ABC_GENERATED_INCLUDE_DIR}/abc/shaders")
        file(MAKE_DIRECTORY "${_abc_shader_output}")
        file(GLOB _abc_fxc_candidates
            "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/*/x64/fxc.exe")
        list(SORT _abc_fxc_candidates COMPARE NATURAL ORDER DESCENDING)
        set(_abc_fxc_hints)
        foreach(_abc_candidate IN LISTS _abc_fxc_candidates)
            get_filename_component(_abc_candidate_directory "${_abc_candidate}" DIRECTORY)
            list(APPEND _abc_fxc_hints "${_abc_candidate_directory}")
        endforeach()
        find_program(ABC_RENDER_FXC_EXECUTABLE NAMES fxc.exe fxc
            HINTS
                "${CMAKE_WINDOWS_KITS_10_DIR}/bin/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/x64"
                ${_abc_fxc_hints}
            REQUIRED)
        set(_abc_shader_specs
            "glass_pass.hlsl|vs_full|vs_4_0|kGlassFullScreenVs"
            "glass_pass.hlsl|ps_down|ps_4_0|kGlassDownsamplePs"
            "glass_pass.hlsl|ps_blur|ps_4_0|kGlassBlurPs"
            "glass_surface.hlsl|vs_quad|vs_4_0|kGlassSurfaceVs"
            "glass_surface.hlsl|ps_glass|ps_4_0|kGlassSurfacePs"
            "imgui_dx11.hlsl|vs_main|vs_4_0|kImguiDx11Vs"
            "imgui_dx11.hlsl|ps_main|ps_4_0|kImguiDx11Ps")
        if(ABC_RENDER_ENABLE_DX12)
            list(APPEND _abc_shader_specs
                "imgui_dx11.hlsl|vs_main|vs_5_0|kImguiDx12Vs"
                "imgui_dx11.hlsl|ps_main|ps_5_0|kImguiDx12Ps")
        endif()
        set(_abc_headers)
        foreach(_abc_spec IN LISTS _abc_shader_specs)
            string(REPLACE "|" ";" _abc_parts "${_abc_spec}")
            list(GET _abc_parts 0 _abc_source)
            list(GET _abc_parts 1 _abc_entry)
            list(GET _abc_parts 2 _abc_profile)
            list(GET _abc_parts 3 _abc_symbol)
            set(_abc_output "${_abc_shader_output}/${_abc_symbol}.h")
            add_custom_command(
                OUTPUT "${_abc_output}"
                COMMAND "${ABC_RENDER_FXC_EXECUTABLE}" /nologo /O3 /Ges
                    /T "${_abc_profile}" /E "${_abc_entry}" /Vn "${_abc_symbol}"
                    /Fh "${_abc_output}" "${_abc_shader_root}/${_abc_source}"
                DEPENDS "${_abc_shader_root}/${_abc_source}"
                COMMENT "Compiling renderer shader ${_abc_entry}"
                VERBATIM)
            list(APPEND _abc_headers "${_abc_output}")
        endforeach()
        add_custom_target(abc_render_shaders DEPENDS ${_abc_headers})
        set_property(TARGET abc_render_shaders PROPERTY ABC_SHADER_HEADERS "${_abc_headers}")
        set_property(TARGET abc_render_shaders PROPERTY ABC_RENDER_ENABLE_DX12 "${ABC_RENDER_ENABLE_DX12}")
    endif()
    get_property(_abc_headers TARGET abc_render_shaders PROPERTY ABC_SHADER_HEADERS)
    get_property(_abc_dx12 TARGET abc_render_shaders PROPERTY ABC_RENDER_ENABLE_DX12)
    target_compile_definitions(${target} PRIVATE ABC_RENDER_ENABLE_DX12=$<BOOL:${_abc_dx12}>)
    add_dependencies(${target} abc_render_shaders)
    set(ABC_RENDER_SHADER_HEADERS "${_abc_headers}" PARENT_SCOPE)
endfunction()

# Optional frame payload processing remains an independent backend feature.
function(abc_configure_frame_aux_shader target)
    abc_configure_render_shaders(${target})
    set(_abc_source "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/render_dx12/shaders/frame_aux.hlsl")
    set(_abc_output "${ABC_GENERATED_INCLUDE_DIR}/abc/shaders/kFrameAuxCs.h")
    if(NOT TARGET abc_render_frame_aux_shader)
        add_custom_command(
            OUTPUT "${_abc_output}"
            COMMAND "${ABC_RENDER_FXC_EXECUTABLE}" /nologo /O3 /Ges
                /T cs_5_0 /E CS /Vn kFrameAuxCs /Fh "${_abc_output}" "${_abc_source}"
            DEPENDS "${_abc_source}"
            COMMENT "Compiling optional frame payload shader"
            VERBATIM)
        add_custom_target(abc_render_frame_aux_shader DEPENDS "${_abc_output}")
    endif()
    add_dependencies(${target} abc_render_frame_aux_shader)
    set(ABC_RENDER_FRAME_AUX_SHADER_HEADER "${_abc_output}" PARENT_SCOPE)
endfunction()
