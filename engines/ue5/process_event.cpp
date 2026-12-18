#include <abc/ue5/process_event.hpp>
#include <abc/ue5/object_lookup.hpp>
#include <abc/ue5/ftext.hpp>
#include <abc/ue5/assets.hpp>
#include <abc/ue5/pak.hpp>
#include <abc/pattern.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue5 {
namespace {

bool FeatureRequires(
    const BuildProfile& profile,
    const std::string_view feature,
    const std::string_view symbol) {
    const auto found = profile.features.find(std::string(feature));
    return found != profile.features.end() &&
        std::find(found->second.begin(), found->second.end(), std::string(symbol)) !=
            found->second.end();
}

bool HasMatchingUnwindEntry(
    const abc::mem::ModuleInfo& module,
    const ResolvedSymbol& symbol) noexcept {
    DWORD64 image_base{};
    const auto* const unwind = RtlLookupFunctionEntry(
        static_cast<DWORD64>(symbol.address), &image_base, nullptr);
    return unwind != nullptr && image_base == static_cast<DWORD64>(module.base) &&
        unwind->BeginAddress == symbol.rva;
}

FeatureValidationResult ValidateProcessEventAbi(
    const BuildProfile& profile,
    const std::string_view feature,
    const ProfileResolutionSnapshot& snapshot,
    const SymbolMemory& memory) {
    if (feature != kUe5ProcessEventFeature ||
        !FeatureRequires(profile, feature, kUe5ProcessEventSymbol)) {
        return {false, "profile does not declare the UE5 ProcessEvent capability"};
    }

    const auto* const process_event = snapshot.FindSymbol(kUe5ProcessEventSymbol);
    if (process_event == nullptr || !process_event->Available()) {
        return {false, "ProcessEvent symbol is unavailable"};
    }
    const auto module = memory.FindModule(process_event->module);
    if (!module) return {false, "profile module is unavailable"};
    if (!HasMatchingUnwindEntry(*module, *process_event)) {
        return {false, "ProcessEvent has no matching unwind entry"};
    }

    // The invocation ABI is UObject*, UFunction*, parameters. Its verified
    // argument saves, FFrame construction and dispatch are compatibility data
    // in the Profile, tied to this entry rather than matched independently.
    constexpr std::array checkpoints{
        std::pair{"ue5.ProcessEvent.Arguments", "processEvent.argumentsOffset"},
        std::pair{"ue5.ProcessEvent.Frame", "processEvent.frameOffset"},
        std::pair{"ue5.ProcessEvent.OutParms", "processEvent.outParmsOffset"},
        std::pair{"ue5.ProcessEvent.Dispatch", "processEvent.dispatchOffset"},
    };
    const auto matches_declaration = [&](const ResolvedSymbol& symbol) {
        const auto declaration = profile.symbols.find(symbol.id);
        if (declaration == profile.symbols.end() ||
            declaration->second.resolve.kind != ProfileResolveKind::Direct ||
            declaration->second.resolve.addend != 0) return false;
        const auto pattern = abc::mem::Pattern::Parse(declaration->second.pattern);
        if (pattern.Size() == 0 || symbol.address < module->base ||
            pattern.Size() > module->size ||
            symbol.address - module->base > module->size - pattern.Size()) return false;
        std::vector<std::uint8_t> observed(pattern.Size());
        return memory.Read(symbol.address, observed.data(), observed.size()) &&
            !pattern.FindAll(observed, 1).empty();
    };
    if (!matches_declaration(*process_event)) {
        return {false, "ProcessEvent entry does not match the Profile"};
    }
    for (const auto& [symbol_id, offset_key] : checkpoints) {
        const auto* const checkpoint = snapshot.FindSymbol(symbol_id);
        const auto offset = profile.layout.find(offset_key);
        if (!FeatureRequires(profile, feature, symbol_id) || checkpoint == nullptr ||
            !checkpoint->Available() || checkpoint->module != process_event->module ||
            offset == profile.layout.end() || offset->second <= 0 ||
            static_cast<std::uint64_t>(offset->second) >= module->size ||
            checkpoint->address < process_event->address ||
            checkpoint->address - process_event->address !=
                static_cast<std::uint64_t>(offset->second) ||
            !matches_declaration(*checkpoint)) {
            return {false, "ProcessEvent ABI checkpoint is unavailable or mismatched: " +
                std::string(symbol_id)};
        }
    }
    const auto* const invoke = snapshot.FindSymbol("ue5.UFunction.Invoke");
    const auto call_offset = profile.layout.find("processEvent.invokeCallOffset");
    if (!FeatureRequires(profile, feature, "ue5.UFunction.Invoke") ||
        invoke == nullptr || !invoke->Available() || invoke->module != process_event->module ||
        !HasMatchingUnwindEntry(*module, *invoke) || !matches_declaration(*invoke) ||
        call_offset == profile.layout.end() || call_offset->second < 0 ||
        static_cast<std::uint64_t>(call_offset->second) >= module->size ||
        process_event->rva > module->size - static_cast<std::uint64_t>(call_offset->second) ||
        module->size - process_event->rva - static_cast<std::uint64_t>(call_offset->second) < 5U) {
        return {false, "ProcessEvent native invocation evidence is unavailable"};
    }
    const auto call_address = process_event->address +
        static_cast<std::uintptr_t>(call_offset->second);
    std::array<std::uint8_t, 5> call{};
    std::int32_t displacement{};
    if (!memory.Read(call_address, call.data(), call.size()) || call[0] != 0xE8U) {
        return {false, "ProcessEvent native invocation is not an E8 call"};
    }
    std::memcpy(&displacement, call.data() + 1U, sizeof(displacement));
    const auto target = static_cast<std::intptr_t>(call_address + call.size()) + displacement;
    if (target <= 0 || static_cast<std::uintptr_t>(target) != invoke->address) {
        return {false, "ProcessEvent native invocation target changed"};
    }
    return {true, {}};
}

FeatureValidationResult ValidateActorProcessEventAbi(
    const BuildProfile& profile,
    const std::string_view feature,
    const ProfileResolutionSnapshot& snapshot,
    const SymbolMemory& memory) {
    if (feature != kUe5ActorProcessEventFeature ||
        !FeatureRequires(profile, feature, kUe5ActorProcessEventSymbol)) {
        return {false, "profile does not declare the UE5 AActor ProcessEvent capability"};
    }

    const auto* const actor_process_event =
        snapshot.FindSymbol(kUe5ActorProcessEventSymbol);
    if (actor_process_event == nullptr || !actor_process_event->Available()) {
        return {false, "AActor ProcessEvent symbol is unavailable"};
    }
    const auto* const process_event = snapshot.FindSymbol(kUe5ProcessEventSymbol);
    if (process_event == nullptr || !process_event->Available()) {
        return {false, "ProcessEvent symbol is unavailable"};
    }
    const auto module = memory.FindModule(actor_process_event->module);
    if (!module) return {false, "profile module is unavailable"};
    if (!HasMatchingUnwindEntry(*module, *actor_process_event)) {
        return {false, "AActor ProcessEvent has no matching unwind entry"};
    }

    const auto declaration = profile.symbols.find(std::string(kUe5ActorProcessEventSymbol));
    const auto offset = profile.layout.find("actorProcessEvent.baseCallOffset");
    if (declaration == profile.symbols.end() ||
        declaration->second.resolve.kind != ProfileResolveKind::Direct ||
        declaration->second.resolve.addend != 0 || offset == profile.layout.end() ||
        offset->second < 0 || static_cast<std::uint64_t>(offset->second) >= module->size ||
        actor_process_event->rva > module->size - static_cast<std::uint64_t>(offset->second) ||
        module->size - actor_process_event->rva - static_cast<std::uint64_t>(offset->second) < 5U) {
        return {false, "AActor ProcessEvent dispatch evidence is unavailable"};
    }
    const auto pattern = abc::mem::Pattern::Parse(declaration->second.pattern);
    if (pattern.Size() == 0 || pattern.Size() > module->size ||
        actor_process_event->rva > module->size - pattern.Size()) {
        return {false, "AActor ProcessEvent entry evidence is outside the module"};
    }
    std::vector<std::uint8_t> bytes(pattern.Size());
    if (!memory.Read(actor_process_event->address, bytes.data(), bytes.size()) ||
        pattern.FindAll(bytes, 1).empty()) {
        return {false, "AActor ProcessEvent entry differs from the Profile"};
    }
    const auto call = actor_process_event->address + static_cast<std::uintptr_t>(offset->second);
    std::array<std::uint8_t, 5> instruction{};
    std::int32_t displacement{};
    if (!memory.Read(call, instruction.data(), instruction.size()) || instruction[0] != 0xE8U) {
        return {false, "AActor ProcessEvent base dispatch is not E8"};
    }
    std::memcpy(&displacement, instruction.data() + 1, sizeof(displacement));
    const auto target = static_cast<std::intptr_t>(call + instruction.size()) + displacement;
    if (target <= 0 || static_cast<std::uintptr_t>(target) != process_event->address) {
        return {false, "AActor ProcessEvent no longer dispatches to ProcessEvent"};
    }
    return {true, {}};
}

}  // namespace

void RegisterUe5FeatureLayoutValidators(FeatureLayoutValidatorRegistry& validators, const Ue5EnginePolicy& policy) {
    RegisterUe5ObjectLookupValidator(validators, policy);
    RegisterUe5FTextValidator(validators, policy);
    RegisterUe5AssetsValidator(validators);
    RegisterUe5PakValidator(validators);
    validators.Register(std::string(kUe5ProcessEventAbiValidator), policy.process_event ? policy.process_event : ValidateProcessEventAbi);
    validators.Register(
        std::string(kUe5ActorProcessEventAbiValidator),
        policy.actor_process_event ? policy.actor_process_event : ValidateActorProcessEventAbi);
}

FeatureLayoutValidatorRegistry Ue5FeatureLayoutValidators(const Ue5EnginePolicy& policy) {
    FeatureLayoutValidatorRegistry validators;
    RegisterUe5FeatureLayoutValidators(validators, policy);
    return validators;
}

Ue5ProcessEventInvoker CreateUe5ProcessEventInvoker(
    const BuildProfile& profile,
    const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const Ue5EnginePolicy& policy) {
    const auto& validate = policy.process_event ? policy.process_event : FeatureLayoutValidatorRegistry::Validator{ValidateProcessEventAbi};
    if (!validate(
            profile, kUe5ProcessEventFeature, resolution, memory).valid) {
        return {};
    }
    const auto* const process_event = resolution.FindSymbol(kUe5ProcessEventSymbol);
    if (process_event == nullptr || !process_event->Available()) return {};

    using ProcessEventFn = void(__fastcall*)(void*, void*, void*);
    const auto invoke = reinterpret_cast<ProcessEventFn>(process_event->address);
    return [invoke](
               const std::uintptr_t object,
               const std::uintptr_t function,
               void* const parameters,
               const std::size_t parameter_size) {
        if (object == 0 || function == 0 ||
            (parameter_size != 0 && parameters == nullptr)) {
            return false;
        }
        invoke(
            reinterpret_cast<void*>(object), reinterpret_cast<void*>(function), parameters);
        return true;
    };
}

}  // namespace ue5
ABC_NAMESPACE_END
