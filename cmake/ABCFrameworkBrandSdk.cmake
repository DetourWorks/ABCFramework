include_guard(GLOBAL)
function(abc_configure_brand_sdk)
    # Match configure_file's normalized inputs so Ninja emits each dependency once.
    get_filename_component(_abc_sdk_template_dir
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../sdk/templates" ABSOLUTE)
    file(GLOB_RECURSE _abc_sdk_templates CONFIGURE_DEPENDS
        "${_abc_sdk_template_dir}/*.in")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_abc_sdk_templates})
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../sdk/BrandSdkFeatures.cmake")
    if(NOT DEFINED ABC_SDK_HAS_UNITY_NUMBER)
        set(ABC_SDK_HAS_UNITY_NUMBER 0)
    endif()
    if(ABC_SDK_PRODUCT_ROOT)
        set(_abc_manifest "${ABC_SDK_PRODUCT_ROOT}/include/${ABC_BRAND_LOWER}/sdk/.abc-generated-sdk-files")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${ABC_SDK_PRODUCT_ROOT}/cmake/BrandIdentity.cmake" "${_abc_manifest}")
        if(EXISTS "${_abc_manifest}")
            file(STRINGS "${_abc_manifest}" _abc_sdk_outputs)
            foreach(_abc_output IN LISTS _abc_sdk_outputs)
                set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                    "${ABC_SDK_PRODUCT_ROOT}/include/${ABC_BRAND_LOWER}/sdk/${_abc_output}")
            endforeach()
        endif()
        execute_process(COMMAND "${CMAKE_COMMAND}" "-DPRODUCT_ROOT=${ABC_SDK_PRODUCT_ROOT}"
            "-DSDK_RENDER_DIR=${CMAKE_CURRENT_BINARY_DIR}/sdk-render"
            -DMODE=CHECK -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SyncBrandSdk.cmake"
            RESULT_VARIABLE _abc_check_result)
        if(NOT _abc_check_result EQUAL 0)
            message(FATAL_ERROR "Brand SDK check failed; run tools/sync_all_siblings.ps1")
        endif()
        add_custom_target(sync_brand_sdk COMMAND "${CMAKE_COMMAND}"
            "-DSDK_RENDER_DIR=${CMAKE_CURRENT_BINARY_DIR}/sdk-render"
            "-DPRODUCT_ROOT=${ABC_SDK_PRODUCT_ROOT}" -DMODE=SYNC
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SyncBrandSdk.cmake" VERBATIM)
    else()
        include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../sdk/templates/ManagedSdk.cmake")
        set(_abc_templates ${ABC_SDK_COMMON_TEMPLATES})
        if(ABC_SDK_HAS_UE4)
            list(APPEND _abc_templates ${ABC_SDK_UE4_TEMPLATES})
        endif()
        if(ABC_SDK_HAS_UE5)
            list(APPEND _abc_templates ${ABC_SDK_UE5_TEMPLATES})
        endif()
        if(ABC_SDK_HAS_UNITY)
            list(APPEND _abc_templates ${ABC_SDK_UNITY_TEMPLATES})
        endif()
        if(ABC_SDK_HAS_MCP)
            list(APPEND _abc_templates ${ABC_SDK_MCP_TEMPLATES})
        endif()
        if(ABC_SDK_HAS_MODS)
            list(APPEND _abc_templates ${ABC_SDK_MODS_TEMPLATES})
        endif()
        foreach(_abc_template IN LISTS _abc_templates)
            string(REGEX REPLACE "\\.in$" "" _abc_output "${_abc_template}")
            configure_file("${_abc_sdk_template_dir}/${_abc_template}"
                "${ABC_GENERATED_INCLUDE_DIR}/${ABC_BRAND_LOWER}/sdk/${_abc_output}" @ONLY)
        endforeach()
        configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../sdk/standalone/sdk.h.in"
            "${ABC_GENERATED_INCLUDE_DIR}/${ABC_BRAND_LOWER}/sdk/${ABC_BRAND_LOWER}_sdk.h" @ONLY)
        configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../core/base/core_api.h.in"
            "${ABC_GENERATED_INCLUDE_DIR}/${ABC_BRAND_LOWER}/core_api.h" @ONLY)
    endif()
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../sdk/brand_abi_aliases.hpp.in"
        "${ABC_GENERATED_INCLUDE_DIR}/abc/brand_abi_aliases.hpp" @ONLY)
endfunction()
