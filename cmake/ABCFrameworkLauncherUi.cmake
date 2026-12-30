include_guard(GLOBAL)

function(abc_configure_launcher_ui)
    if(TARGET abc_launcher_ui)
        return()
    endif()
    set(_abc_launcher_ui_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/launcher_ui")
    abc_static_library(abc_launcher_ui
        "${_abc_launcher_ui_root}/launcher_config.cpp"
        "${_abc_launcher_ui_root}/launcher_app.cpp")
    target_include_directories(abc_launcher_ui PUBLIC
        "${_abc_launcher_ui_root}/include")
    if(TARGET abc_imgui)
        target_link_libraries(abc_launcher_ui PUBLIC abc_imgui)
    endif()
    target_link_libraries(abc_launcher_ui
        PUBLIC abc_launcher abc_ui abc_ui_materials abc_i18n abc_repository abc_services abc_platform_windows
        PRIVATE nlohmann_json::nlohmann_json
            d3d11 dxgi dxguid dcomp dwmapi winhttp shell32 ole32 comdlg32 windowscodecs)
    # Launcher UI is a desktop executable library (not manual-mapped), keep standard /W3 for ImGui interop.
    target_compile_options(abc_launcher_ui PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/W3>)
endfunction()
