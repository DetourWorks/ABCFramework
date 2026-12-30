#pragma once
#include <abc/ue/symbol_resolver.hpp>
#include <abc/ue/traits.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <utility>
ABC_NAMESPACE_BEGIN
namespace ue::validation_detail {
inline bool IsReadableProtection(DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    switch (protection & 0xffU) {
    case PAGE_READONLY:
    case PAGE_READWRITE:
    case PAGE_WRITECOPY:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

inline bool IsExecutableProtection(DWORD protection) noexcept {
    if ((protection & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;
    switch (protection & 0xffU) {
    case PAGE_EXECUTE:
    case PAGE_EXECUTE_READ:
    case PAGE_EXECUTE_READWRITE:
    case PAGE_EXECUTE_WRITECOPY:
        return true;
    default:
        return false;
    }
}

inline bool Contains(std::uintptr_t base, std::size_t size, std::uintptr_t address,
                     std::size_t bytes = 1) noexcept {
    if (address < base || bytes > size)
        return false;
    return address - base <= size - bytes;
}

inline SymbolValidationResult ReadableAddress(std::uintptr_t address, const SymbolMemory &memory) {
    const auto region = memory.Query(address);
    std::uint8_t byte{};
    return region && region->state == MEM_COMMIT && IsReadableProtection(region->protection) &&
                   memory.Read(address, &byte, sizeof(byte))
               ? SymbolValidationResult{true, {}}
               : SymbolValidationResult{false, "address is not readable"};
}

inline SymbolValidationResult PointerShape(std::uintptr_t address, const SymbolMemory &memory,
                                           bool null_allowed) {
    const auto readable = ReadableAddress(address, memory);
    if (!readable.valid)
        return readable;
    std::uintptr_t pointer{};
    if (!memory.Read(address, &pointer, sizeof(pointer))) {
        return {false, "pointer storage is unreadable"};
    }
    if (pointer == 0) {
        return null_allowed ? SymbolValidationResult{true, {}}
                            : SymbolValidationResult{false, "pointer is null"};
    }
    if ((pointer & (alignof(void *) - 1U)) != 0)
        return {false, "pointer is misaligned"};
    return ReadableAddress(pointer, memory);
}

inline bool LayoutValue(const BuildProfile &profile, std::string_view key, std::uint64_t &value,
                        std::string &error) {
    const auto found = profile.layout.find(key);
    if (found == profile.layout.end() || found->second < 0) {
        error = "profile layout is missing " + std::string(key);
        return false;
    }
    value = static_cast<std::uint64_t>(found->second);
    return true;
}

inline bool AddAddress(std::uintptr_t base, std::uint64_t offset, std::uintptr_t &result) noexcept {
    if (base == 0 || offset > (std::numeric_limits<std::uintptr_t>::max)() - base) {
        return false;
    }
    result = base + static_cast<std::uintptr_t>(offset);
    return true;
}

inline constexpr std::uint64_t kMaximumSemanticLayoutOffset = 64ULL * 1024ULL * 1024ULL;
inline constexpr std::int32_t kMaximumSemanticLocalPlayers = 16;
inline constexpr std::int32_t kMaximumSemanticActors = 16384;
inline constexpr std::int32_t kMaximumSemanticActorProbe = 32;
inline constexpr std::uint64_t kMaximumUFunctionHeaderOffset = 4096;

inline bool SemanticLayoutValue(const BuildProfile &profile, std::string_view key,
                                std::uint64_t &value, std::string &error) {
    if (!LayoutValue(profile, key, value, error))
        return false;
    if (value > kMaximumSemanticLayoutOffset) {
        error = "profile layout " + std::string(key) + " exceeds the supported bound";
        return false;
    }
    return true;
}

template <typename Value>
inline bool ReadAt(const SymbolMemory &memory, std::uintptr_t base, std::uint64_t offset,
                   Value &value, std::string_view label, std::string &error) {
    std::uintptr_t address{};
    if (!AddAddress(base, offset, address) || !memory.Read(address, &value, sizeof(value))) {
        error = std::string(label) + " is unreadable";
        return false;
    }
    return true;
}

inline bool ValidatePointer(const SymbolMemory &memory, std::uintptr_t pointer,
                            std::string_view label, std::string &error) {
    if (pointer == 0) {
        error = std::string(label) + " is null";
        return false;
    }
    if ((pointer & (alignof(std::uintptr_t) - 1U)) != 0) {
        error = std::string(label) + " is misaligned";
        return false;
    }
    const auto readable = ReadableAddress(pointer, memory);
    if (!readable.valid) {
        error = std::string(label) + " is unreadable";
        return false;
    }
    return true;
}

inline bool ReadPointerAt(const SymbolMemory &memory, std::uintptr_t base, std::uint64_t offset,
                          std::uintptr_t &pointer, std::string_view label, std::string &error) {
    return ReadAt(memory, base, offset, pointer, label, error) &&
           ValidatePointer(memory, pointer, label, error);
}

inline bool FiniteVector(const std::array<double, 3> &values) noexcept {
    return std::ranges::all_of(values, [](double value) { return std::isfinite(value); });
}

inline bool FiniteVector(const std::array<float, 3> &values) noexcept {
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

inline bool RuntimeObjectInitializationPending(const std::string_view message) noexcept {
    // These results depend on game-owned objects which may finish initializing
    // after the signature and static layout have already been validated.
    return message == "world pointer is null" || message == "world game instance is null" ||
           message == "world persistent level is null" || message == "world is not initialized" ||
           message == "persistent level is not initialized" ||
           message == "object registry is not initialized" ||
           message == "local player chain is incomplete" ||
           message == "actor bounds shape is implausible" ||
           message == "game instance local players is null" || message == "level actors is null" ||
           message == "world levels is null" || message == "player scene location is not finite" ||
           message == "world level entry is null" || message.ends_with(" is unreadable");
}

inline FeatureValidationResult FeatureFailure(std::string message) {
    const bool deferred = RuntimeObjectInitializationPending(message);
    return {false, std::move(message), deferred};
}

struct UeLocalPlayerLayout {
    std::uint64_t world_game_instance{};
    std::uint64_t game_instance_local_players{};
    std::uint64_t local_player_controller{};
    std::uint64_t controller_pawn{};
    std::uint64_t actor_root_component{};
    std::uint64_t scene_component_location{};
};

struct UeLocalPlayerChain {
    std::uintptr_t world{};
    std::uintptr_t controller{};
    std::uintptr_t pawn{};
    std::uintptr_t root{};
};

inline bool ReadUeLocalPlayerLayout(const BuildProfile &profile, UeLocalPlayerLayout &layout,
                                     std::string &error) {
    return SemanticLayoutValue(profile, "world.gameInstance", layout.world_game_instance, error) &&
           SemanticLayoutValue(profile, "gameInstance.localPlayers",
                               layout.game_instance_local_players, error) &&
           SemanticLayoutValue(profile, "localPlayer.controller", layout.local_player_controller,
                               error) &&
           SemanticLayoutValue(profile, "controller.pawn", layout.controller_pawn, error) &&
           SemanticLayoutValue(profile, "actor.rootComponent", layout.actor_root_component,
                               error) &&
           SemanticLayoutValue(profile, "sceneComponent.location", layout.scene_component_location,
                               error);
}

inline bool ReadUeWorld(const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory,
                        std::uintptr_t &world, std::string &error,
                        const UeGenerationTraits &traits = kUe5Traits) {
    const ResolvedSymbol *world_symbol = snapshot.FindSymbol(traits.gworld_symbol);
    if (world_symbol == nullptr || !world_symbol->Available()) {
        error = std::string(traits.gworld_symbol) + " is unavailable";
        return false;
    }
    return ReadPointerAt(memory, world_symbol->address, 0, world, "world pointer", error);
}

inline bool ReadUeLocalPlayerChain(const BuildProfile &profile,
                                   const ProfileResolutionSnapshot &snapshot,
                                   const SymbolMemory &memory, UeLocalPlayerChain &chain,
                                   bool &complete, std::string &error,
                                   const UeGenerationTraits &traits = kUe5Traits) {
    complete = false;
    UeLocalPlayerLayout layout;
    if (!ReadUeLocalPlayerLayout(profile, layout, error) ||
        !ReadUeWorld(snapshot, memory, chain.world, error, traits)) {
        return false;
    }
    std::uintptr_t game_instance{};
    std::uintptr_t local_players{};
    std::uintptr_t players_field{};
    std::int32_t player_count{};
    std::uintptr_t local_player{};
    if (!ReadPointerAt(memory, chain.world, layout.world_game_instance, game_instance,
                       "world game instance", error) ||
        !AddAddress(game_instance, layout.game_instance_local_players, players_field) ||
        !ReadAt(memory, game_instance, layout.game_instance_local_players, local_players,
                "game instance local players", error) ||
        !ReadAt(memory, players_field, sizeof(std::uintptr_t), player_count,
                "game instance local player count", error)) {
        if (error.empty())
            error = "game instance local players address overflows";
        return false;
    }
    if (player_count < 0 || player_count > kMaximumSemanticLocalPlayers) {
        error = "game instance local player count is outside the supported bound";
        return false;
    }
    if (player_count == 0) {
        if (local_players != 0 &&
            !ValidatePointer(memory, local_players, "game instance local players", error)) {
            return false;
        }
        return true;
    }
    if (!ValidatePointer(memory, local_players, "game instance local players", error) ||
        !ReadAt(memory, local_players, 0, local_player, "local player", error)) {
        return false;
    }
    if (local_player == 0)
        return true;
    if (!ValidatePointer(memory, local_player, "local player", error) ||
        !ReadAt(memory, local_player, layout.local_player_controller, chain.controller,
                "local player controller", error)) {
        return false;
    }
    if (chain.controller == 0)
        return true;
    if (!ValidatePointer(memory, chain.controller, "local player controller", error) ||
        !ReadAt(memory, chain.controller, layout.controller_pawn, chain.pawn, "controller pawn",
                error)) {
        return false;
    }
    if (chain.pawn == 0)
        return true;
    if (!ValidatePointer(memory, chain.pawn, "controller pawn", error) ||
        !ReadAt(memory, chain.pawn, layout.actor_root_component, chain.root, "pawn root component",
                error)) {
        return false;
    }
    if (chain.root == 0)
        return true;
    if (!ValidatePointer(memory, chain.root, "pawn root component", error))
        return false;
    if (traits.vector_precision == UeVectorPrecision::Float32) {
        std::array<float, 3> position{};
        if (!ReadAt(memory, chain.root, layout.scene_component_location, position,
                    "player scene location", error)) {
            return false;
        }
        if (!FiniteVector(position)) {
            error = "player scene location is not finite";
            return false;
        }
    } else {
        std::array<double, 3> position{};
        if (!ReadAt(memory, chain.root, layout.scene_component_location, position,
                    "player scene location", error)) {
            return false;
        }
        if (!FiniteVector(position)) {
            error = "player scene location is not finite";
            return false;
        }
    }
    complete = true;
    return true;
}

// The streaming source is the vtable entry the world streams around. A wrong offset
// cannot be told apart from a valid one by its value alone, so the chain is walked and
// the slot is required to hold a real pointer.

} // namespace ue::validation_detail
ABC_NAMESPACE_END
