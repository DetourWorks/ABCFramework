include_guard(GLOBAL)
function(abc_configure_engine_ue5)
    set(_abc_engine "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue5")
    set(ABC_SCHEMA_METADATA "")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../schemas/templates/build-profile.schema.json.in"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/ue5-build-profile.schema.json" @ONLY)
    file(READ "${CMAKE_CURRENT_BINARY_DIR}/generated/ue5-build-profile.schema.json"
        ABC_UE5_BUILD_PROFILE_SCHEMA_JSON)
    configure_file("${_abc_engine}/build_profile_schema.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/ue5/build_profile_schema.hpp" @ONLY)
    file(GLOB _abc_sources CONFIGURE_DEPENDS "${_abc_engine}/*.cpp")
    if(NOT ABC_SDK_HAS_MODS)
        list(FILTER _abc_sources EXCLUDE REGEX "/pak_mod_runtime\\.cpp$")
    endif()
    if(NOT ABC_UI_BUILD_SHELL)
        list(FILTER _abc_sources EXCLUDE REGEX "/platform_host_page_provider\\.cpp$")
    endif()
    # Keep the native container/catalog compilation policy after moving these sources.
    set_source_files_properties("${_abc_engine}/pak_mod_catalog.cpp"
        "${_abc_engine}/mod_group_names.cpp" "${_abc_engine}/mod_container.cpp"
        PROPERTIES COMPILE_OPTIONS "/GL-")
    abc_static_library(abc_engine_ue5 ${_abc_sources})
    target_include_directories(abc_engine_ue5 PUBLIC "${_abc_engine}/include")
    target_link_libraries(abc_engine_ue5 PUBLIC abc_runtime abc_hook abc_platform_memory
        abc_platform_windows abc_plugin_host abc_ui PRIVATE abc_repository abc_blake3
        nlohmann_json::nlohmann_json nlohmann_json_schema_validator::validator bcrypt Version)
    if(ABC_UI_BUILD_SHELL)
        target_link_libraries(abc_engine_ue5 PRIVATE abc_imgui)
    endif()
endfunction()
