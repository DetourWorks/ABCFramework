set(ABC_SDK_COMMON_TEMPLATES
    base.h.in plugin.h.in version.h.in cpp.hpp.in signature.hpp.in profile.hpp.in
    hook.hpp.in config_save_queue.hpp.in localization.hpp.in
    services/interop.h.in services/core.h.in services/game_lifecycle.h.in
    services/ipc.h.in services/json.h.in services/localization.h.in
    services/platform.h.in services/plugin_state.h.in services/profile.h.in
    services/ui.h.in services/ui_resources.h.in services/web.h.in services/websocket.h.in)
set(ABC_SDK_UE4_TEMPLATES services/ue4.h.in)
set(ABC_SDK_UE5_TEMPLATES services/ue5.h.in)
set(ABC_SDK_UNITY_TEMPLATES il2cpp.hpp.in services/il2cpp.h.in services/unity_metadata.h.in
    services/unity_runtime.h.in services/unity_method_hook.h.in)
set(ABC_SDK_MCP_TEMPLATES services/mcp.h.in)
set(ABC_SDK_MODS_TEMPLATES services/mods.h.in)
