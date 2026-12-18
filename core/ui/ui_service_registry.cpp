#include <abc/ui_service_registry.hpp>
#include <abc/ui_config.hpp>

ABC_NAMESPACE_BEGIN

bool UiServiceRegistry::Publish(const abi::UiServiceV1* service) noexcept {
#if ABC_UI_REQUIRE_FULL_SERVICE_TABLE
    constexpr auto minimum_size = sizeof(abi::UiServiceV1);
#else
    constexpr auto minimum_size = offsetof(abi::UiServiceV1, checkbox_square);
#endif
    if (service == nullptr || service->struct_size < minimum_size ||
        service->service_version != abi::kUI_SERVICE_V1_VERSION ||
        service->begin_window == nullptr ||
        service->end_window == nullptr || service->text == nullptr) {
        return false;
    }
    {
        std::scoped_lock lock(mutex_);
        service_ = service;
        ++generation_;
    }
    condition_.notify_all();
    return true;
}

void UiServiceRegistry::Withdraw(const abi::UiServiceV1* service) noexcept {
    {
        std::scoped_lock lock(mutex_);
        if (service_ != service) return;
        service_ = nullptr;
        ++generation_;
    }
    condition_.notify_all();
}

UiServiceSnapshot UiServiceRegistry::Query(std::uint32_t minimum_version) const noexcept {
    std::scoped_lock lock(mutex_);
    if (service_ == nullptr || service_->service_version < minimum_version) return {};
    return {service_, generation_};
}

UiServiceSnapshot UiServiceRegistry::WaitFor(
    std::uint32_t minimum_version, std::chrono::milliseconds timeout) const noexcept {
    std::unique_lock lock(mutex_);
    condition_.wait_for(lock, timeout, [&] {
        return service_ != nullptr && service_->service_version >= minimum_version;
    });
    if (service_ == nullptr || service_->service_version < minimum_version) return {};
    return {service_, generation_};
}

ABC_NAMESPACE_END
