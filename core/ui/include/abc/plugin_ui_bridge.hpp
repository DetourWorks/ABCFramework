#pragma once

#include <abc/plugin_ui_contracts.hpp>

ABC_NAMESPACE_BEGIN

[[nodiscard]] PluginUiServices CreatePluginUiServices(HotkeyDispatcher dispatcher);
ABC_NAMESPACE_END
