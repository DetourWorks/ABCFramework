#include <abc/unity/unity_plugin_service_extension.hpp>
#include <abc/unity/unity_plugin_capabilities.hpp>
#include <abc/adapter_service_registry.hpp>
#include <abc/obfuscated_literal.hpp>
#include <abc/thread_local_value.hpp>
#include <abc/unity/unity_method_hook.hpp>
#include <abc/brand_abi_aliases.hpp>

#include <abc/scoped_platform_services.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace unity {
namespace {

abi::StatusV1 StatusV1(std::uint32_t code, const char* message = nullptr) noexcept {
    return {code, 0, {message, message ? std::strlen(message) : 0U}};
}

bool IsSafeToken(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128 || value.find('\0') != std::string_view::npos ||
        value == "." || value == "..") return false;
    for (const char character : value) {
        const bool alpha_numeric = (character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9');
        if (!alpha_numeric && character != '.' && character != '_' && character != '-') return false;
    }
    return value.find("..") == std::string_view::npos;
}

ThreadLocalObject<std::string> g_method_hook_diagnostic;

struct OverlayProxyState;
struct OverlayProxyRegistration final {
    abc::PluginExtensionOwner owner;
    std::shared_ptr<abc::PluginScope> scope;
    std::weak_ptr<OverlayProxyState> state;
    std::uint64_t generation{};
    std::uint64_t ledger_token{};
    std::uintptr_t callback_token{};
    abi::GenerationHandleV1 proxy_handle{};
    const abi::UnityOverlayServiceV1* service{};
    abi::GenerationHandleV1 service_handle{};
    abi::UnityOverlayDrawCallbackV1 callback{};
    void* callback_user{};
    std::atomic_bool active{};
    std::atomic_bool revoked{};
    std::atomic<std::uint32_t> revoke_status{abi::kSTATUS_V1_OK};
};
struct OverlayProxyState final {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<OverlayProxyRegistration>> registrations;
    std::uint64_t next_handle_id{1};
};

std::mutex g_overlay_callback_mutex;
std::unordered_map<std::uintptr_t, std::weak_ptr<OverlayProxyRegistration>> g_overlay_callbacks;
std::atomic<std::uintptr_t> g_next_overlay_callback_token{1};

struct UnityPluginGenerationContext final {
    UnityPluginExtensionOptions options;
    abc::PluginExtensionOwner owner;
    std::shared_ptr<abc::PluginScope> scope;
    const abc::PluginCapabilityGrant* capabilities{};
    abc::ScopedPlatformServices* platform{};
    std::uint64_t generation{};
    std::shared_ptr<OverlayProxyState> overlay_state;
    abi::UnityOverlayServiceV1 overlay{};
    abi::UnityMethodHookServiceV1 method_hook{};
    abi::UnityMethodHookServiceV2 method_hook_v2{};
};

bool ValidServiceContext(const UnityPluginGenerationContext* context) noexcept {
    if (!context || !context->scope || !context->owner.is_valid) return false;
    try {
        return context->owner.is_valid() && context->generation == context->scope->Generation() &&
            context->owner.plugin_id == context->scope->Owner();
    } catch (...) { return false; }
}
abc::PluginScope::CallbackLease AcquireServiceCallback(const UnityPluginGenerationContext* context) noexcept {
    if (!context || !context->owner.acquire_callback) return {};
    try { return context->owner.acquire_callback(); } catch (...) { return {}; }
}
abc::ScopedPluginServiceOwner ScopedPlatformOwner(const UnityPluginGenerationContext& context) {
    return {context.scope, {}, {}};
}
template <typename Callback>
abi::StatusV1 InvokeScopedPlatform(void* user, Callback&& callback) noexcept {
    auto* context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || !context->platform || !context->owner.hooks)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    auto lease = AcquireServiceCallback(context);
    if (!lease) return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    try { return callback(*context); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "scoped Unity service failed"); }
}

constexpr std::size_t kOverlayServiceV1Size =
    offsetof(abi::UnityOverlayServiceV1, unsubscribe) +
    sizeof(abi::UnityOverlayServiceV1::unsubscribe);

bool ValidOverlayServiceV1(const abi::UnityOverlayServiceV1* service) noexcept {
    return service != nullptr && service->struct_size >= kOverlayServiceV1Size &&
        service->service_version >= abi::kUNITY_OVERLAY_SERVICE_V1_VERSION &&
        service->subscribe != nullptr && service->unsubscribe != nullptr;
}

const abi::UnityOverlayServiceV1* QueryOverlayServiceV1() noexcept {
    const void* service = abc::ProcessAdapterServices().Query(
        abi::kUNITY_OVERLAY_SERVICE_V1_ID,
        abi::kUNITY_OVERLAY_SERVICE_V1_VERSION);
    const auto* overlay = static_cast<const abi::UnityOverlayServiceV1*>(service);
    return ValidOverlayServiceV1(overlay) ? overlay : nullptr;
}

void RevokeOverlayRegistration(
    const std::shared_ptr<OverlayProxyRegistration>& registration) noexcept {
    if (registration == nullptr || registration->revoked.exchange(true)) return;
    registration->active.store(false, std::memory_order_release);
    {
        std::scoped_lock lock(g_overlay_callback_mutex);
        g_overlay_callbacks.erase(registration->callback_token);
    }
    if (ValidOverlayServiceV1(registration->service)) {
        try {
            const abi::StatusV1 status = registration->service->unsubscribe(
                registration->service->user, registration->service_handle);
            registration->revoke_status.store(status.code, std::memory_order_release);
        } catch (...) {
            registration->revoke_status.store(
                abi::kSTATUS_V1_FAILED, std::memory_order_release);
        }
    }
    if (registration->revoke_status.load(std::memory_order_acquire) == abi::kSTATUS_V1_OK) {
        if (const auto state = registration->state.lock()) {
            std::scoped_lock lock(state->mutex);
            const auto found = state->registrations.find(registration->proxy_handle.id);
            if (found != state->registrations.end() && found->second == registration) {
                state->registrations.erase(found);
            }
        }
    }
}

void InvokeOverlayDrawCallbackImpl(
    void* user, const abi::UnityOverlayFrameV1* frame) {
    // The adapter snapshots opaque callback users before dispatch. A snapshot
    // may arrive after unsubscribe and generation destruction, so never
    // dereference user as an object pointer.
    std::shared_ptr<OverlayProxyRegistration> registration;
    {
        std::scoped_lock lock(g_overlay_callback_mutex);
        const auto found = g_overlay_callbacks.find(reinterpret_cast<std::uintptr_t>(user));
        if (found == g_overlay_callbacks.end()) return;
        registration = found->second.lock();
    }
    if (!registration || !registration->active.load(std::memory_order_acquire) ||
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
            try { registration->owner.log(abi::kCORE_LOG_LEVEL_V1_ERROR,
                "exception in ABI v1 overlay callback"); } catch (...) {}
        }
    }
}

void ABC_CALL InvokeOverlayDrawCallbackV1(
    void* user, const abi::UnityOverlayFrameV1* frame) noexcept {
    try { InvokeOverlayDrawCallbackImpl(user, frame); } catch (...) {}
}

abi::StatusV1 ABC_CALL SubscribeOverlayV1(
    void* user, abi::UnityOverlayDrawCallbackV1 callback, void* callback_user,
    abi::GenerationHandleV1* handle) noexcept {
    if (handle == nullptr || callback == nullptr) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT,
            "overlay subscription arguments are invalid");
    }
    *handle = {};
    auto* const context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || context->overlay_state == nullptr) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT,
            "plugin overlay service context is invalid");
    }
    auto service_callback = AcquireServiceCallback(context);
    if (!service_callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    const abi::UnityOverlayServiceV1* const service = QueryOverlayServiceV1();
    if (service == nullptr) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "overlay service is not ready");
    }
    std::shared_ptr<OverlayProxyRegistration> registration;
    bool subscribed{};
    try {
        registration = std::make_shared<OverlayProxyRegistration>();
        registration->scope = context->scope;
        registration->state = context->overlay_state;
        registration->owner = context->owner;
        registration->generation = context->generation;
        registration->service = service;
        registration->callback = callback;
        registration->callback_user = callback_user;
        registration->callback_token = g_next_overlay_callback_token.fetch_add(1, std::memory_order_relaxed);
        if (!registration->callback_token)
            return StatusV1(abi::kSTATUS_V1_FAILED, "overlay callback token space is exhausted");

        abi::StatusV1 status = service->subscribe(
            service->user, InvokeOverlayDrawCallbackV1,
            reinterpret_cast<void*>(registration->callback_token),
            &registration->service_handle);
        if (status.code != abi::kSTATUS_V1_OK) return status;
        subscribed = true;
        if (registration->service_handle.id == 0) {
            RevokeOverlayRegistration(registration);
            return StatusV1(
                abi::kSTATUS_V1_FAILED,
                "overlay service returned an invalid subscription handle");
        }

        {
            std::scoped_lock lock(context->overlay_state->mutex);
            std::uint64_t id = context->overlay_state->next_handle_id++;
            if (id == 0) id = context->overlay_state->next_handle_id++;
            registration->proxy_handle = {id, context->generation};
            context->overlay_state->registrations.emplace(id, registration);
        }
        {
            std::scoped_lock lock(g_overlay_callback_mutex);
            g_overlay_callbacks.emplace(registration->callback_token, registration);
        }
        registration->active.store(true, std::memory_order_release);
        registration->ledger_token = context->scope->Register(
            abc::PluginResourceKind::Subscription,
            ABC_TEXT(ABC_BRAND_LOWER ".unity.overlay.draw"),
            [registration] { RevokeOverlayRegistration(registration); });
        if (registration->ledger_token == 0) {
            RevokeOverlayRegistration(registration);
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        }
        if (registration->revoked.load(std::memory_order_acquire)) {
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
        }
        *handle = registration->proxy_handle;
        return StatusV1(abi::kSTATUS_V1_OK);
    } catch (...) {
        if (subscribed) RevokeOverlayRegistration(registration);
        return StatusV1(abi::kSTATUS_V1_FAILED, "overlay subscription failed");
    }
}

abi::StatusV1 ABC_CALL UnsubscribeOverlayV1(
    void* user, const abi::GenerationHandleV1 handle) noexcept {
    auto* const context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || context->overlay_state == nullptr ||
        handle.id == 0 || handle.generation != context->generation) {
        return StatusV1(
            abi::kSTATUS_V1_INVALID_ARGUMENT,
            "overlay subscription handle is invalid");
    }
    auto service_callback = AcquireServiceCallback(context);
    if (!service_callback) {
        return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "plugin scope is stopping");
    }
    std::shared_ptr<OverlayProxyRegistration> registration;
    {
        std::scoped_lock lock(context->overlay_state->mutex);
        const auto found = context->overlay_state->registrations.find(handle.id);
        if (found == context->overlay_state->registrations.end() ||
            found->second->proxy_handle.generation != handle.generation) {
            return StatusV1(
                abi::kSTATUS_V1_NOT_FOUND,
                "overlay subscription is not registered");
        }
        registration = found->second;
    }
    if (!context->scope->Release(registration->ledger_token)) {
        return StatusV1(
            abi::kSTATUS_V1_NOT_FOUND,
            "overlay subscription is not registered");
    }
    const std::uint32_t revoke_status =
        registration->revoke_status.load(std::memory_order_acquire);
    return revoke_status == abi::kSTATUS_V1_OK
        ? StatusV1(abi::kSTATUS_V1_OK)
        : StatusV1(revoke_status, "overlay provider rejected unsubscription");
}

bool ValidUnityMethodHookSpec(const abi::UnityMethodHookSpecV2* spec,
    const abi::UnityMethodHookInfoV2* info) noexcept {
    return spec && spec->struct_size >= sizeof(*spec) && info && info->struct_size >= sizeof(*info) &&
        spec->detour && spec->label.data && IsSafeToken({spec->label.data,spec->label.size}) &&
        !(spec->flags & ~(abi::kHOOK_FLAG_V2_START_ENABLED | abi::kHOOK_FLAG_V2_NO_FOLLOW_JMP)) &&
        (!spec->abi_evidence.size || (spec->abi_evidence.data &&
            IsSafeToken({spec->abi_evidence.data,spec->abi_evidence.size})));
}

ScopedPlatformServices::HookInstallation InstallUnityMethodHook(UnityPluginGenerationContext& context,
    const abi::UnityMethodHookSpecV2& spec, abi::UnityMethodHookInfoV2& info) noexcept {
    const auto owner = ScopedPlatformOwner(context);
    try {
        abi::UnityMethodHookRequestV1 request{sizeof(request),spec.method,spec.detour,nullptr,spec.label,spec.abi_evidence};
        UnityMethodHookPlan plan;
        auto& diagnostic = g_method_hook_diagnostic.Get();
        const auto prepared = PrepareUnityMethodHook(request,*context.owner.hooks,plan,diagnostic);
        if (prepared.code != abi::kSTATUS_V1_OK)
            return {StatusV1(prepared.code,diagnostic.empty() ? "method hook preparation failed" : diagnostic.c_str())};
        HookCreateInfo created;
        const auto kind = plan.strategy ? HookTargetKind::Extension : HookTargetKind::CodeAddress;
        const auto installation = context.platform->InstallStrategyHook(owner,{kind,reinterpret_cast<std::uintptr_t>(plan.identity)},spec.detour,
            std::string(spec.label.data,spec.label.size),
            {std::clamp(spec.priority,-1000,1000),!(spec.flags & abi::kHOOK_FLAG_V2_NO_FOLLOW_JMP)},
            std::move(plan.strategy),created);
        if (installation.status.code != abi::kSTATUS_V1_OK) return installation;
        info = {sizeof(info),plan.flags,created.chain_index,0,created.resolved_target,created.original,
            {created.id,owner.scope->Generation()}};
        if (spec.flags & abi::kHOOK_FLAG_V2_START_ENABLED) {
            const auto enabled = context.platform->EnableHook(owner,info.handle);
            if (enabled.code != abi::kSTATUS_V1_OK) { static_cast<void>(context.platform->ReleaseHook(owner,info.handle)); return {enabled}; }
            info.enabled = 1;
        }
        return {StatusV1(abi::kSTATUS_V1_OK)};
    } catch (...) { return {StatusV1(abi::kSTATUS_V1_FAILED,"method hook creation failed")}; }
}

abi::StatusV1 CreateUnityMethodHookImpl(UnityPluginGenerationContext& context,
    const abi::UnityMethodHookRequestV1* request, abi::UnityMethodHookInfoV1* info) noexcept {
    const auto owner = ScopedPlatformOwner(context);
    if (!request || request->struct_size < sizeof(*request) || !request->passthrough ||
        !info || info->struct_size < sizeof(*info)) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
    abi::UnityMethodHookSpecV2 spec{sizeof(spec),abi::kHOOK_FLAG_V2_NO_FOLLOW_JMP,
        0,0,request->method,request->detour,request->label,request->abi_evidence};
    abi::UnityMethodHookInfoV2 created{sizeof(created)};
    if (!ValidUnityMethodHookSpec(&spec,&created))
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT,"method hook request is invalid");
    *info = {sizeof(*info)};
    auto installed = InstallUnityMethodHook(context,spec,created);
    if (installed.backend_failed) installed.status.code = abi::kSTATUS_V1_CONFLICT;
    if (installed.status.code != abi::kSTATUS_V1_OK) return installed.status;
    *request->passthrough = created.original;
    *info = {sizeof(*info),created.flags,created.original,created.handle};
    const auto enabled = context.platform->EnableHook(owner,info->handle);
    if (enabled.code == abi::kSTATUS_V1_OK) return enabled;
    const auto removed = context.platform->ReleaseHook(owner,info->handle);
    *request->passthrough = 0;
    *info = {sizeof(*info)};
    return StatusV1(removed.code == abi::kSTATUS_V1_OK || removed.code == abi::kSTATUS_V1_NOT_FOUND
        ? abi::kSTATUS_V1_CONFLICT : abi::kSTATUS_V1_FAILED,"method hook setup failed");
}


abi::StatusV1 ABC_CALL CreateUnityMethodHookV1(void* user,
    const abi::UnityMethodHookRequestV1* request, abi::UnityMethodHookInfoV1* info) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        return CreateUnityMethodHookImpl(context, request, info);
    });
}
abi::StatusV1 ABC_CALL CreateUnityMethodHookV2(void* user,
    const abi::UnityMethodHookSpecV2* spec, abi::UnityMethodHookInfoV2* info) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        if (!ValidUnityMethodHookSpec(spec,info))
            return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT,"method hook specification is invalid");
        *info = {sizeof(*info)};
        return InstallUnityMethodHook(context, *spec, *info).status;
    });
}
abi::StatusV1 ABC_CALL RefreshUnityMethodHookV1(void* user, abi::GenerationHandleV1 handle) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        const auto admission = RefreshUnityMethodHookDomain();
        if (admission.code != abi::kSTATUS_V1_OK) return admission;
        return context.platform->RefreshHook(ScopedPlatformOwner(context), handle);
    });
}
abi::StatusV1 ABC_CALL WithUnityMethodHookRuntimeV1(void* user,
    abi::GenerationHandleV1 lease, abi::Il2CppCallbackV2 callback, void* callback_user) noexcept {
    auto* context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || !context->owner.hooks || !callback)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    // The supplied hook lease keeps this generation alive after service admission freezes.
    try {
        if (lease.generation != context->generation ||
            !context->owner.hooks->IsCurrentThreadInCallbackLease(lease.id, context->scope.get()))
            return StatusV1(abi::kSTATUS_V1_NOT_FOUND, "hook callback lease is stale");
        return context->options.invoke_method_hook_runtime
            ? context->options.invoke_method_hook_runtime(callback, callback_user)
            : StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "method hook runtime admission is not published");
    } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "exception in method hook runtime callback"); }
}
abi::StatusV1 ABC_CALL ReleaseHookV1(void* user, abi::GenerationHandleV1 handle) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        return context.platform->ReleaseHook(ScopedPlatformOwner(context), handle);
    });
}
abi::StatusV1 ABC_CALL EnableHookV2(void* user, abi::GenerationHandleV1 handle) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        return context.platform->EnableHook(ScopedPlatformOwner(context), handle);
    });
}
abi::StatusV1 ABC_CALL DisableHookV2(void* user, abi::GenerationHandleV1 handle) noexcept {
    return InvokeScopedPlatform(user, [&](UnityPluginGenerationContext& context) {
        return context.platform->DisableHook(ScopedPlatformOwner(context), handle);
    });
}
abi::StatusV1 ABC_CALL BeginHookCallbackV1(void* user, abi::GenerationHandleV1 hook,
    abi::GenerationHandleV1* lease) noexcept {
    auto* context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || !context->platform)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    try { return context->platform->BeginHookCallback(context->scope.get(), hook, lease); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "hook callback entry failed"); }
}
abi::StatusV1 ABC_CALL EndHookCallbackV1(void* user, abi::GenerationHandleV1 lease) noexcept {
    auto* context = static_cast<UnityPluginGenerationContext*>(user);
    if (!ValidServiceContext(context) || !context->platform)
        return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT, "plugin service context is invalid");
    // Do not reacquire callback admission here: the existing lease must drain after Freeze.
    try { return context->platform->EndHookCallback(context->scope.get(), lease); }
    catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "hook callback lease release failed"); }
}

class UnityPluginServiceExtension final : public abc::IPluginServiceExtension {
public:
    explicit UnityPluginServiceExtension(UnityPluginExtensionOptions options) : options_(options) {}
    void RegisterCapabilities(abc::PluginCapabilityPolicyBuilder& builder) const override {
        RegisterUnityPluginCapabilities(builder);
    }
    std::shared_ptr<void> CreatePluginContext(const abc::PluginExtensionOwner& owner) override {
        auto context = std::make_shared<UnityPluginGenerationContext>();
        context->options = options_;
        context->owner = owner;
        context->scope = owner.scope;
        context->capabilities = owner.capabilities;
        context->platform = owner.platform;
        context->generation = owner.generation;
        context->overlay_state = std::make_shared<OverlayProxyState>();
        context->overlay = {sizeof(context->overlay), abi::kUNITY_OVERLAY_SERVICE_V1_VERSION,
            context.get(), SubscribeOverlayV1, UnsubscribeOverlayV1};
        context->method_hook = {sizeof(context->method_hook), abi::kUNITY_METHOD_HOOK_SERVICE_V1_VERSION,
            context.get(), CreateUnityMethodHookV1, RefreshUnityMethodHookV1, ReleaseHookV1,
            BeginHookCallbackV1, EndHookCallbackV1, WithUnityMethodHookRuntimeV1};
        context->method_hook_v2 = {sizeof(context->method_hook_v2), abi::kUNITY_METHOD_HOOK_SERVICE_V2_VERSION,
            context.get(), CreateUnityMethodHookV1, RefreshUnityMethodHookV1, ReleaseHookV1,
            BeginHookCallbackV1, EndHookCallbackV1, WithUnityMethodHookRuntimeV1,
            CreateUnityMethodHookV2, EnableHookV2, DisableHookV2};
        return context;
    }
    abc::abi::StatusV1 QueryService(void* user, std::string_view suffix,
        std::uint32_t minimum_version, const void** table) noexcept override {
        if (!table) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        *table = nullptr;
        auto* context = static_cast<UnityPluginGenerationContext*>(user);
        if (!ValidServiceContext(context)) return StatusV1(abi::kSTATUS_V1_INVALID_ARGUMENT);
        try {
            if (suffix == "unity.method-hook") {
                if (minimum_version == 2) *table = &context->method_hook_v2;
                else if (minimum_version <= context->method_hook.service_version) *table = &context->method_hook;
                return *table ? StatusV1(abi::kSTATUS_V1_OK)
                    : StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "requested method hook version is unavailable");
            }
            if (suffix == "unity.overlay") {
                if (minimum_version > abi::kUNITY_OVERLAY_SERVICE_V1_VERSION || !QueryOverlayServiceV1())
                    return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "overlay service is not ready");
                *table = &context->overlay;
                return StatusV1(abi::kSTATUS_V1_OK);
            }
            if (!suffix.starts_with("unity.")) return StatusV1(abi::kSTATUS_V1_NOT_FOUND);
            const std::string id = ABC_TEXT(ABC_BRAND_LOWER ".") + std::string(suffix);
            if (const auto* adapter = ProcessAdapterServices().Query(id, minimum_version)) {
                *table = adapter;
                return StatusV1(abi::kSTATUS_V1_OK);
            }
            return StatusV1(abi::kSTATUS_V1_UNAVAILABLE, "service is not ready");
        } catch (...) { return StatusV1(abi::kSTATUS_V1_FAILED, "Unity service query failed"); }
    }
    bool RevokeScope(void* user, std::chrono::steady_clock::time_point deadline,
        abc::PluginExtensionRevokePhase phase) noexcept override {
        auto* context = static_cast<UnityPluginGenerationContext*>(user);
        if (!context) return true;
        try {
            bool revoked = true;
            std::vector<std::shared_ptr<OverlayProxyRegistration>> overlays;
            {
                std::scoped_lock lock(context->overlay_state->mutex);
                for (const auto& [id, registration] : context->overlay_state->registrations)
                    overlays.push_back(registration);
            }
            for (const auto& registration : overlays) {
                if (!context->scope->Release(registration->ledger_token)) RevokeOverlayRegistration(registration);
                if (registration->revoke_status.load(std::memory_order_acquire) != abi::kSTATUS_V1_OK)
                    revoked = false;
            }
            // Source revocation must still run when the shared stop deadline has
            // expired, so quarantined generations cannot retain callback publication.
            return revoked && (phase == abc::PluginExtensionRevokePhase::PreStop ||
                overlays.empty() || std::chrono::steady_clock::now() < deadline);
        } catch (...) { return false; }
    }
    std::uint64_t Revision() const noexcept override { return ProcessAdapterServices().Revision(); }
    std::vector<abc::PluginExtensionServiceView> Services() const override {
        std::vector<abc::PluginExtensionServiceView> result;
        for (const auto& service : ProcessAdapterServices().Snapshot())
            result.push_back({service.id, service.version, service.table != nullptr});
        result.push_back({abi::kUNITY_METHOD_HOOK_SERVICE_V1_ID, 2, true, true});
        return result;
    }
    const void* RawProvider(std::string_view id, std::uint32_t version) const noexcept override {
        return ProcessAdapterServices().Query(id, version);
    }
private:
    UnityPluginExtensionOptions options_;
};

} // namespace

std::shared_ptr<abc::IPluginServiceExtension> CreateUnityPluginServiceExtension(UnityPluginExtensionOptions options) {
    return std::make_shared<UnityPluginServiceExtension>(options);
}

} // namespace unity
ABC_NAMESPACE_END
