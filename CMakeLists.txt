cmake_minimum_required(VERSION 3.22)
set(ABC_FRAMEWORK_VERSION "" CACHE STRING "Optional ABCFramework version override (defaults to nearest v* Git tag or 0.0.0)")
include(cmake/ABCFrameworkVersion.cmake)
abc_resolve_framework_version(ABC_FRAMEWORK_PROJECT_VERSION ABC_FRAMEWORK_VERSION_STRING)
project(ABCFramework VERSION "${ABC_FRAMEWORK_PROJECT_VERSION}" LANGUAGES C CXX)
if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The shared runtime requires Windows x64")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC AND CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    # Embed object debug info (/Z7) instead of sharing per-target .pdb (/Zi) so
    # parallel Ninja compiles and sccache never contend on mspdbsrv.exe (C1041).
    foreach(_abc_z7_var IN ITEMS
            CMAKE_C_FLAGS_DEBUG CMAKE_CXX_FLAGS_DEBUG
            CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO)
        string(REPLACE "/Zi" "/Z7" ${_abc_z7_var} "${${_abc_z7_var}}")
    endforeach()
endif()
if(NOT ABC_BRAND_PASCAL)
    set(ABC_BRAND_PASCAL AbcTest)
    set(ABC_BRAND_UPPER ABCTEST)
    set(ABC_BRAND_LOWER abctest)
    set(ABC_IMPL_NS abctest_fw)
    set(ABC_GAME_ID test)
endif()
option(ABC_ENABLE_LITERAL_OBFUSCATION "Encrypt brand literals at compile time" OFF)
option(ABC_BUILD_INFRASTRUCTURE "Build the shared platform, services and delivery infrastructure" ON)
option(ABC_BUILD_PLUGIN_HOST "Build the shared plugin host" ON)
option(ABC_BUILD_UI "Build the shared UI services" ON)
set(_abc_ui_shell_default OFF)
if(ABC_SDK_PRODUCT_ROOT)
    set(_abc_ui_shell_default ON)
endif()
option(ABC_UI_BUILD_SHELL "Build the platform shell and ImGui services" ${_abc_ui_shell_default})
option(ABC_BUILD_LAUNCHER_UI "Build the shared Liquid Glass desktop launcher UI" ${ABC_UI_BUILD_SHELL})
option(ABC_BUILD_CLI_TOOLS "Build the shared diagnostic, injector, and plugin CLI runners" ON)
option(ABC_BUILD_CORE_HOST "Build the shared runtime core host composition root" ${ABC_BUILD_UI})
option(ABC_BUILD_RENDER "Build the shared embedded rendering suites" ${ABC_UI_BUILD_SHELL})
include(cmake/ABCFrameworkEngineFeatures.cmake)
include(cmake/ABCFrameworkInfrastructure.cmake)
abc_initialize_framework_features()
if(NOT ABC_LITERAL_KEY)
    string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef _abc_key)
    set(ABC_LITERAL_KEY "0x${_abc_key}ULL" CACHE INTERNAL "Build-specific literal key")
endif()
set(ABC_GENERATED_INCLUDE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
file(MAKE_DIRECTORY "${ABC_GENERATED_INCLUDE_DIR}/abc")
configure_file(core/base/brand_config.hpp.in "${ABC_GENERATED_INCLUDE_DIR}/abc/brand_config.hpp" @ONLY)
include(cmake/ABCFrameworkBrandSdk.cmake)
abc_configure_brand_sdk()
include(cmake/ABCFrameworkDependencies.cmake)
add_library(abc_tls_free_compile_options INTERFACE)
target_compile_options(abc_tls_free_compile_options INTERFACE
    $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/Zc:threadSafeInit->)
add_library(abc_base INTERFACE)
target_include_directories(abc_base INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/core/base/include" "${ABC_GENERATED_INCLUDE_DIR}")
if(ABC_SDK_PRODUCT_ROOT)
    target_include_directories(abc_base INTERFACE "${ABC_SDK_PRODUCT_ROOT}/include")
endif()
target_compile_features(abc_base INTERFACE cxx_std_20)
target_compile_definitions(abc_base INTERFACE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
function(abc_static_library target)
    add_library(${target} STATIC ${ARGN})
    target_link_libraries(${target} PUBLIC abc_base PRIVATE abc_tls_free_compile_options)
    target_compile_options(${target} PRIVATE $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/W4 /permissive- /EHsc /utf-8>)
endfunction()
if(ABC_BUILD_INFRASTRUCTURE)
    abc_framework_define_source_dependencies()
endif()
abc_static_library(abc_plugin_scope core/plugin/plugin_scope.cpp)
target_include_directories(abc_plugin_scope PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core/plugin/include")
abc_static_library(abc_plugin_ui_contracts core/plugin/plugin_ui_contracts.cpp)
target_link_libraries(abc_plugin_ui_contracts PUBLIC abc_plugin_scope)
abc_static_library(abc_runtime
    core/runtime/dispatcher.cpp core/runtime/runtime_dispatchers.cpp
    core/runtime/runtime_session.cpp core/runtime/service_graph.cpp
    core/runtime/service_graph_diagnostics.cpp core/runtime/manual_map_exception.cpp
    core/runtime/adapter_service_registry.cpp)
target_include_directories(abc_runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core/runtime/include")
target_link_options(abc_runtime INTERFACE $<$<CXX_COMPILER_ID:MSVC>:/INCLUDE:${ABC_BRAND_PASCAL}ManualMapCxxThrow>)
abc_static_library(abc_hook
    core/hook/hook_manager.cpp core/hook/minhook_backend.cpp
    core/hook/stub_pool.cpp core/hook/unhooker.cpp core/hook/target_resolver.cpp
    core/hook/address_space_report.cpp core/hook/pointer_slot_strategy.cpp core/hook/thread_quiesce.cpp)
target_include_directories(abc_hook PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/core/hook/include"
    PRIVATE "${minhook_SOURCE_DIR}/src/hde")
target_link_libraries(abc_hook PUBLIC abc_plugin_scope PRIVATE minhook)
if(ABC_BUILD_INFRASTRUCTURE)
    if(MSVC AND NOT CMAKE_ASM_MASM_COMPILER_LOADED)
        enable_language(ASM_MASM)
    endif()
    abc_add_infrastructure()
    if(ABC_BUILD_PLUGIN_HOST)
        include(cmake/ABCFrameworkPluginHost.cmake)
        abc_add_plugin_host()
    endif()
    if(ABC_BUILD_UI)
        include(cmake/ABCFrameworkUi.cmake)
        abc_configure_ui()
    endif()
    if(ABC_BUILD_CLI_TOOLS AND ABC_BUILD_PLUGIN_HOST)
        include(cmake/ABCFrameworkCliTools.cmake)
        abc_configure_cli_tools()
    endif()
    if(ABC_BUILD_CORE_HOST AND ABC_BUILD_PLUGIN_HOST AND ABC_BUILD_UI)
        include(cmake/ABCFrameworkCoreHost.cmake)
        abc_configure_core_host()
    endif()
    if(ABC_BUILD_LAUNCHER_UI)
        if(NOT ABC_UI_BUILD_SHELL)
            message(FATAL_ERROR "ABC_BUILD_LAUNCHER_UI requires ABC_UI_BUILD_SHELL")
        endif()
        include(cmake/ABCFrameworkLauncherUi.cmake)
        abc_configure_launcher_ui()
    endif()
    if(ABC_BUILD_RENDER)
        if(NOT ABC_UI_BUILD_SHELL)
            message(FATAL_ERROR "Rendering suites require ABC_UI_BUILD_SHELL")
        endif()
        include(cmake/ABCFrameworkRender.cmake)
        abc_configure_render()
    endif()
    if(ABC_ENGINE_ENABLE_UE4)
        include(cmake/ABCFrameworkUE4.cmake)
        abc_configure_engine_ue4()
    endif()
    if(ABC_ENGINE_ENABLE_UE5)
        include(cmake/ABCFrameworkUE5.cmake)
        abc_configure_engine_ue5()
    endif()
    if(ABC_ENGINE_ENABLE_UNITY)
        include(cmake/ABCFrameworkUnity.cmake)
        abc_configure_engine_unity()
    endif()
endif()
set(_abc_tests_default OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(_abc_tests_default ON)
endif()
option(ABC_BUILD_TESTS "Build ABCFramework integration tests" ${_abc_tests_default})
if(ABC_BUILD_TESTS)
    if(NOT ABC_BUILD_INFRASTRUCTURE)
        message(FATAL_ERROR "ABC_BUILD_TESTS requires ABC_BUILD_INFRASTRUCTURE=ON")
    endif()
    enable_testing()
    add_subdirectory(tests)
endif()
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(ABC_FRAMEWORK_PUBLIC_INCLUDE_DIRS
        "${ABC_GENERATED_INCLUDE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/core/base/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/runtime/include" "${CMAKE_CURRENT_SOURCE_DIR}/core/plugin/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/hook/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/platform/windows/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/services/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/i18n/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/diagnostics/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/repository/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/launcher/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/launcher_ui/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/cli_tools/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/core_host/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/bootstrap/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/core/ui/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/render/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/render_dx11/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/render_dx12/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/ue/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/ue4/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/ue5/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/engines/unity/include" PARENT_SCOPE)
    set(ABC_GENERATED_INCLUDE_DIR "${ABC_GENERATED_INCLUDE_DIR}" PARENT_SCOPE)
    set(ABC_UI_SHADER_HEADERS "${ABC_UI_SHADER_HEADERS}" PARENT_SCOPE)
    set(ABC_RENDER_SHADER_HEADERS "${ABC_RENDER_SHADER_HEADERS}" PARENT_SCOPE)
endif()
