include_guard(GLOBAL)
function(abc_configure_engine_ue)
    if(TARGET abc_engine_ue)
        return()
    endif()
    set(_abc_engine "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue")
    set(ABC_SCHEMA_METADATA "")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../schemas/templates/build-profile.schema.json.in"
        "${CMAKE_CURRENT_BINARY_DIR}/generated/ue-build-profile.schema.json" @ONLY)
    file(READ "${CMAKE_CURRENT_BINARY_DIR}/generated/ue-build-profile.schema.json"
        ABC_UE_BUILD_PROFILE_SCHEMA_JSON)
    configure_file("${_abc_engine}/build_profile_schema.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/ue/build_profile_schema.hpp" @ONLY)
    file(GLOB _abc_sources CONFIGURE_DEPENDS "${_abc_engine}/*.cpp")
    if(NOT ABC_UI_BUILD_SHELL)
        list(REMOVE_ITEM _abc_sources "${_abc_engine}/platform_host_page_provider.cpp")
    endif()
    abc_static_library(abc_engine_ue ${_abc_sources})
    target_include_directories(abc_engine_ue PUBLIC "${_abc_engine}/include")
    target_link_libraries(abc_engine_ue PUBLIC abc_runtime abc_hook abc_platform_memory
        abc_platform_windows abc_plugin_host abc_ui PRIVATE abc_repository
        nlohmann_json::nlohmann_json nlohmann_json_schema_validator::validator bcrypt Version)
    if(ABC_UI_BUILD_SHELL)
        target_link_libraries(abc_engine_ue PRIVATE abc_imgui)
    endif()
endfunction()
