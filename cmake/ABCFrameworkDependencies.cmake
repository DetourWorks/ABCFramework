include_guard(GLOBAL)
include(FetchContent)
if(POLICY CMP0168)
    cmake_policy(SET CMP0168 NEW)
endif()

# Local source caches are opt-in; environment values seed new CMake caches.
set(ABC_DEPS_SOURCE_DIR "$ENV{ABC_DEPS_SOURCE_DIR}" CACHE PATH
    "Optional directory containing downloaded dependency source trees")
set(ABC_DEPS_SOURCE_DIRS "$ENV{ABC_DEPS_SOURCE_DIRS}" CACHE STRING
    "Additional dependency source cache directories (semicolon-separated)")
set(ABC_DEPS_SOURCE_PREFIXES "$ENV{ABC_DEPS_SOURCE_PREFIXES}" CACHE STRING
    "Optional prefixes for <prefix>_<dependency>-src directories (semicolon-separated)")
option(ABC_BLAKE3_ENABLE_SIMD "Enable BLAKE3 SIMD implementations on MSVC x64" ON)

function(_abc_framework_reuse_source name source_name)
    string(TOUPPER "${name}" _abc_name_upper)
    if(FETCHCONTENT_SOURCE_DIR_${_abc_name_upper})
        return()
    endif()
    set(_abc_source_roots "${ABC_DEPS_SOURCE_DIR}" ${ABC_DEPS_SOURCE_DIRS}
        "${CMAKE_BINARY_DIR}/_deps")
    set(_abc_source_names "${name}" "${source_name}")
    foreach(_abc_prefix IN LISTS ABC_DEPS_SOURCE_PREFIXES)
        if(NOT _abc_prefix STREQUAL "")
            list(APPEND _abc_source_names "${_abc_prefix}_${source_name}")
        endif()
    endforeach()
    foreach(_abc_root IN LISTS _abc_source_roots)
        if(NOT _abc_root)
            continue()
        endif()
        get_filename_component(_abc_root "${_abc_root}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
        foreach(_abc_source_name IN LISTS _abc_source_names)
            if(IS_DIRECTORY "${_abc_root}/${_abc_source_name}-src")
                set(_abc_complete TRUE)
                foreach(_abc_required_file IN LISTS ARGN)
                    if(NOT EXISTS "${_abc_root}/${_abc_source_name}-src/${_abc_required_file}")
                        set(_abc_complete FALSE)
                        break()
                    endif()
                endforeach()
                if(NOT _abc_complete)
                    continue()
                endif()
                get_filename_component(_abc_source "${_abc_root}/${_abc_source_name}-src" ABSOLUTE)
                set(FETCHCONTENT_SOURCE_DIR_${_abc_name_upper} "${_abc_source}" CACHE PATH
                    "Dependency source directory override" FORCE)
                return()
            endif()
        endforeach()
    endforeach()
endfunction()

# Reuse pinned source trees, never generated product binaries.
if(NOT TARGET minhook)
    _abc_framework_reuse_source(minhook minhook CMakeLists.txt src/hook.c)
    FetchContent_Declare(minhook
        URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.4.zip
        URL_HASH SHA256=172708123daa0c98d20d3a980b16a50be14af243dc95dee6f79c24193ad010e4
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(minhook)
endif()

if(NOT TARGET nlohmann_json::nlohmann_json)
    _abc_framework_reuse_source(nlohmann_json nlohmann_json)
    set(JSON_BuildTests OFF)
    set(JSON_Install OFF)
    set(JSON_MultipleHeaders OFF)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
        URL_HASH SHA256=d6c65aca6b1ed68e7a182f4757257b107ae403032760ed6ef121c9d55e81757d
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(nlohmann_json)
endif()
if(NOT TARGET nlohmann_json_schema_validator::validator)
    _abc_framework_reuse_source(json_schema_validator json_schema_validator)
    set(JSON_VALIDATOR_INSTALL OFF)
    set(JSON_VALIDATOR_BUILD_TESTS OFF)
    set(JSON_VALIDATOR_BUILD_EXAMPLES OFF)
    set(JSON_VALIDATOR_SHARED_LIBS OFF)
    FetchContent_Declare(json_schema_validator
        URL https://github.com/pboettch/json-schema-validator/archive/refs/tags/2.3.0.tar.gz
        URL_HASH SHA256=2c00b50023c7d557cdaa71c0777f5bcff996c4efd7a539e58beaa4219fa2a5e1
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    FetchContent_MakeAvailable(json_schema_validator)
endif()

function(_abc_framework_harden_dependency_targets)
    foreach(_abc_dependency IN ITEMS minhook nlohmann_json_schema_validator
            archive_static zlibstatic liblzma abc_miniz abc_blake3)
        if(TARGET ${_abc_dependency})
            get_target_property(_abc_type ${_abc_dependency} TYPE)
            get_target_property(_abc_imported ${_abc_dependency} IMPORTED)
            if(_abc_type STREQUAL "STATIC_LIBRARY" AND NOT _abc_imported)
                if(_abc_dependency STREQUAL "archive_static")
                    # libarchive 3.8 uses CMake's plain link signature.
                    target_link_libraries(${_abc_dependency} $<BUILD_INTERFACE:abc_tls_free_compile_options>)
                else()
                    target_link_libraries(${_abc_dependency} PRIVATE $<BUILD_INTERFACE:abc_tls_free_compile_options>)
                endif()
            endif()
        endif()
    endforeach()
endfunction()

# Invoke after abc_base, abc_tls_free_compile_options and abc_static_library exist.
function(abc_framework_define_source_dependencies)
    if(NOT TARGET abc_miniz)
        if(TARGET ${ABC_BRAND_LOWER}_miniz)
            get_target_property(_abc_miniz_type ${ABC_BRAND_LOWER}_miniz TYPE)
        endif()
        if(_abc_miniz_type STREQUAL "STATIC_LIBRARY")
            add_library(abc_miniz INTERFACE)
            target_link_libraries(abc_miniz INTERFACE ${ABC_BRAND_LOWER}_miniz)
        else()
            _abc_framework_reuse_source(miniz miniz)
            FetchContent_Declare(miniz
                URL https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip
                URL_HASH SHA256=ada38db0b703a56d3dd6d57bf84a9c5d664921d870d8fea4db153979fb5332c5
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
            FetchContent_MakeAvailable(miniz)
            abc_static_library(abc_miniz "${miniz_SOURCE_DIR}/miniz.c")
            target_include_directories(abc_miniz PUBLIC "${miniz_SOURCE_DIR}")
            target_compile_options(abc_miniz PRIVATE $<$<C_COMPILER_ID:MSVC>:/w>)
        endif()
    endif()
    if(ABC_ENGINE_ENABLE_UE5 AND ABC_UE_ENABLE_MODS AND NOT TARGET abc_blake3)
        if(TARGET ${ABC_BRAND_LOWER}_blake3)
            get_target_property(_abc_blake3_type ${ABC_BRAND_LOWER}_blake3 TYPE)
        endif()
        if(_abc_blake3_type STREQUAL "STATIC_LIBRARY")
            add_library(abc_blake3 INTERFACE)
            target_link_libraries(abc_blake3 INTERFACE ${ABC_BRAND_LOWER}_blake3)
        else()
            _abc_framework_reuse_source(blake3 blake3)
            FetchContent_Declare(blake3
                URL https://github.com/BLAKE3-team/BLAKE3/archive/refs/tags/1.3.1.zip
                URL_HASH SHA256=7a417e3571cde3199cb709d4f732709172ceb35f1ff740e4564faf72a79330c4
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
            FetchContent_MakeAvailable(blake3)
            abc_static_library(abc_blake3
                "${blake3_SOURCE_DIR}/c/blake3.c" "${blake3_SOURCE_DIR}/c/blake3_dispatch.c"
                "${blake3_SOURCE_DIR}/c/blake3_portable.c")
            target_include_directories(abc_blake3 PUBLIC "${blake3_SOURCE_DIR}/c")
            target_compile_definitions(abc_blake3 PRIVATE BLAKE3_USE_NEON=0)
            if(ABC_BLAKE3_ENABLE_SIMD AND CMAKE_C_COMPILER_ID STREQUAL "MSVC"
                    AND CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
                # Intrinsics need no assembler or loader TLS, so they also work in
                # the manually mapped Core. Upstream dispatch checks CPUID/XGETBV;
                # keep it and the portable code at the baseline ISA for older CPUs.
                target_sources(abc_blake3 PRIVATE
                    "${blake3_SOURCE_DIR}/c/blake3_sse2.c" "${blake3_SOURCE_DIR}/c/blake3_sse41.c"
                    "${blake3_SOURCE_DIR}/c/blake3_avx2.c" "${blake3_SOURCE_DIR}/c/blake3_avx512.c")
                set_property(SOURCE "${blake3_SOURCE_DIR}/c/blake3_avx2.c" APPEND
                    PROPERTY COMPILE_OPTIONS /arch:AVX2)
                set_property(SOURCE "${blake3_SOURCE_DIR}/c/blake3_avx512.c" APPEND
                    PROPERTY COMPILE_OPTIONS /arch:AVX512)
            else()
                # Explicit opt-out and other toolchains retain the portable C build.
                target_compile_definitions(abc_blake3 PRIVATE
                    BLAKE3_NO_SSE2 BLAKE3_NO_SSE41 BLAKE3_NO_AVX2 BLAKE3_NO_AVX512)
            endif()
        endif()
    endif()
    if(ABC_ENABLE_LAUNCHER_ARCHIVE OR ABC_LAUNCHER_ENABLE_PROXY_TOOLS)
        abc_framework_archive_dependencies()
    endif()
    _abc_framework_harden_dependency_targets()
endfunction()

# The launcher ships its archive decoders. These target options remain local to
# this function, separate from the manually mapped Core's dependencies.
function(abc_framework_archive_dependencies)
    if(TARGET archive_static)
        _abc_framework_harden_dependency_targets()
        return()
    endif()
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)
    set(BUILD_SHARED_LIBS OFF)
    set(BUILD_TESTING OFF)
    set(ZLIB_BUILD_TESTING OFF)
    set(ZLIB_BUILD_SHARED OFF)
    set(ZLIB_BUILD_STATIC ON)
    set(ZLIB_INSTALL OFF)
    _abc_framework_reuse_source(abc_archive_zlib zlib)
    _abc_framework_reuse_source(abc_archive_lzma lzma)
    _abc_framework_reuse_source(abc_archive_libarchive libarchive)
    FetchContent_Declare(abc_archive_zlib
        URL https://zlib.net/zlib-1.4.tar.gz
        URL_HASH SHA256=02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR abc-no-cmake)
    FetchContent_Declare(abc_archive_lzma
        URL https://github.com/tukaani-project/xz/releases/download/v5.8.4/xz-5.8.4.tar.xz
        URL_HASH SHA256=4ce24038fd4221e0d13bc1a2de7a4db56e90b92b3bf75321f6c14be73f65de4b
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR abc-no-cmake)
    FetchContent_Declare(abc_archive_libarchive
        URL https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.xz
        URL_HASH SHA256=a3dc0872b1b39da34dc18ef1b944f0f11ffd37425d70ae04be679279f1cf43d2
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE SOURCE_SUBDIR abc-no-cmake)
    FetchContent_MakeAvailable(abc_archive_zlib abc_archive_lzma abc_archive_libarchive)
    if(WIN32 AND CMAKE_C_COMPILER_ID STREQUAL "MSVC"
            AND CMAKE_C_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/ABCFrameworkArchiveMsvc.cmake")
    endif()
    if(NOT TARGET zlibstatic)
        # zlib 1.4 caches these flags globally, although their files belong to
        # its binary directory. A migrated product cache can refer to an older
        # archive build tree. Shadow only stale flags in this dependency scope
        # so upstream regenerates the missing inputs in the new tree.
        if(NOT EXISTS "${abc_archive_zlib_BINARY_DIR}/zconf.h.cmakein")
            set(ZLIB_CONF_WRITTEN FALSE)
        endif()
        if(NOT EXISTS "${abc_archive_zlib_BINARY_DIR}/zlib.def.cmakein")
            set(ZLIB_DEF_WRITTEN FALSE)
        endif()
        if(NOT EXISTS "${abc_archive_zlib_BINARY_DIR}/zlib.map.cmakein")
            set(ZLIB_MAP_WRITTEN FALSE)
        endif()
        add_subdirectory("${abc_archive_zlib_SOURCE_DIR}" "${abc_archive_zlib_BINARY_DIR}" EXCLUDE_FROM_ALL)
    endif()
    foreach(_abc_option IN ITEMS XZ_TOOL_XZ XZ_TOOL_XZDEC XZ_TOOL_LZMADEC XZ_TOOL_LZMAINFO
            XZ_TOOL_SCRIPTS XZ_DOC XZ_NLS)
        set(${_abc_option} OFF)
    endforeach()
    if(NOT TARGET liblzma)
        add_subdirectory("${abc_archive_lzma_SOURCE_DIR}" "${abc_archive_lzma_BINARY_DIR}" EXCLUDE_FROM_ALL)
        target_include_directories(liblzma INTERFACE "$<BUILD_INTERFACE:${abc_archive_lzma_SOURCE_DIR}/src/liblzma/api>")
        target_compile_definitions(liblzma INTERFACE LZMA_API_STATIC)
    endif()
    set(CMAKE_DISABLE_FIND_PACKAGE_ZLIB TRUE)
    set(ZLIB_FOUND TRUE)
    set(ZLIB_INCLUDE_DIR "${abc_archive_zlib_SOURCE_DIR};${abc_archive_zlib_BINARY_DIR}")
    set(ZLIB_LIBRARIES zlibstatic)
    set(ZLIB_WINAPI FALSE)
    set(ZLIB_DLL FALSE)
    set(WITHOUT_ZLIB_DLL TRUE)
    set(CMAKE_DISABLE_FIND_PACKAGE_LibLZMA TRUE)
    set(LIBLZMA_FOUND TRUE)
    set(LIBLZMA_INCLUDE_DIR "${abc_archive_lzma_SOURCE_DIR}/src/liblzma/api")
    set(LIBLZMA_INCLUDE_DIRS "${LIBLZMA_INCLUDE_DIR}")
    set(LIBLZMA_LIBRARIES liblzma)
    set(WITHOUT_LZMA_API_STATIC FALSE)
    set(LZMA_API_STATIC TRUE)
    set(HAVE_LZMA_STREAM_ENCODER_MT FALSE)
    set(POSIX_REGEX_LIB NONE)
    set(ENABLE_ZLIB ON)
    set(ENABLE_LZMA ON)
    foreach(_abc_option IN ITEMS ENABLE_TEST ENABLE_INSTALL ENABLE_WERROR ENABLE_COVERAGE
            ENABLE_TAR ENABLE_CPIO ENABLE_CAT ENABLE_UNZIP ENABLE_OPENSSL ENABLE_MBEDTLS ENABLE_MD
            ENABLE_NETTLE ENABLE_LIBB2 ENABLE_LZ4 ENABLE_LZO ENABLE_ZSTD ENABLE_BZip2
            ENABLE_LIBXML2 ENABLE_BSDXML ENABLE_EXPAT ENABLE_WIN32_XMLLITE
            ENABLE_PCREPOSIX ENABLE_PCRE2POSIX ENABLE_LIBGCC ENABLE_ICONV ENABLE_ACL ENABLE_XATTR)
        set(${_abc_option} OFF)
    endforeach()
    add_subdirectory("${abc_archive_libarchive_SOURCE_DIR}" "${abc_archive_libarchive_BINARY_DIR}" EXCLUDE_FROM_ALL)
    _abc_framework_harden_dependency_targets()
endfunction()
