include_guard(GLOBAL)

function(abc_initialize_framework_features)
    set(_abc_defaults
        ABC_ENABLE_MCP OFF ABC_ENABLE_PACKET_CAPTURE OFF
        ABC_ENABLE_LAUNCHER_ARCHIVE OFF ABC_I18N_ENABLE_ZH_TW OFF
        ABC_CONFIG_EMPTY_PIPE_PREFIX OFF
        ABC_CONFIG_ACTOR_SNAPSHOT_OPTION OFF ABC_CONFIG_PROFILE_DIRECTORY_OPTIONS OFF
        ABC_CONFIG_DIRECT_POSITION_OPTION OFF ABC_CONFIG_CUSTOM_TELEMETRY_ENDPOINT OFF
        ABC_WEBSOCKET_STARTUP_PORT_OFFSET 0 ABC_REPOSITORY_PROFILE_KIND profile
        ABC_REPOSITORY_HAS_LEGACY_PROFILE_ALIAS 0 ABC_REPOSITORY_LEGACY_PROFILE_ALIAS UnusedProfile
        ABC_RUNTIME_VERSION_STRING 1.0.0 ABC_MANUAL_MAP_STRATEGY STANDARD
        ABC_TELEMETRY_POW_HEADER_PREFIX X-Telemetry
        ABC_GAME_EXECUTABLE Game.exe ABC_RELEASE_REPOSITORY AbcTest/AbcTest
        ABC_LAUNCHER_RELEASE_SHARE_LINKS OFF ABC_LAUNCHER_RELEASE_PROCESS_IMAGE_NAME OFF
        ABC_LAUNCHER_ENABLE_PROXY_TOOLS OFF ABC_LAUNCHER_ARMED_EVENT_SUFFIX .Launcher.Armed)
    while(_abc_defaults)
        list(POP_FRONT _abc_defaults _abc_key _abc_value)
        if(NOT DEFINED ${_abc_key})
            set(${_abc_key} "${_abc_value}" PARENT_SCOPE)
        endif()
    endwhile()
    foreach(_abc_empty ABC_DEFAULT_TELEMETRY_ENDPOINT ABC_RELEASE_QUARK_URL ABC_RELEASE_BAIDU_URL
            ABC_CONFIG_LEGACY_TELEMETRY_ENDPOINT ABC_CONFIG_MIGRATED_TELEMETRY_ENDPOINT)
        if(NOT DEFINED ${_abc_empty})
            set(${_abc_empty} "" PARENT_SCOPE)
        endif()
    endforeach()
    if(NOT DEFINED ABC_LAUNCHER_PROCESS_NAMES)
        set(ABC_LAUNCHER_PROCESS_NAMES "Launcher.exe")
        set(ABC_LAUNCHER_PROCESS_NAMES "${ABC_LAUNCHER_PROCESS_NAMES}" PARENT_SCOPE)
    endif()
    if(NOT DEFINED ABC_LAUNCHER_PROCESS_NAMES_INITIALIZER)
        set(_abc_launcher_process_names)
        foreach(_abc_process_name IN LISTS ABC_LAUNCHER_PROCESS_NAMES)
            string(REPLACE "\\" "\\\\" _abc_process_name "${_abc_process_name}")
            string(REPLACE "\"" "\\\"" _abc_process_name "${_abc_process_name}")
            list(APPEND _abc_launcher_process_names "L\"${_abc_process_name}\"")
        endforeach()
        list(JOIN _abc_launcher_process_names ",\n    " _abc_launcher_process_names_initializer)
        set(ABC_LAUNCHER_PROCESS_NAMES_INITIALIZER "${_abc_launcher_process_names_initializer}" PARENT_SCOPE)
    endif()
endfunction()

function(abc_add_infrastructure)
    abc_configure_infrastructure_headers()
    set(_abc_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/..")
    abc_static_library(abc_i18n "${_abc_root}/core/i18n/i18n.cpp")
    target_include_directories(abc_i18n PUBLIC "${_abc_root}/core/i18n/include")
    target_link_libraries(abc_i18n PRIVATE nlohmann_json::nlohmann_json)

    abc_static_library(abc_platform_memory
        "${_abc_root}/core/platform/windows/memory.cpp" "${_abc_root}/core/platform/windows/pattern.cpp"
        "${_abc_root}/core/platform/windows/module_memory_service.cpp"
        "${_abc_root}/core/platform/windows/pattern_service.cpp")
    # Live scans can fault after VirtualQuery; unwind Pattern's temporary vectors before the
    # caller's SEH handler skips the span. /EHsc omits that cleanup for hardware exceptions.
    set_property(SOURCE "${_abc_root}/core/platform/windows/pattern.cpp" APPEND PROPERTY
        COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:MSVC>:/EHa>")
    target_include_directories(abc_platform_memory PUBLIC "${_abc_root}/core/platform/windows/include")
    target_link_libraries(abc_platform_memory PUBLIC psapi)

    abc_static_library(abc_services
        "${_abc_root}/core/services/reliable_storage.cpp" "${_abc_root}/core/services/structured_logger.cpp"
        "${_abc_root}/core/services/log_retention.cpp" "${_abc_root}/core/services/signature_updater.cpp"
        "${_abc_root}/core/services/telemetry.cpp")
    if(ABC_ENABLE_MCP)
        target_sources(abc_services PRIVATE "${_abc_root}/core/services/mcp_service.cpp")
        target_link_libraries(abc_services PUBLIC abc_plugin_scope)
    endif()
    target_include_directories(abc_services PUBLIC "${_abc_root}/core/services/include"
        PRIVATE "${minhook_SOURCE_DIR}/src/hde")
    target_link_libraries(abc_services PUBLIC abc_platform_memory
        PRIVATE nlohmann_json::nlohmann_json minhook bcrypt winhttp shell32 ole32 advapi32)

    abc_static_library(abc_platform_windows
        "${_abc_root}/core/platform/windows/config.cpp" "${_abc_root}/core/platform/windows/web_server.cpp"
        "${_abc_root}/core/platform/windows/websocket_server.cpp" "${_abc_root}/core/platform/windows/memory_files.cpp")
    target_include_directories(abc_platform_windows PUBLIC "${_abc_root}/core/platform/windows/include")
    foreach(_abc_flag ABC_CONFIG_EMPTY_PIPE_PREFIX ABC_CONFIG_ACTOR_SNAPSHOT_OPTION
            ABC_CONFIG_PROFILE_DIRECTORY_OPTIONS ABC_CONFIG_DIRECT_POSITION_OPTION ABC_CONFIG_CUSTOM_TELEMETRY_ENDPOINT)
        target_compile_definitions(abc_platform_windows PRIVATE ${_abc_flag}=$<BOOL:${${_abc_flag}}>)
    endforeach()
    target_compile_definitions(abc_platform_windows PRIVATE ABC_WEBSOCKET_STARTUP_PORT_OFFSET=${ABC_WEBSOCKET_STARTUP_PORT_OFFSET})
    target_link_libraries(abc_platform_windows PUBLIC abc_platform_memory abc_services abc_i18n abc_hook
        PRIVATE ws2_32 bcrypt)

    abc_static_library(abc_diagnostics
        "${_abc_root}/core/diagnostics/analyzer.cpp" "${_abc_root}/core/diagnostics/crash_reporter.cpp"
        "${_abc_root}/core/diagnostics/diagnostic_pipe_service.cpp" "${_abc_root}/core/diagnostics/json.cpp"
        "${_abc_root}/core/diagnostics/pipe_server.cpp")
    target_include_directories(abc_diagnostics PUBLIC "${_abc_root}/core/diagnostics/include")
    target_link_libraries(abc_diagnostics PUBLIC abc_platform_windows PRIVATE nlohmann_json::nlohmann_json advapi32)
    if(ABC_ENABLE_PACKET_CAPTURE)
        abc_static_library(abc_packet_capture "${_abc_root}/core/diagnostics/npcap_capture.cpp"
            "${_abc_root}/core/diagnostics/udp_packet_parser.cpp")
        target_include_directories(abc_packet_capture PUBLIC "${_abc_root}/core/diagnostics/include")
        target_link_libraries(abc_packet_capture PRIVATE ws2_32)
    endif()

    abc_static_library(abc_repository
        "${_abc_root}/core/repository/artifact_bundle.cpp" "${_abc_root}/core/repository/artifact_crypto.cpp"
        "${_abc_root}/core/repository/plugin_list.cpp" "${_abc_root}/core/repository/plugin_repository_config.cpp"
        "${_abc_root}/core/repository/repository_configuration.cpp" "${_abc_root}/core/repository/repository_coordinator.cpp"
        "${_abc_root}/core/repository/repository_index.cpp" "${_abc_root}/core/repository/repository_network.cpp"
        "${_abc_root}/core/repository/repository_policy.cpp" "${_abc_root}/core/repository/runtime_launch.cpp"
        "${_abc_root}/core/repository/safe_zip.cpp" "${_abc_root}/core/repository/update_transaction.cpp"
        "${_abc_root}/core/repository/semver.cpp" "${_abc_root}/core/repository/plugin_manifest.cpp"
        "${_abc_root}/core/repository/plugin_package.cpp")
    target_include_directories(abc_repository PUBLIC "${_abc_root}/core/repository/include")
    target_link_libraries(abc_repository PUBLIC nlohmann_json::nlohmann_json
        PRIVATE nlohmann_json_schema_validator::validator abc_miniz bcrypt winhttp shlwapi)

    if(ABC_MANUAL_MAP_STRATEGY STREQUAL "COMPATIBILITY")
        set(_abc_manual_map "${_abc_root}/core/launcher/manual_map_compatibility.cpp"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/manual_map_compatibility_remote.asm")
    else()
        set(_abc_manual_map "${_abc_root}/core/launcher/manual_map.cpp"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/manual_map_remote.asm"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/manual_map_hijack.asm"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/manual_map_load_library.asm")
    endif()
    abc_static_library(abc_launcher ${_abc_manual_map}
        "${_abc_root}/core/launcher/import_procedure.cpp" "${_abc_root}/core/launcher/release_update.cpp")
    target_include_directories(abc_launcher PUBLIC "${_abc_root}/core/launcher/include")
    target_link_libraries(abc_launcher PUBLIC abc_repository PRIVATE advapi32 psapi ole32 oleaut32)
    if(ABC_MANUAL_MAP_STRATEGY STREQUAL "COMPATIBILITY")
        target_link_libraries(abc_launcher PRIVATE taskschd)
    endif()
    if(ABC_LAUNCHER_ENABLE_PROXY_TOOLS)
        target_compile_definitions(abc_launcher PRIVATE LIBARCHIVE_STATIC)
        target_sources(abc_launcher PRIVATE "${_abc_root}/core/launcher/proxy_installation.cpp"
            "${_abc_root}/core/launcher/mod_archive.cpp")
        target_link_libraries(abc_launcher PRIVATE archive_static)
    endif()
    abc_static_library(abc_bootstrap "${_abc_root}/core/bootstrap/bootstrap_client.cpp")
    target_include_directories(abc_bootstrap PUBLIC "${_abc_root}/core/bootstrap/include")
    target_link_libraries(abc_bootstrap PUBLIC abc_repository)
endfunction()

function(abc_chunk_cpp_literal input output)
    string(LENGTH "${input}" _abc_length)
    set(_abc_offset 0)
    set(_abc_result "")
    while(_abc_offset LESS _abc_length)
        math(EXPR _abc_remaining "${_abc_length} - ${_abc_offset}")
        if(_abc_remaining GREATER 8000)
            # Each literal is decoded separately: never split a UTF-8 code point.
            string(SUBSTRING "${input}" ${_abc_offset} 8000 _abc_window)
            string(FIND "${_abc_window}" "\n" _abc_break REVERSE)
            if(_abc_break LESS 0)
                # Compact schemas may have no line breaks. Move the boundary before
                # a partial code point; UTF-8 has at most three continuation bytes.
                set(_abc_count 8000)
                foreach(_abc_utf8_tail RANGE 1 3)
                    math(EXPR _abc_next "${_abc_offset} + ${_abc_count}")
                    string(SUBSTRING "${input}" ${_abc_next} 1 _abc_byte)
                    string(HEX "${_abc_byte}" _abc_byte_hex)
                    if(NOT _abc_byte_hex MATCHES "^[89ab][0-9a-f]$")
                        break()
                    endif()
                    math(EXPR _abc_count "${_abc_count} - 1")
                endforeach()
            else()
                math(EXPR _abc_count "${_abc_break} + 1")
            endif()
        else()
            set(_abc_count ${_abc_remaining})
        endif()
        string(SUBSTRING "${input}" ${_abc_offset} ${_abc_count} _abc_chunk)
        string(APPEND _abc_result "    R\"abc_catalog(${_abc_chunk})abc_catalog\"\n")
        math(EXPR _abc_offset "${_abc_offset} + ${_abc_count}")
    endwhile()
    if(NOT _abc_result)
        set(_abc_result "    \"\"")
    endif()
    set(${output} "${_abc_result}" PARENT_SCOPE)
endfunction()

function(abc_configure_infrastructure_headers)
    file(MAKE_DIRECTORY "${ABC_GENERATED_INCLUDE_DIR}/abc/generated")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/services/services_brand_config.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/services_brand_config.hpp" @ONLY)
    if(ABC_SDK_PRODUCT_ROOT)
        set(_abc_catalog "${ABC_SDK_PRODUCT_ROOT}/locales/host/en-US.json")
        set(_abc_messages "${ABC_SDK_PRODUCT_ROOT}/include/${ABC_BRAND_LOWER}/i18n_messages.inc")
        file(READ "${_abc_catalog}" _abc_catalog_json)
        file(READ "${_abc_messages}" _abc_message_definitions)
        string(REPLACE "${ABC_BRAND_UPPER}_I18N_MESSAGE" "ABC_I18N_MESSAGE"
            _abc_message_definitions "${_abc_message_definitions}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abc_catalog}" "${_abc_messages}")
    else()
        set(_abc_catalog_json "{\"schemaVersion\":1,\"locale\":\"en-US\",\"messages\":{}}")
        set(_abc_message_definitions "// The standalone test brand has no product UI messages.\n")
        if(ABC_BUILD_UI)
            # Standalone tests compile every generic UI branch without depending
            # on any product checkout or changing a product's catalog/enum.
            file(GLOB_RECURSE _abc_ui_message_sources CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/ui/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/ui/*.hpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/launcher_ui/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/launcher_ui/*.hpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue/*.hpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue4/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue4/*.hpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue5/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/ue5/*.hpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/unity/*.cpp"
                "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../engines/unity/*.hpp")
            set(_abc_ui_message_ids)
            foreach(_abc_source IN LISTS _abc_ui_message_sources)
                file(READ "${_abc_source}" _abc_source_text)
                string(REGEX MATCHALL "MessageId::[A-Za-z_][A-Za-z_0-9]*" _abc_matches "${_abc_source_text}")
                foreach(_abc_match IN LISTS _abc_matches)
                    string(REPLACE "MessageId::" "" _abc_id "${_abc_match}")
                    if(NOT _abc_id STREQUAL "Count" AND NOT _abc_id MATCHES "^ABC_")
                        list(APPEND _abc_ui_message_ids "${_abc_id}")
                    endif()
                endforeach()
            endforeach()
            list(REMOVE_DUPLICATES _abc_ui_message_ids)
            list(SORT _abc_ui_message_ids)
            set(_abc_catalog_json "{\"schemaVersion\":1,\"locale\":\"en-US\",\"messages\":{")
            set(_abc_separator "")
            foreach(_abc_id IN LISTS _abc_ui_message_ids)
                string(APPEND _abc_message_definitions "ABC_I18N_MESSAGE(${_abc_id}, \"${_abc_id}\")\n")
                string(APPEND _abc_catalog_json "${_abc_separator}\"${_abc_id}\":\"${_abc_id}\"")
                set(_abc_separator ",")
            endforeach()
            string(APPEND _abc_catalog_json "}}")
        endif()
    endif()
    set(_abc_shared_messages "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/i18n/include/abc/i18n_messages.inc")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abc_shared_messages}")
    file(STRINGS "${_abc_shared_messages}" _abc_common_message_lines REGEX "^ABC_I18N_MESSAGE")
    if(NOT _abc_message_definitions MATCHES "\n$")
        string(APPEND _abc_message_definitions "\n")
    endif()
    foreach(_abc_line IN LISTS _abc_common_message_lines)
        string(REGEX MATCH "ABC_I18N_MESSAGE\\(([A-Za-z_0-9]+)," _abc_match "${_abc_line}")
        set(_abc_common_id "${CMAKE_MATCH_1}")
        if(NOT ABC_SDK_PRODUCT_ROOT)
            string(REGEX REPLACE "ABC_I18N_MESSAGE\\(${_abc_common_id},[^\n]*\n" ""
                _abc_message_definitions "${_abc_message_definitions}")
            string(REGEX MATCH "\"([^\"]+)\"" _abc_key_match "${_abc_line}")
            string(JSON _abc_catalog_json SET "${_abc_catalog_json}" messages "${CMAKE_MATCH_1}"
                "\"${_abc_common_id}\"")
            # Source discovery may have generated this ID as a placeholder key.
            string(JSON _abc_old_key_type ERROR_VARIABLE _abc_old_key_error
                TYPE "${_abc_catalog_json}" messages "${_abc_common_id}")
            if(NOT _abc_old_key_error)
                string(JSON _abc_catalog_json REMOVE "${_abc_catalog_json}" messages "${_abc_common_id}")
            endif()
        endif()
        if(NOT _abc_message_definitions MATCHES "ABC_I18N_MESSAGE\\(${_abc_common_id},")
            string(APPEND _abc_message_definitions "${_abc_line}\n")
        endif()
    endforeach()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/i18n_messages.inc.in" "${_abc_message_definitions}")
    configure_file("${CMAKE_CURRENT_BINARY_DIR}/i18n_messages.inc.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/generated/i18n_messages.inc" COPYONLY)
    abc_chunk_cpp_literal("${_abc_catalog_json}" ABC_I18N_ENGLISH_CATALOG_LITERALS)
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/i18n/i18n_embedded_catalog.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/i18n_embedded_catalog.hpp" @ONLY)

    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ABCFrameworkBrandSchemas.cmake")
    abc_configure_brand_schemas()
    set(_abc_schema_names plugin-manifest repository-config repository-index repository-cache plugin-profile)
    set(_abc_schema_files plugin_manifest repository_config repository_index repository_cache plugin_profile)
    set(_abc_schema_symbols PluginManifest RepositoryConfiguration RepositoryIndex RepositoryCache PluginProfile)
    foreach(_abc_index RANGE 0 4)
        list(GET _abc_schema_names ${_abc_index} _abc_schema)
        list(GET _abc_schema_files ${_abc_index} _abc_file)
        list(GET _abc_schema_symbols ${_abc_index} _abc_symbol)
        set(_abc_schema_path "${ABC_GENERATED_SCHEMA_DIR}/${_abc_schema}.schema.json")
        file(READ "${_abc_schema_path}" _abc_schema_json)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_abc_schema_path}")
        abc_chunk_cpp_literal("${_abc_schema_json}" ABC_SCHEMA_JSON_LITERALS)
        set(ABC_SCHEMA_CPP_SYMBOL "k${_abc_symbol}SchemaJson")
        configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/base/schema_json.hpp.in"
            "${ABC_GENERATED_INCLUDE_DIR}/abc/generated/${_abc_file}_schema.hpp" @ONLY)
    endforeach()
    if(ABC_MANUAL_MAP_STRATEGY STREQUAL "COMPATIBILITY")
        set(ABC_MANUAL_MAP_COMPATIBILITY ON)
    elseif(ABC_MANUAL_MAP_STRATEGY STREQUAL "STANDARD")
        set(ABC_MANUAL_MAP_COMPATIBILITY OFF)
    else()
        message(FATAL_ERROR "Unknown manual map strategy: ${ABC_MANUAL_MAP_STRATEGY}")
    endif()
    set(ABC_LAUNCHER_PROCESS_PREFIX_COUNT 0)
    set(ABC_LAUNCHER_PROCESS_PREFIXES_INITIALIZER "")
    foreach(_abc_prefix IN LISTS ABC_LAUNCHER_PROCESS_PREFIXES)
        math(EXPR ABC_LAUNCHER_PROCESS_PREFIX_COUNT "${ABC_LAUNCHER_PROCESS_PREFIX_COUNT} + 1")
        string(APPEND ABC_LAUNCHER_PROCESS_PREFIXES_INITIALIZER "L\"${_abc_prefix}\", ")
    endforeach()
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/launcher/launcher_config.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/launcher_config.hpp" @ONLY)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated/asm")
    foreach(_abc_asm manual_map_remote manual_map_compatibility_remote manual_map_hijack manual_map_load_library)
        configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/launcher/asm/${_abc_asm}.asm.in"
            "${CMAKE_CURRENT_BINARY_DIR}/generated/asm/${_abc_asm}.asm" @ONLY)
    endforeach()
endfunction()
