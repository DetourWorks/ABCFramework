#include <abc/plugin_ui_bridge.hpp>
#include <abc/input_service.hpp>
#include <abc/ui_resource_registry.hpp>
#include <abc/ui_resource_decoder.hpp>

#include <utility>

ABC_NAMESPACE_BEGIN

PluginUiServices CreatePluginUiServices(HotkeyDispatcher dispatcher) {
    PluginUiServices result;
    result.input = std::make_shared<InputService>(std::move(dispatcher));
    result.resources = std::make_shared<UiResourceRegistry>();
    result.read_bytes = &ReadUiResourceBytes;
    result.read_handle = &ReadUiResourceBytesFromFileHandle;
    result.decode_image = &DecodeUiImageRgba8;
    return result;
}

ABC_NAMESPACE_END
