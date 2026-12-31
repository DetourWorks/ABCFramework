# ABCFramework formal integration test suites (CTest).
# Enabled by default for standalone ABCFramework builds and OFF when consumed
# as a subproject by downstream products unless -DABC_BUILD_TESTS=ON is passed.

function(abc_add_integration_test target source)
    cmake_parse_arguments(ARG "" "" "LIBS;LABELS;DEFS;DEPENDS" ${ARGN})
    add_executable(${target} "${source}")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${target} PRIVATE abc_base ${ARG_LIBS})
    target_compile_options(${target} PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/W4 /permissive- /EHsc /utf-8>)
    if(ARG_DEFS)
        target_compile_definitions(${target} PRIVATE ${ARG_DEFS})
    endif()
    if(ARG_DEPENDS)
        add_dependencies(${target} ${ARG_DEPENDS})
    endif()
    add_test(NAME ${target} COMMAND ${target})
    if(ARG_LABELS)
        set_tests_properties(${target} PROPERTIES LABELS "${ARG_LABELS}")
    endif()
    set_tests_properties(${target} PROPERTIES TIMEOUT 120)
endfunction()

# 1. RuntimeSession, Dispatcher domains, ServiceGraph, PluginScope, and HookV2 chain
abc_add_integration_test(abc_test_runtime_hook test_runtime_hook.cpp
    LIBS abc_runtime abc_hook abc_plugin_scope
    LABELS "core;fast")

# 2. Memory, Pattern, ReliableStorage, StructuredLogger, i18n, SignatureUpdater, Config, MemoryFiles
abc_add_integration_test(abc_test_platform_services test_platform_services.cpp
    LIBS abc_platform_memory abc_platform_windows abc_services abc_i18n abc_diagnostics abc_hook
    LABELS "core;fast")

# 3. Real C ABI sample plugin DLL + PluginManager lifecycle/IPC/config/i18n/profile + SafeZip/SemVer
if(ABC_BUILD_PLUGIN_HOST)
    add_library(abc_test_sample_plugin SHARED sample_plugin.cpp)
    target_link_libraries(abc_test_sample_plugin PRIVATE abc_base)
    target_compile_options(abc_test_sample_plugin PRIVATE
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,$<CXX_COMPILER_ID:MSVC>>:/W4 /permissive- /EHsc /utf-8>)
    set_target_properties(abc_test_sample_plugin PROPERTIES
        OUTPUT_NAME "abc_test_sample_plugin"
        PREFIX "")

    abc_add_integration_test(abc_test_plugin_repository test_plugin_repository.cpp
        LIBS abc_plugin_host abc_ui_core abc_repository abc_services abc_i18n abc_platform_memory abc_platform_windows abc_hook abc_miniz nlohmann_json::nlohmann_json
        DEFS "ABC_TEST_SAMPLE_PLUGIN_PATH=\"$<TARGET_FILE:abc_test_sample_plugin>\""
        DEPENDS abc_test_sample_plugin
        LABELS "plugin;fast")
endif()

# 4. UI Core (InputService, WIC decode, PlatformSettings, PlatformNotice)
#    plus ImGui PlatformHost offscreen shell lifecycle when ABC_UI_BUILD_SHELL=ON
if(ABC_BUILD_UI)
    set(_abc_ui_test_libs abc_ui abc_ui_core abc_services abc_i18n)
    set(_abc_ui_test_defs "ABC_TEST_HAS_UI_SHELL=0")
    if(ABC_BUILD_PLUGIN_HOST)
        list(APPEND _abc_ui_test_libs abc_plugin_host abc_hook abc_platform_memory)
    endif()
    if(ABC_UI_BUILD_SHELL)
        list(APPEND _abc_ui_test_libs abc_imgui)
        set(_abc_ui_test_defs "ABC_TEST_HAS_UI_SHELL=1")
    endif()
    abc_add_integration_test(abc_test_ui_core test_ui_core.cpp
        LIBS ${_abc_ui_test_libs}
        DEFS ${_abc_ui_test_defs}
        LABELS "ui;fast")
endif()

# 5. Embedded DX11 / DX12 rendering integration on WARP software adapter
if(ABC_BUILD_RENDER)
    set(_abc_render_test_libs abc_render abc_ui abc_imgui d3d11 dxgi)
    set(_abc_render_test_defs)
    if(TARGET abc_render_dx11)
        list(APPEND _abc_render_test_libs abc_render_dx11)
        list(APPEND _abc_render_test_defs "ABC_TEST_HAS_DX11=1")
    else()
        list(APPEND _abc_render_test_defs "ABC_TEST_HAS_DX11=0")
    endif()
    if(TARGET abc_render_dx12)
        list(APPEND _abc_render_test_libs abc_render_dx12 d3d12)
        list(APPEND _abc_render_test_defs "ABC_TEST_HAS_DX12=1")
    else()
        list(APPEND _abc_render_test_defs "ABC_TEST_HAS_DX12=0")
    endif()
    abc_add_integration_test(abc_test_render_dx test_render_dx.cpp
        LIBS ${_abc_render_test_libs}
        DEFS ${_abc_render_test_defs}
        LABELS "render;gpu")
endif()

# 6. Generic UE4 engine kit integration (synthetic Float32 memory & profiles, no game process)
if(ABC_ENGINE_ENABLE_UE4)
    abc_add_integration_test(abc_test_engine_ue4 test_engine_ue4.cpp
        LIBS abc_engine_ue4 abc_hook abc_platform_memory abc_services nlohmann_json::nlohmann_json
        LABELS "ue4;fast")
endif()

# 7. Generic UE5 engine kit integration (synthetic Float64 LWC memory & pak containers, no game process)
if(ABC_ENGINE_ENABLE_UE5)
    set(_abc_ue5_test_libs abc_engine_ue5 abc_hook abc_platform_memory abc_services nlohmann_json::nlohmann_json)
    if(ABC_UE_ENABLE_MODS)
        list(APPEND _abc_ue5_test_libs abc_blake3)
    endif()
    abc_add_integration_test(abc_test_engine_ue5 test_engine_ue5.cpp
        LIBS ${_abc_ue5_test_libs}
        LABELS "ue5;fast")
endif()

# 7. Generic Unity/IL2CPP engine kit integration (synthetic metadata & profiles, no game process)
if(ABC_ENGINE_ENABLE_UNITY)
    abc_add_integration_test(abc_test_engine_unity test_engine_unity.cpp
        LIBS abc_engine_unity abc_hook abc_platform_memory abc_services nlohmann_json::nlohmann_json
        LABELS "unity;fast")
endif()

# 8. Shared UE runtime/tick/compatibility page contract tests
if((ABC_ENGINE_ENABLE_UE4 OR ABC_ENGINE_ENABLE_UE5) AND ABC_UI_BUILD_SHELL)
    abc_add_integration_test(abc_test_ue_shared test_ue_shared.cpp
        LIBS abc_engine_ue abc_hook abc_platform_memory abc_services abc_ui nlohmann_json::nlohmann_json
        LABELS "ue;fast")
endif()

# 9. Reusable CoreHostApp lifecycle & validation contract tests
if(TARGET abc_core_host)
    abc_add_integration_test(abc_test_core_host test_core_host.cpp
        LIBS abc_core_host abc_runtime abc_hook abc_plugin_host abc_services abc_i18n abc_diagnostics abc_platform_memory abc_platform_windows nlohmann_json::nlohmann_json
        LABELS "core_host;fast")
endif()

# 10. Reusable CLI tools (diagnostic_cli / plugin_cli) contract tests
if(TARGET abc_cli_tools AND TARGET abc_test_sample_plugin)
    abc_add_integration_test(abc_test_cli_tools test_cli_tools.cpp
        LIBS abc_cli_tools abc_plugin_host abc_services abc_platform_memory abc_platform_windows abc_miniz nlohmann_json::nlohmann_json
        DEFS "ABC_TEST_SAMPLE_PLUGIN_PATH=\"$<TARGET_FILE:abc_test_sample_plugin>\""
        DEPENDS abc_test_sample_plugin
        LABELS "cli_tools;fast")
endif()

# 11. Reusable Launcher UI config & markdown release notes contract tests
if(TARGET abc_launcher_ui)
    abc_add_integration_test(abc_test_launcher_ui test_launcher_ui.cpp
        LIBS abc_launcher_ui abc_ui abc_services abc_i18n nlohmann_json::nlohmann_json
        LABELS "launcher_ui;fast")
endif()
