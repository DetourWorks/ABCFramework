include_guard(GLOBAL)

function(abc_configure_cli_tools)
    if(TARGET abc_cli_tools)
        return()
    endif()
    set(_abc_cli "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/cli_tools")
    abc_static_library(abc_cli_tools
        "${_abc_cli}/diagnostic_cli.cpp"
        "${_abc_cli}/inspect_cli.cpp"
        "${_abc_cli}/injector_cli.cpp"
        "${_abc_cli}/plugin_cli.cpp")
    target_include_directories(abc_cli_tools PUBLIC "${_abc_cli}/include")
    target_link_libraries(abc_cli_tools PUBLIC
        abc_launcher
        abc_plugin_host
        abc_repository
        PRIVATE bcrypt)
endfunction()
