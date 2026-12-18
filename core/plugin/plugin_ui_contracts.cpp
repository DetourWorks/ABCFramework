#include <abc/plugin_ui_contracts.hpp>
ABC_NAMESPACE_BEGIN
bool InputSnapshot::IsDown(const InputControl control) const noexcept {
    if (!IsValidInputControl(control)) return false;
    const std::size_t index = control.code;
    return control.kind == InputControlKind::Key ? keys[index] : mouse_buttons[index];
}

bool InputSnapshot::WasPressed(const InputControl control) const noexcept {
    if (!IsValidInputControl(control)) return false;
    const std::size_t index = control.code;
    return control.kind == InputControlKind::Key
        ? pressed_keys[index] : pressed_mouse_buttons[index];
}

bool InputSnapshot::WasReleased(const InputControl control) const noexcept {
    if (!IsValidInputControl(control)) return false;
    const std::size_t index = control.code;
    return control.kind == InputControlKind::Key
        ? released_keys[index] : released_mouse_buttons[index];
}

ABC_NAMESPACE_END
