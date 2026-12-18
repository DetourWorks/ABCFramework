include_guard(GLOBAL)
function(abc_configure_ui)
    if(ABC_SDK_PRODUCT_ROOT AND EXISTS "${ABC_SDK_PRODUCT_ROOT}/cmake/UiIdentity.cmake")
        include("${ABC_SDK_PRODUCT_ROOT}/cmake/UiIdentity.cmake")
    endif()
    set(_abc_defaults
        ABC_UI_COMPATIBILITY_ROUTE_ALIAS CompatibilityAlias
        ABC_UI_COMPATIBILITY_ROUTE_KEY compatibility
        ABC_UI_SETTINGS_SCHEMA_VERSION 1
        ABC_UI_NOTICE_PERSIST_SCROLL 0
        ABC_UI_HAS_HORIZONTAL_LAYOUT 1
        ABC_UI_MODEL_OWNS_CONTROL_REVISION 0
        ABC_UI_ALLOW_SHARED_GPU_TEXTURES 1
        ABC_UI_PHYSICAL_HOTKEY_EDGES 0
        ABC_UI_HOOK_HAS_KIND_COLUMN 1
        ABC_UI_FLAT_CONTENT_STYLE 0
        ABC_UI_LAYOUT_ALPHA_USES_STICKERS 1
        ABC_UI_SNAPSHOT_EAGER_PENDING_OPERATIONS 0
        ABC_UI_CONTACT_ON_CATALOG_WORKER 0
        ABC_UI_CONTACT_FLAT_DISCORD 0
        ABC_UI_DRAW_SUPPRESSION_UNTIL_DRAIN 0
        ABC_UI_THEME_OPTIMISTIC_PREVIEW 0
        ABC_UI_FORCE_MANAGEMENT_VISIBLE_WHEN_SUPPRESSED 0
        ABC_UI_REQUIRE_FULL_SERVICE_TABLE 0
        ABC_UI_WINDOW_MATERIAL_POLICY 0
        ABC_UI_GLASS_EXTERNAL_IMPLEMENTATION 0
        ABC_UI_GLASS_RETAIN_SURFACE_ALPHA 0
        ABC_UI_GLASS_FLOAT_VALUE_COLUMN_MINIMUM 0
        ABC_UI_GLASS_EXPOSE_TAB_TRAILING_HEIGHT 1
        ABC_UI_PALETTE_HUB_TOKEN HubAlias
        ABC_UI_HUB_PALETTE_ID testhub
        ABC_UI_PALETTE_CUSTOM_BEFORE_NAIWA 0
        ABC_UI_EMPTY_SHELL_SURFACE_FILLS 1
        ABC_UI_FONT_FULL_CHINESE 0
        ABC_UI_THEME_INITIAL_NAIWA 0
        ABC_UI_OPAQUE_WINDOW_SURFACE 0
        ABC_UI_PALETTE_NAIWA_FIRST 0)
    while(_abc_defaults)
        list(POP_FRONT _abc_defaults _abc_key _abc_value)
        if(NOT DEFINED ${_abc_key})
            set(${_abc_key} "${_abc_value}")
        endif()
    endwhile()
    if(NOT DEFINED ABC_UI_SETTINGS_COMPATIBILITY_ROUTE)
        set(ABC_UI_SETTINGS_COMPATIBILITY_ROUTE "")
    endif()
    if(NOT DEFINED ABC_UI_FONT_NAME_PREFIX)
        set(ABC_UI_FONT_NAME_PREFIX "Test host ")
    endif()
    if(NOT DEFINED ABC_UI_DEVELOPER_SEARCH_KEYWORDS)
        set(ABC_UI_DEVELOPER_SEARCH_KEYWORDS "services hooks memory compatibility")
    endif()
    set(_abc_ui_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/ui")
    configure_file("${_abc_ui_root}/ui_config.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/ui_config.hpp" @ONLY)
    configure_file("${_abc_ui_root}/ui_theme_config.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/ui_theme_config.hpp" @ONLY)
    abc_static_library(abc_ui_core
        "${_abc_ui_root}/input_service.cpp"
        "${_abc_ui_root}/ui_resource_registry.cpp"
        "${_abc_ui_root}/ui_resource_decoder.cpp"
        "${_abc_ui_root}/plugin_ui_bridge.cpp")
    target_include_directories(abc_ui_core PUBLIC "${_abc_ui_root}/include")
    target_link_libraries(abc_ui_core PUBLIC abc_plugin_ui_contracts PRIVATE windowscodecs ole32)
    set(_abc_palette_source "${_abc_ui_root}/platform_ui_palette.cpp")
    if(ABC_UI_BUILD_SHELL AND NOT ABC_UI_GLASS_EXTERNAL_IMPLEMENTATION)
        set(_abc_palette_source)
    endif()
    abc_static_library(abc_ui
        "${_abc_ui_root}/platform_settings.cpp"
        "${_abc_ui_root}/platform_notice.cpp"
        "${_abc_ui_root}/platform_ui_layout.cpp"
        "${_abc_ui_root}/platform_ui_model.cpp"
        "${_abc_ui_root}/platform_ui_operations.cpp"
        ${_abc_palette_source})
    target_include_directories(abc_ui PUBLIC "${_abc_ui_root}/include")
    target_link_libraries(abc_ui PUBLIC abc_ui_core abc_services abc_i18n abc_repository
        PRIVATE nlohmann_json::nlohmann_json winhttp)
    if(TARGET abc_plugin_host)
        target_link_libraries(abc_ui PUBLIC abc_plugin_host)
    endif()
    if(ABC_UI_BUILD_SHELL)
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ABCFrameworkUiShaders.cmake")
        if(NOT ABC_UI_GLASS_EXTERNAL_IMPLEMENTATION)
            abc_configure_ui_shaders(abc_ui)
        endif()
        if(ABC_UI_IMGUI_TARGET)
            add_library(abc_imgui INTERFACE)
            target_link_libraries(abc_imgui INTERFACE ${ABC_UI_IMGUI_TARGET})
        else()
            _abc_framework_reuse_source(imgui imgui)
            FetchContent_Declare(imgui
                URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9b.zip
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
            FetchContent_MakeAvailable(imgui)
            abc_static_library(abc_imgui
                "${imgui_SOURCE_DIR}/imgui.cpp" "${imgui_SOURCE_DIR}/imgui_draw.cpp"
                "${imgui_SOURCE_DIR}/imgui_tables.cpp" "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
                "${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
                "${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp")
            target_include_directories(abc_imgui PUBLIC "${imgui_SOURCE_DIR}")
            set_property(TARGET abc_imgui PROPERTY ABC_IMGUI_SOURCE_DIR "${imgui_SOURCE_DIR}")
            target_link_libraries(abc_imgui PRIVATE d3d11 dxgi dwmapi.lib)
            if(ABC_BUILD_RENDER)
                set_source_files_properties("${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp"
                    "${imgui_SOURCE_DIR}/backends/imgui_impl_dx12.cpp"
                    PROPERTIES COMPILE_DEFINITIONS "D3DCompile=${ABC_BRAND_PASCAL}ImguiD3DCompile")
                set_source_files_properties("${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp"
                    PROPERTIES COMPILE_DEFINITIONS "LoadLibraryA=${ABC_BRAND_PASCAL}ImguiWin32LoadLibraryA")
            endif()
        endif()
        target_sources(abc_ui PRIVATE
            "${_abc_ui_root}/host_ui_service.cpp" "${_abc_ui_root}/embedded_ui.cpp"
            "${_abc_ui_root}/ui_service_registry.cpp" "${_abc_ui_root}/platform_host.cpp"
            "${_abc_ui_root}/standalone_ui_resource_render_backend.cpp")
        if(NOT ABC_UI_GLASS_EXTERNAL_IMPLEMENTATION)
            set(_abc_engines "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines")
            # Vendor shader and Win32 shims have no host-shell link dependency.
            # Both material backends share the same bytecode/callback owner.
            abc_static_library(abc_render_shader_bytecode
                "${_abc_engines}/render_common/liquid_glass_internal.cpp"
                "${_abc_engines}/render_common/imgui_shader_shim.cpp"
                "${_abc_engines}/render_common/imgui_win32_loader.cpp")
            set(_abc_imgui_headers_target abc_imgui)
            if(ABC_UI_IMGUI_TARGET)
                set(_abc_imgui_headers_target "${ABC_UI_IMGUI_TARGET}")
            endif()
            target_include_directories(abc_render_shader_bytecode PUBLIC
                "${_abc_engines}/render_common/include" "${_abc_ui_root}/include"
                PRIVATE "$<TARGET_PROPERTY:${_abc_imgui_headers_target},INTERFACE_INCLUDE_DIRECTORIES>")
            abc_configure_render_shaders(abc_render_shader_bytecode)
            target_link_libraries(abc_imgui INTERFACE abc_render_shader_bytecode)
            abc_static_library(abc_ui_materials
                "${_abc_ui_root}/liquid_glass.cpp"
                "${_abc_ui_root}/platform_ui_theme.cpp"
                "${_abc_ui_root}/platform_ui_palette.cpp"
                "${_abc_engines}/render_dx11/liquid_glass.cpp")
            target_include_directories(abc_ui_materials PUBLIC "${_abc_ui_root}/include"
                "${_abc_engines}/render_common/include")
            target_link_libraries(abc_ui_materials PUBLIC abc_render_shader_bytecode abc_imgui
                PRIVATE d3d11 dxgi dxguid)
            abc_configure_render_shaders(abc_ui_materials)
            target_link_libraries(abc_ui PUBLIC abc_ui_materials)
        else()
            target_sources(abc_ui PRIVATE "${_abc_ui_root}/platform_ui_theme.cpp")
        endif()
        target_link_libraries(abc_ui PUBLIC abc_imgui PRIVATE
            d3d11 dxgi dwmapi.lib shell32 ole32 oleaut32)
    endif()
    set(ABC_UI_SHADER_HEADERS "${ABC_UI_SHADER_HEADERS}" PARENT_SCOPE)
endfunction()
