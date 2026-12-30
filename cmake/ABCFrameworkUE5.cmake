include_guard(GLOBAL)
function(abc_configure_engine_ue5)
    if(TARGET abc_engine_ue5)
        return()
    endif()
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ABCFrameworkUE.cmake")
    abc_configure_engine_ue()
    set(_abc_engine "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue5")
    set(_abc_sources
        "${_abc_engine}/plugin_capabilities.cpp"
        "${_abc_engine}/plugin_service_extension.cpp")
    if(ABC_UE_ENABLE_MODS)
        list(APPEND _abc_sources
            "${_abc_engine}/pak.cpp"
            "${_abc_engine}/pak_mod_catalog.cpp"
            "${_abc_engine}/mod_compatibility.cpp"
            "${_abc_engine}/mod_container.cpp"
            "${_abc_engine}/mod_group_names.cpp")
        if(ABC_SDK_HAS_MODS)
            list(APPEND _abc_sources "${_abc_engine}/pak_mod_runtime.cpp")
        endif()
        if(ABC_UI_BUILD_SHELL)
            list(APPEND _abc_sources "${_abc_engine}/platform_host_page_provider.cpp")
        endif()
        # Keep the native container/catalog compilation policy after moving these sources.
        set_source_files_properties("${_abc_engine}/pak_mod_catalog.cpp"
            "${_abc_engine}/mod_group_names.cpp" "${_abc_engine}/mod_container.cpp"
            PROPERTIES COMPILE_OPTIONS "/GL-")
    endif()
    abc_static_library(abc_engine_ue5 ${_abc_sources})
    target_include_directories(abc_engine_ue5 PUBLIC "${_abc_engine}/include")
    target_link_libraries(abc_engine_ue5 PUBLIC abc_engine_ue PRIVATE nlohmann_json::nlohmann_json)
    if(ABC_UE_ENABLE_MODS)
        target_compile_definitions(abc_engine_ue5 PUBLIC ABC_UE5_HAS_MODS=1)
        target_link_libraries(abc_engine_ue5 PRIVATE abc_blake3)
        if(ABC_UI_BUILD_SHELL)
            target_link_libraries(abc_engine_ue5 PRIVATE abc_imgui)
        endif()
    else()
        target_compile_definitions(abc_engine_ue5 PUBLIC ABC_UE5_HAS_MODS=0)
    endif()
endfunction()
