#pragma once

#include <abc/adapter_service_registry.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <abc/plugin_service_extension.hpp>
#include <abc/scoped_platform_services.hpp>

#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue::detail {

inline abi::StatusV1 StatusV1(std::uint32_t code, const char* message = nullptr) noexcept {
    return {code, 0, {message, message == nullptr ? 0 : std::strlen(message)}};
}

template <typename ExtensionTraits>
class UePluginServiceExtensionCore final {
public:
    using AhudServiceT = typename ExtensionTraits::AhudService;
    using AhudFrameT = typename ExtensionTraits::AhudFrame;
    using AhudDrawCallbackT = typename ExtensionTraits::AhudDrawCallback;

    struct AhudProxyState;

    struct AhudProxyRegistration final {
        std::shared_ptr<abc::PluginScope> scope;
        std::weak_ptr<AhudProxyState> state;
        abc::PluginExtensionOwner owner;
        std::uint64_t generation{};
        std::uint64_t ledger_token{};
        abi::GenerationHandleV1 proxy_handle{};
        const AhudServiceT* service{};
        abi::GenerationHandleV1 service_handle{};
        AhudDrawCallbackT callback{};
        void* callback_user{};
        std::atomic_bool active{};
        std::atomic_bool revoked{};
        std::atomic<std::uint32_t> revoke_status{abi::kSTATUS_V1_OK};
    };

    struct AhudProxyState final {
        std::mutex mutex;
        std::unordered_map<std::uint64_t, std::shared_ptr<AhudProxyRegistration>> registrations;
        std::uint64_t next_handle_id{1};
    };

#if ABC_SDK_HAS_MODS
    struct ModsReload final {
        const abi::ModsServiceV1* provider{};
        void* owner{};
        abi::GenerationHandleV1 token{};
        std::uint64_t ledger{};
        std::uint32_t finish_code{abi::kSTATUS_V1_FAILED};
    };
#endif

    struct GenerationContext final {
        abc::PluginExtensionOwner owner;
        std::shared_ptr<AhudProxyState> ahud_state = std::make_shared<AhudProxyState>();
        AhudServiceT ahud{};
#if ABC_SDK_HAS_MODS
        abi::ModsServiceV1 mods{};
        std::mutex mods_reload_mutex;
        std::shared_ptr<ModsReload> mods_reload;
#endif
    };

    static std::shared_ptr<void> CreatePluginContext(const abc::PluginExtensionOwner& owner) {
        auto context = std::make_shared<GenerationContext>();
        context->owner = owner;
        context->ahud = {sizeof(AhudServiceT), ExtensionTraits::kAhudServiceVersion,
            context.get(), SubscribeAhudV1, UnsubscribeAhudV1};
#if ABC_SDK_HAS_MODS
        if constexpr (ExtensionTraits::kEnableModsProxy) {
            context->mods = {sizeof(abi::ModsServiceV1), abi::kMODS_SERVICE_V1_VERSION,
                context.get(), ModsModeV1, ModsEnumerateV1, ModsSetEnabledV1, ModsAssetsV1,
                ModsSynchronizeV1, ModsPrepareWorldReloadV1, ModsCommitWorldReloadV1,
                ModsFinishWorldReloadV1};
        }
#endif
        return context;
    }

    static abc::abi::StatusV1 QueryService(
        void* user, std::string_view suffix, std::uint32_t minimum_version,
        const void** table) noexcept {
        if (table == nullptr) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        *table = nullptr;
        auto* context = static_cast<GenerationContext*>(user);
        if (!ValidServiceContext(context)) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        try {
            if (suffix == ExtensionTraits::kAhudServiceSuffix) {
                if (minimum_version > ExtensionTraits::kAhudServiceVersion) {
                    return StatusV1(abi::kSTATUS_V1_UNAVAILABLE,
                        "requested AHUD version is not available");
                }
                if (QueryAhudServiceV1() == nullptr) {
                    return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "AHUD service is not ready");
                }
                *table = &context->ahud;
                return StatusV1(abi::kSTATUS_V1_OK);
            }
            const std::string id = std::string(ABC_TEXT(ABC_BRAND_SERVICE_PFX)) + std::string(suffix);
            const void* adapter = ProcessAdapterServices().Query(id, minimum_version);
            if (adapter == nullptr) return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
#if ABC_SDK_HAS_MODS
            if constexpr (ExtensionTraits::kEnableModsProxy) {
                if (suffix == "mods") {
                    if (!QueryModsProvider()) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
                    *table = &context->mods;
                    return StatusV1(abi::kSTATUS_V1_OK);
                }
            } else {
                if (suffix == "mods") return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
            }
#else
            if (suffix == "mods") return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
#endif
            *table = adapter;
            return StatusV1(abi::kSTATUS_V1_OK);
        } catch (...) {
            return StatusV1(abi::kSTATUS_V1_FAILED, "product service query failed");
        }
    }

    static std::uint64_t Revision() noexcept {
        return ProcessAdapterServices().Revision();
    }

    static std::vector<abc::PluginExtensionServiceView> Services() {
        std::vector<abc::PluginExtensionServiceView> result;
        for (const auto& service : ProcessAdapterServices().Snapshot()) {
            result.push_back({service.id, service.version, service.table != nullptr});
        }
        return result;
    }

    static const void* RawProvider(
        std::string_view id, std::uint32_t minimum_version) noexcept {
        return ProcessAdapterServices().Query(id, minimum_version);
    }

private:
    static bool ValidServiceContext(const GenerationContext* context) noexcept {
        try {
            return context != nullptr && context->owner.scope != nullptr &&
                context->owner.generation == context->owner.scope->Generation() &&
                context->owner.plugin_id == context->owner.scope->Owner() &&
                context->owner.is_valid && context->owner.is_valid();
        } catch (...) {
            return false;
        }
    }

    static abc::PluginScope::CallbackLease AcquireServiceCallback(
        const GenerationContext* context) noexcept {
        try {
            return context != nullptr && context->owner.acquire_callback
                ? context->owner.acquire_callback()
                : abc::PluginScope::CallbackLease{};
        } catch (...) {
            return {};
        }
    }

    template <typename Callback>
    static abi::StatusV1 InvokeScopedPlatform(void* user, Callback&& callback) noexcept {
        auto* context = static_cast<GenerationContext*>(user);
        if (!ValidServiceContext(context) || context->owner.platform == nullptr) {
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
        }
        auto lease = AcquireServiceCallback(context);
        if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        try {
            return callback(*context);
        } catch (...) {
            return StatusV1(abi::kSTATUS_V1_FAILED, "scoped platform service failed");
        }
    }

    static constexpr std::size_t kAhudServiceV1Size =
        offsetof(AhudServiceT, unsubscribe) + sizeof(AhudServiceT::unsubscribe);

    static bool ValidAhudServiceV1(const AhudServiceT* service) noexcept {
        return service != nullptr && service->struct_size >= kAhudServiceV1Size &&
            service->service_version >= ExtensionTraits::kAhudServiceVersion &&
            service->subscribe != nullptr && service->unsubscribe != nullptr;
    }

    static const AhudServiceT* QueryAhudServiceV1() noexcept {
        const void* service = abc::ProcessAdapterServices().Query(
            ExtensionTraits::kAhudServiceId,
            ExtensionTraits::kAhudServiceVersion);
        const auto* ahud = static_cast<const AhudServiceT*>(service);
        return ValidAhudServiceV1(ahud) ? ahud : nullptr;
    }

    static void RevokeAhudRegistration(
        const std::shared_ptr<AhudProxyRegistration>& registration) noexcept try {
        if (registration == nullptr || registration->revoked.exchange(true)) return;
        registration->active.store(false, std::memory_order_release);
        if (ValidAhudServiceV1(registration->service)) {
            try {
                const abi::StatusV1 status = registration->service->unsubscribe(
                    registration->service->user, registration->service_handle);
                registration->revoke_status.store(status.code, std::memory_order_release);
            } catch (...) {
                registration->revoke_status.store(
                    abi::kSTATUS_V1_FAILED, std::memory_order_release);
            }
        }
        if (const auto state = registration->state.lock()) {
            std::scoped_lock lock(state->mutex);
            const auto found = state->registrations.find(registration->proxy_handle.id);
            if (found != state->registrations.end() && found->second == registration) {
                state->registrations.erase(found);
            }
        }
    } catch (...) {}

    static void ABC_CALL InvokeAhudDrawCallbackV1(
        void* user, const AhudFrameT* frame) noexcept try {
        auto* const candidate = static_cast<AhudProxyRegistration*>(user);
        if (candidate == nullptr) return;
        const auto state = candidate->state.lock();
        if (state == nullptr) return;
        std::shared_ptr<AhudProxyRegistration> registration;
        {
            std::scoped_lock lock(state->mutex);
            const auto found = state->registrations.find(candidate->proxy_handle.id);
            if (found == state->registrations.end() || found->second.get() != candidate) {
                return;
            }
            registration = found->second;
        }
        if (!registration->active.load(std::memory_order_acquire) ||
            registration->scope == nullptr || registration->callback == nullptr) {
            return;
        }
        auto callback = registration->scope->AcquireCallback(registration->generation);
        if (!callback || !registration->active.load(std::memory_order_acquire)) return;
        try {
            registration->owner.invoke_callback(abc::LogThreadDomain::Game, false, [&] {
                registration->callback(registration->callback_user, frame);
            });
        } catch (...) {
            if (registration->owner.log) {
                try {
                    registration->owner.log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                        "exception in ABI v1 AHUD callback");
                } catch (...) {}
            }
        }
    } catch (...) {}

    static abi::StatusV1 ABC_CALL SubscribeAhudV1(
        void* user, AhudDrawCallbackT callback, void* callback_user,
        abi::GenerationHandleV1* handle) noexcept try {
        if (handle == nullptr || callback == nullptr) {
            return StatusV1(
                abi::kSTATUS_V1_INVALID_ARGUMENT,
                "AHUD subscription arguments are invalid");
        }
        *handle = {};
        auto* const context = static_cast<GenerationContext*>(user);
        if (!ValidServiceContext(context) || context->ahud_state == nullptr) {
            return StatusV1(
                abi::kSTATUS_V1_INVALID_ARGUMENT,
                "plugin AHUD service context is invalid");
        }
        auto service_callback = AcquireServiceCallback(context);
        if (!service_callback) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        }
        const AhudServiceT* const service = QueryAhudServiceV1();
        if (service == nullptr) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "AHUD service is not ready");
        }
        std::shared_ptr<AhudProxyRegistration> registration;
        bool subscribed{};
        try {
            registration = std::make_shared<AhudProxyRegistration>();
            registration->scope = context->owner.scope;
            registration->state = context->ahud_state;
            registration->owner = context->owner;
            registration->generation = context->owner.generation;
            registration->service = service;
            registration->callback = callback;
            registration->callback_user = callback_user;

            abi::StatusV1 status = service->subscribe(
                service->user, InvokeAhudDrawCallbackV1, registration.get(),
                &registration->service_handle);
            if (status.code != abi::kSTATUS_V1_OK) return status;
            subscribed = true;
            if (registration->service_handle.id == 0) {
                RevokeAhudRegistration(registration);
                return StatusV1(
                    abi::kSTATUS_V1_FAILED,
                    "AHUD service returned an invalid subscription handle");
            }

            {
                std::scoped_lock lock(context->ahud_state->mutex);
                std::uint64_t id = context->ahud_state->next_handle_id++;
                if (id == 0) id = context->ahud_state->next_handle_id++;
                registration->proxy_handle = {id, context->owner.generation};
                context->ahud_state->registrations.emplace(id, registration);
            }
            registration->active.store(true, std::memory_order_release);
            registration->ledger_token = context->owner.scope->Register(
                abc::PluginResourceKind::Subscription,
                ExtensionTraits::kAhudResourceName,
                [registration] { RevokeAhudRegistration(registration); });
            if (registration->ledger_token == 0) {
                RevokeAhudRegistration(registration);
                return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            }
            if (registration->revoked.load(std::memory_order_acquire)) {
                return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
            }
            *handle = registration->proxy_handle;
            return StatusV1(abi::kSTATUS_V1_OK);
        } catch (...) {
            if (subscribed) RevokeAhudRegistration(registration);
            return StatusV1(abi::kSTATUS_V1_FAILED, "AHUD subscription failed");
        }
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL UnsubscribeAhudV1(
        void* user, const abi::GenerationHandleV1 handle) noexcept try {
        auto* const context = static_cast<GenerationContext*>(user);
        if (!ValidServiceContext(context) || context->ahud_state == nullptr ||
            handle.id == 0 || handle.generation != context->owner.generation) {
            return StatusV1(
                abi::kSTATUS_V1_INVALID_ARGUMENT,
                "AHUD subscription handle is invalid");
        }
        auto service_callback = AcquireServiceCallback(context);
        if (!service_callback) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        }
        std::shared_ptr<AhudProxyRegistration> registration;
        {
            std::scoped_lock lock(context->ahud_state->mutex);
            const auto found = context->ahud_state->registrations.find(handle.id);
            if (found == context->ahud_state->registrations.end() ||
                found->second->proxy_handle.generation != handle.generation) {
                return StatusV1(
                    abi::kSTATUS_V1_NOT_FOUND,
                    "AHUD subscription is not registered");
            }
            registration = found->second;
        }
        if (!context->owner.scope->Release(registration->ledger_token)) {
            return StatusV1(
                abi::kSTATUS_V1_NOT_FOUND,
                "AHUD subscription is not registered");
        }
        const std::uint32_t revoke_status =
            registration->revoke_status.load(std::memory_order_acquire);
        return revoke_status == abi::kSTATUS_V1_OK
            ? StatusV1(abi::kSTATUS_V1_OK)
            : StatusV1(revoke_status, "AHUD provider rejected unsubscription");
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

#if ABC_SDK_HAS_MODS
    static const abi::ModsServiceV1* QueryModsProvider() noexcept {
        const auto* table = static_cast<const abi::ModsServiceV1*>(abc::ProcessAdapterServices().Query(
            abi::kMODS_SERVICE_V1_ID, abi::kMODS_SERVICE_V1_VERSION));
        return table && table->struct_size >= offsetof(abi::ModsServiceV1, synchronize) + sizeof(table->synchronize) &&
            table->service_version >= abi::kMODS_SERVICE_V1_VERSION && table->compatibility_mode &&
            table->enumerate && table->set_enabled && table->assets && table->synchronize ? table : nullptr;
    }

    static bool HasReloadApi(const abi::ModsServiceV1* table) noexcept {
        return table && table->struct_size >= sizeof(*table) && table->prepare_world_reload &&
            table->commit_world_reload && table->finish_world_reload;
    }

    static const abi::ModsServiceV1* ReloadProvider(const ModsReload& reload) noexcept {
        const auto* current = QueryModsProvider();
        return current == reload.provider && HasReloadApi(current) && current->user == reload.owner
            ? current : nullptr;
    }

    template <class Callback>
    static abi::StatusV1 InvokeModsService(
        void* user, Callback&& callback, bool worker_only = false) noexcept {
        return InvokeScopedPlatform(user, [&](GenerationContext& context) {
            auto domain = context.owner.thread_domain
                ? context.owner.thread_domain() : abc::LogThreadDomain::Unknown;
            // Scheduler callbacks run on their own worker, outside the manager's logging scopes.
            if (domain == abc::LogThreadDomain::Unknown && context.owner.platform->IsWorkerThread()) {
                domain = abc::LogThreadDomain::Worker;
            }
            if (domain != abc::LogThreadDomain::Worker &&
                (worker_only || domain != abc::LogThreadDomain::Lifecycle)) {
                return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "invalid mod operation thread");
            }
            const auto* provider = QueryModsProvider();
            return provider ? callback(*provider) : StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
        });
    }

    static uint32_t ABC_CALL ModsModeV1(void* user) noexcept try {
        uint32_t mode = 1;
        static_cast<void>(InvokeScopedPlatform(user, [&](GenerationContext&) {
            const auto* provider = QueryModsProvider();
            if (provider) mode = provider->compatibility_mode(provider->user);
            return StatusV1(abi::kSTATUS_V1_OK);
        }));
        return mode;
    } catch (...) { return 1; }

    static abi::StatusV1 ABC_CALL ModsEnumerateV1(
        void* user, abi::ModVisitorV1 visitor, void* visitor_user) noexcept try {
        return InvokeModsService(user, [&](const auto& p) {
            return p.enumerate(p.user, visitor, visitor_user);
        });
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL ModsSetEnabledV1(
        void* user, abi::StringViewV1 key, uint32_t enabled) noexcept try {
        return InvokeModsService(user, [&](const auto& p) {
            return p.set_enabled(p.user, key, enabled);
        });
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL ModsAssetsV1(
        void* user, abi::StringViewV1 key, abi::ModAssetVisitorV1 visitor,
        void* visitor_user) noexcept try {
        return InvokeModsService(user, [&](const auto& p) {
            return p.assets(p.user, key, visitor, visitor_user);
        });
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL ModsSynchronizeV1(void* user) noexcept try {
        return InvokeModsService(user, [&](const auto& p) { return p.synchronize(p.user); }, true);
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL ModsPrepareWorldReloadV1(
        void* user, abi::ModAssetVisitorV1 visitor, void* visitor_user,
        abi::GenerationHandleV1* transaction) noexcept try {
        if (!visitor || !transaction) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        *transaction = {};
        return InvokeModsService(user, [&](const auto& provider) {
            if (!HasReloadApi(&provider)) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
            auto& context = *static_cast<GenerationContext*>(user);
            auto reload = std::make_shared<ModsReload>();
            reload->provider = &provider;
            reload->owner = provider.user;
            {
                // Reserve the slot before the provider calls the synchronous visitor.
                // The visitor may re-enter the service. No mutex is held during callbacks.
                std::scoped_lock lock(context.mods_reload_mutex);
                if (context.mods_reload) return StatusV1(abi::kSTATUS_V1_CONFLICT);
                context.mods_reload = reload;
            }
            struct Reservation {
                GenerationContext& context;
                bool published{};
                ~Reservation() {
                    if (published) return;
                    std::scoped_lock lock(context.mods_reload_mutex);
                    context.mods_reload.reset();
                }
            } reservation{context};
            const auto status = provider.prepare_world_reload(
                provider.user, visitor, visitor_user, &reload->token);
            if (status.code) return status;
            if (!reload->token.id) return StatusV1(abi::kSTATUS_V1_FAILED, "invalid mod reload handle");
            const auto finish = [reload] {
                const auto* current = ReloadProvider(*reload);
                reload->finish_code = current
                    ? current->finish_world_reload(current->user, reload->token).code
                    : abi::kSTATUS_V1_UNAVAILABLE;
            };
            std::uint64_t ledger{};
            try {
                ledger = context.owner.scope->Register(
                    abc::PluginResourceKind::Task, "mod-world-reload", finish);
            } catch (...) {
                finish();
                throw;
            }
            if (!ledger) {
                finish();
                return StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
            }
            {
                std::scoped_lock lock(context.mods_reload_mutex);
                reload->ledger = ledger;
                reservation.published = true;
            }
            // Provider-local token sequences restart when a service is replaced.
            *transaction = {ledger, context.owner.generation};
            return StatusV1(abi::kSTATUS_V1_OK);
        }, true);
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static std::shared_ptr<ModsReload> FindReload(
        GenerationContext& context, abi::GenerationHandleV1 transaction, bool remove) {
        std::scoped_lock lock(context.mods_reload_mutex);
        if (!transaction.id || transaction.generation != context.owner.generation ||
            !context.mods_reload || transaction.id != context.mods_reload->ledger) return {};
        return remove ? std::exchange(context.mods_reload, {}) : context.mods_reload;
    }

    static abi::StatusV1 ABC_CALL ModsCommitWorldReloadV1(
        void* user, abi::GenerationHandleV1 transaction) noexcept try {
        return InvokeScopedPlatform(user, [&](GenerationContext& context) {
            const auto reload = FindReload(context, transaction, false);
            if (!reload) return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
            const auto* provider = ReloadProvider(*reload);
            return provider ? provider->commit_world_reload(provider->user, reload->token)
                            : StatusV1(abi::kSTATUS_V1_UNAVAILABLE);
        });
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }

    static abi::StatusV1 ABC_CALL ModsFinishWorldReloadV1(
        void* user, abi::GenerationHandleV1 transaction) noexcept try {
        return InvokeScopedPlatform(user, [&](GenerationContext& context) {
            const auto reload = FindReload(context, transaction, true);
            if (!reload || !context.owner.scope->Release(reload->ledger)) {
                return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
            }
            return StatusV1(reload->finish_code);
        });
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "product service callback failed"); }
#endif
};

}  // namespace ue::detail
ABC_NAMESPACE_END
