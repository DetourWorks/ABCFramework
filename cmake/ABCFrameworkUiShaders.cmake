include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/ABCFrameworkRenderShaders.cmake")

# The compatibility entry delegates generation to the renderer's one shader set.
function(abc_configure_ui_shaders target)
    abc_configure_render_shaders(${target})
    if(NOT TARGET abc_ui_shaders)
        add_custom_target(abc_ui_shaders)
        add_dependencies(abc_ui_shaders abc_render_shaders)
    endif()
    set(_abc_ui_headers "${ABC_RENDER_SHADER_HEADERS}")
    list(FILTER _abc_ui_headers INCLUDE REGEX "/kGlass[^/]+\\.h$")
    set(ABC_UI_SHADER_HEADERS "${_abc_ui_headers}" PARENT_SCOPE)
endfunction()
