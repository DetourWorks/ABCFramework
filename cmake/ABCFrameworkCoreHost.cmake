include_guard(GLOBAL)

function(abc_configure_core_host)
    if(TARGET abc_core_host)
        return()
    endif()
    set(_abc_host "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/core_host")
    abc_static_library(abc_core_host
        "${_abc_host}/core_host.cpp")
    target_include_directories(abc_core_host PUBLIC "${_abc_host}/include")
    target_link_libraries(abc_core_host PUBLIC
        abc_runtime
        abc_hook
        abc_platform_memory
        abc_platform_windows
        abc_services
        abc_i18n
        abc_diagnostics
        abc_repository
        abc_plugin_host
        abc_ui
        nlohmann_json::nlohmann_json)
endfunction()
