#include <abc/embedded_ui.hpp>
#include <abc/host_ui_service.hpp>
ABC_NAMESPACE_BEGIN
const abi::UiServiceV1* EmbeddedUiServiceTable() noexcept {
    return HostUiServiceTable();
}
ABC_NAMESPACE_END
