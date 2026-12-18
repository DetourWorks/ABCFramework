#include "abc/pointer_slot_strategy.hpp"
#include "abc/target_resolver.hpp"
#include <Windows.h>
#include <algorithm>
#include <unordered_map>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace {
SRWLOCK g_pointer_protection_lock = SRWLOCK_INIT;

class PointerProtectionGuard final {
public:
    PointerProtectionGuard() noexcept { AcquireSRWLockExclusive(&g_pointer_protection_lock); }
    ~PointerProtectionGuard() { ReleaseSRWLockExclusive(&g_pointer_protection_lock); }
};

void Error(HookBackendError* error, HookBackendError::Code code, std::uintptr_t ip) noexcept {
    if (error) {
        error->code = code; error->ip = ip;
        try {
            switch(code) {
            case HookBackendError::Code::OwnershipLost: error->detail="pointer slot is no longer owned by this hook";break;
            case HookBackendError::Code::ProtectFailed: error->detail="pointer slot page protection failed";break;
            case HookBackendError::Code::NotExecutable: error->detail="pointer slot target is not executable";break;
            default: error->detail="pointer slot alignment or memory range is invalid";break;
            }
        } catch (...) {}
    }
}
bool RestoreProtectionLocked(void** slot,std::uint32_t& pending,HookBackendError* error) noexcept {
    if (!pending) return true;
    DWORD ignored{};
    if (!VirtualProtect(slot,sizeof(void*),pending,&ignored)) {
        Error(error,HookBackendError::Code::ProtectFailed,reinterpret_cast<std::uintptr_t>(slot));return false;
    }
    pending=0;
    return true;
}

bool RestoreProtection(void** slot, std::uint32_t& pending, HookBackendError* error) noexcept {
    PointerProtectionGuard guard;
    return RestoreProtectionLocked(slot, pending, error);
}
}
bool ExchangeHookPointer(void** slot, void* expected, void* desired, HookBackendError* error,
                         std::uint32_t* pending_protection) noexcept {
    const auto address = reinterpret_cast<std::uintptr_t>(slot);
    std::uint32_t local_protection{};
    if (!pending_protection) pending_protection = &local_protection;
    PointerProtectionGuard guard;
    if (!RestoreProtectionLocked(slot,*pending_protection,error)) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (address % alignof(void*) || !VirtualQuery(slot, &info, sizeof(info)) ||
        info.State != MEM_COMMIT || (info.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        info.RegionSize < sizeof(void*) || address - reinterpret_cast<std::uintptr_t>(info.BaseAddress) > info.RegionSize - sizeof(void*)) {
        Error(error, HookBackendError::Code::InvalidArgument, address); return false;
    }
    const auto protection = info.Protect & 0xFF;
    DWORD previous{};
    const bool writable = protection == PAGE_READWRITE || protection == PAGE_WRITECOPY ||
        protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
    if (!writable && !VirtualProtect(slot, sizeof(void*), IsHookExecutable(address) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE, &previous)) {
        Error(error, HookBackendError::Code::ProtectFailed, address); return false;
    }
    *pending_protection=previous;
    const auto observed = InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(slot), desired, expected);
    bool restored = true;
    if (previous) {
        DWORD ignored{}; restored = VirtualProtect(slot, sizeof(void*), previous, &ignored) != FALSE;
        if (restored) *pending_protection=0;
    }
    if (!restored) Error(error, HookBackendError::Code::ProtectFailed, address);
    else if (observed != expected) Error(error, HookBackendError::Code::OwnershipLost, address);
    return restored && observed == expected;
}

namespace {
class PointerSlotStrategy final : public PhysicalHookStrategy {
public:
    explicit PointerSlotStrategy(std::uintptr_t slot) : slot_(reinterpret_cast<void**>(slot)) {}
    const char* BackendName() const noexcept override { return "PointerSlot"; }
    bool Attach(void* stub, std::atomic<void*>& entry, std::uintptr_t* original, HookBackendError* error) noexcept override {
        if (!ReadHookMemory(reinterpret_cast<std::uintptr_t>(slot_), &original_, sizeof(original_)) ||
            !IsHookExecutable(reinterpret_cast<std::uintptr_t>(original_))) {
            Error(error, HookBackendError::Code::NotExecutable, reinterpret_cast<std::uintptr_t>(slot_)); return false;
        }
        stub_ = stub;
        *original = reinterpret_cast<std::uintptr_t>(original_);
        entry.store(original_, std::memory_order_release);
        return ExchangeHookPointer(slot_, original_, stub_, error, &pending_protection_);
    }
    bool Detach(HookBackendError* error) noexcept override {
        if (!stub_) return true;
        if (!RestoreProtection(slot_,pending_protection_,error)) return false;
        void* current{};
        if (!ReadHookMemory(reinterpret_cast<std::uintptr_t>(slot_), &current, sizeof(current))) return false;
        if (current != stub_) {
            // External ownership is authoritative; never overwrite someone else's hook.
            if (current != original_) Error(error, HookBackendError::Code::OwnershipLost, reinterpret_cast<std::uintptr_t>(slot_));
            return true;
        }
        return ExchangeHookPointer(slot_, stub_, original_, error, &pending_protection_);
    }
private:
    void** slot_{};
    void* original_{};
    void* stub_{};
    std::uint32_t pending_protection_{};
};
struct Shadow final {
    void** object{};
    void** original{};
    std::vector<void*> table;
    std::size_t users{};
};
class ObjectVTableStrategy final : public PhysicalHookStrategy {
public:
    ObjectVTableStrategy(std::shared_ptr<Shadow> shadow, std::uint32_t index)
        : shadow_(std::move(shadow)), index_(index) {}
    const char* BackendName() const noexcept override { return "ObjectVTable"; }
    bool Attach(void* stub, std::atomic<void*>& entry, std::uintptr_t* original, HookBackendError* error) noexcept override {
        auto& shadow = *shadow_;
        auto** table = shadow.table.data() + 1;
        original_ = shadow.table[std::size_t{index_} + 1];
        stub_ = stub;
        attempted_ = true;
        *original = reinterpret_cast<std::uintptr_t>(original_);
        entry.store(original_, std::memory_order_release);
        if (!shadow.users && !ExchangeHookPointer(shadow.object, shadow.original, table, error, &object_protection_)) return false;
        if (!ExchangeHookPointer(table + index_, original_, stub, error, &slot_protection_)) return false;
        ++shadow.users;
        attached_ = true;
        return true;
    }
    bool Detach(HookBackendError* error) noexcept override {
        if (!attempted_) return true;
        auto& shadow = *shadow_;
        auto** table = shadow.table.data() + 1;
        if (!RestoreProtection(shadow.object,object_protection_,error) ||
            !RestoreProtection(table + index_,slot_protection_,error)) return false;
        void* current_slot{};
        if (!ReadHookMemory(reinterpret_cast<std::uintptr_t>(table + index_), &current_slot, sizeof(current_slot))) return false;
        if (current_slot == stub_ &&
            !ExchangeHookPointer(table + index_, stub_, original_, error, &slot_protection_)) return false;
        if (shadow.users == (attached_ ? 1u : 0u)) {
            void* current{};
            if (!ReadHookMemory(reinterpret_cast<std::uintptr_t>(shadow.object), &current, sizeof(current))) return false;
            if (current == table &&
                !ExchangeHookPointer(shadow.object, table, shadow.original, error, &object_protection_)) return false;
        }
        if (attached_) --shadow.users;
        attached_ = attempted_ = false;
        return true;
    }
private:
    std::shared_ptr<Shadow> shadow_;
    std::uint32_t index_{};
    void* original_{};
    void* stub_{};
    bool attached_{};
    bool attempted_{};
    std::uint32_t object_protection_{},slot_protection_{};
};
}
class ShadowVTableRegistry::Impl final {
public:
    std::unordered_map<std::uintptr_t, std::shared_ptr<Shadow>> active;
    // Tables can already have been loaded by a caller before the object's vptr
    // was restored. Retain their storage with the immutable host stub pages.
    std::vector<std::shared_ptr<Shadow>> retired;
};
ShadowVTableRegistry::ShadowVTableRegistry() : impl_(std::make_unique<Impl>()) {}
ShadowVTableRegistry::~ShadowVTableRegistry() = default;
std::unique_ptr<PhysicalHookStrategy> ShadowVTableRegistry::Create(TargetKey key, std::uint32_t count) {
    if (!count || key.secondary >= count || key.primary % alignof(void*)) return {};
    auto found = impl_->active.find(key.primary);
    if (found != impl_->active.end() && !found->second->users) {
        impl_->retired.push_back(found->second); impl_->active.erase(found); found = impl_->active.end();
    }
    std::shared_ptr<Shadow> shadow;
    if (found != impl_->active.end()) {
        shadow = found->second;
        void* table{};
        if (count + std::size_t{1} != shadow->table.size() ||
            !ReadHookMemory(key.primary, &table, sizeof(table)) || table != shadow->table.data() + 1) return {};
    } else {
        shadow = std::make_shared<Shadow>();
        shadow->object = reinterpret_cast<void**>(key.primary);
        if (!ReadHookMemory(key.primary, &shadow->original, sizeof(void*)) ||
            reinterpret_cast<std::uintptr_t>(shadow->original) < sizeof(void*)) return {};
        shadow->table.resize(std::size_t{count} + 1);
        if (!ReadHookMemory(reinterpret_cast<std::uintptr_t>(shadow->original) - sizeof(void*),
            shadow->table.data(), shadow->table.size() * sizeof(void*))) return {};
        for (std::size_t i = 1; i < shadow->table.size(); ++i)
            if (!IsHookExecutable(reinterpret_cast<std::uintptr_t>(shadow->table[i]))) return {};
        impl_->active.emplace(key.primary, shadow);
    }
    return std::make_unique<ObjectVTableStrategy>(std::move(shadow), key.secondary);
}
std::unique_ptr<PhysicalHookStrategy> CreatePointerSlotStrategy(std::uintptr_t slot) {
    return std::make_unique<PointerSlotStrategy>(slot);
}
ABC_NAMESPACE_END
