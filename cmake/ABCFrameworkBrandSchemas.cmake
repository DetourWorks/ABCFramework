include_guard(GLOBAL)

function(abc_configure_brand_schemas)
    # Match configure_file's normalized inputs so Ninja emits each dependency once.
    get_filename_component(_abc_schema_template_dir
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../schemas/templates" ABSOLUTE)
    file(GLOB _abc_schema_templates "${_abc_schema_template_dir}/*.in")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_abc_schema_templates})
    if(ABC_SDK_PRODUCT_ROOT)
        set(_abc_brand_schema_dir "${ABC_SDK_PRODUCT_ROOT}/schemas")
        set(_abc_schema_manifest "${_abc_brand_schema_dir}/.abc-generated-schema-files")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${ABC_SDK_PRODUCT_ROOT}/cmake/SchemaIdentity.cmake" "${_abc_schema_manifest}")
        if(EXISTS "${_abc_schema_manifest}")
            file(STRINGS "${_abc_schema_manifest}" _abc_brand_schemas)
            foreach(_abc_schema IN LISTS _abc_brand_schemas)
                set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                    "${_abc_brand_schema_dir}/${_abc_schema}")
            endforeach()
        endif()
        execute_process(COMMAND "${CMAKE_COMMAND}" "-DPRODUCT_ROOT=${ABC_SDK_PRODUCT_ROOT}"
            "-DSCHEMA_RENDER_DIR=${CMAKE_CURRENT_BINARY_DIR}/schema-render"
            -DMODE=CHECK -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SyncBrandSchemas.cmake"
            RESULT_VARIABLE _abc_result)
        if(NOT _abc_result EQUAL 0)
            message(FATAL_ERROR "Brand schema check failed; run sync_brand_schemas or SyncBrandSchemas.cmake MODE=SYNC")
        endif()
        set(ABC_GENERATED_SCHEMA_DIR "${ABC_SDK_PRODUCT_ROOT}/schemas" PARENT_SCOPE)
        add_custom_target(sync_brand_schemas COMMAND "${CMAKE_COMMAND}"
            "-DSCHEMA_RENDER_DIR=${CMAKE_CURRENT_BINARY_DIR}/schema-render"
            "-DPRODUCT_ROOT=${ABC_SDK_PRODUCT_ROOT}" -DMODE=SYNC
            -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SyncBrandSchemas.cmake" VERBATIM)
    else()
        set(_abc_schema_output "${CMAKE_CURRENT_BINARY_DIR}/generated/schemas")
        execute_process(COMMAND "${CMAKE_COMMAND}" "-DABC_BRAND_PASCAL=${ABC_BRAND_PASCAL}"
            "-DABC_BRAND_LOWER=${ABC_BRAND_LOWER}" "-DSCHEMA_OUTPUT_DIR=${_abc_schema_output}"
            -DMODE=SYNC -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SyncBrandSchemas.cmake"
            RESULT_VARIABLE _abc_result)
        if(NOT _abc_result EQUAL 0)
            message(FATAL_ERROR "Standalone schema rendering failed")
        endif()
        set(ABC_GENERATED_SCHEMA_DIR "${_abc_schema_output}" PARENT_SCOPE)
    endif()
endfunction()
