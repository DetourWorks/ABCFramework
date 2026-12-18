function(abc_add_plugin_host)
    set(_abc_plugin_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/plugin")
    set(_abc_plugin_sources
        ipc_registry plugin_capability_policy plugin_catalog plugin_compatibility
        plugin_config_watcher plugin_dependency_resolver plugin_enablement
        plugin_file_watcher plugin_native_dependency plugin_profile plugin_runtime
        plugin_shadow_store scoped_platform_services plugin_manager plugin_host
        win32_plugin_module_loader manual_map_plugin_module_loader plugin_manual_map)
    set(_abc_plugin_paths)
    foreach(_abc_source IN LISTS _abc_plugin_sources)
        list(APPEND _abc_plugin_paths "${_abc_plugin_root}/${_abc_source}.cpp")
    endforeach()
    abc_static_library(abc_plugin_host ${_abc_plugin_paths})
    target_include_directories(abc_plugin_host PUBLIC "${_abc_plugin_root}/include")
    target_link_libraries(abc_plugin_host
        PUBLIC abc_runtime abc_repository abc_platform_windows abc_hook abc_services abc_i18n abc_plugin_ui_contracts
        PRIVATE abc_diagnostics nlohmann_json::nlohmann_json nlohmann_json_schema_validator::validator
            psapi shell32 ole32 advapi32)
endfunction()
