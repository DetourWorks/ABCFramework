#include <abc/ue5/symbol_resolver.hpp>
#include <abc/ue5/profile_validation.hpp>
#include <abc/hook_manager.hpp>
#include <abc/artifact_crypto.hpp>
#include <abc/signature_updater.hpp>
#include <abc/pattern.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace ue5 {
namespace {

// Learned recipes are keyed by the declaration they were learned for. Hashing the whole
// profile meant that editing a single layout value threw away every symbol's recipe and
// silently dropped the resolver back to plain pattern matching; hashing the declaration
// itself keeps the knowledge across layout and feature edits while still refusing to
// reuse a recipe after the pattern or its resolve rule changed.
std::string SymbolDeclarationContract(const ProfileSymbol &symbol) {
    std::string text;
    text.reserve(symbol.pattern.size() + symbol.section.size() + 96);
    text += symbol.section;
    text.push_back('\n');
    text += symbol.pattern;
    text.push_back('\n');
    text += std::to_string(static_cast<int>(symbol.resolve.kind));
    text.push_back(':');
    text += std::to_string(symbol.resolve.offset);
    text.push_back(':');
    text += std::to_string(symbol.resolve.instruction_size);
    text.push_back(':');
    text += std::to_string(symbol.resolve.addend);
    text.push_back('\n');
    for (const auto &validator : symbol.validators) {
        text += validator;
        text.push_back(',');
    }
    const auto digest = Sha256Hex(std::as_bytes(std::span(text)));
    return "symbol:" + digest.substr(0, 32);
}

using namespace validation_detail;
SymbolValidationResult ValidateObjectRegistry(const BuildProfile &, std::uintptr_t,
                                              const SymbolMemory &);

FeatureValidationResult ValidateUe5StreamingSource(const BuildProfile &profile,
                                                   const ProfileResolutionSnapshot &snapshot,
                                                   const SymbolMemory &memory) {
    Ue5LocalPlayerChain chain;
    bool complete{};
    std::string error;
    if (!ReadUe5LocalPlayerChain(profile, snapshot, memory, chain, complete, error)) {
        return FeatureFailure(std::move(error));
    }
    if (chain.controller == 0) {
        return FeatureFailure("local player controller is unavailable");
    }
    std::uint64_t offset{};
    if (!SemanticLayoutValue(profile, "controller.streamingSourceVtableOffset", offset, error)) {
        return FeatureFailure(std::move(error));
    }
    if (offset == 0 || offset % sizeof(std::uintptr_t) != 0 || offset > 0x4000) {
        return FeatureFailure("controller streaming source offset is out of range");
    }
    std::uintptr_t vtable{};
    if (!ReadAt(memory, chain.controller, 0, vtable, "controller vtable", error)) {
        return FeatureFailure(std::move(error));
    }
    if (vtable == 0)
        return FeatureFailure("controller vtable is null");
    std::uintptr_t streaming_source{};
    if (!ReadAt(memory, vtable, offset, streaming_source, "controller streaming source", error)) {
        return FeatureFailure(std::move(error));
    }
    if (streaming_source == 0) {
        return FeatureFailure("controller streaming source is null");
    }
    return FeatureValidationResult{true, {}};
}

FeatureValidationResult ValidateUe5NamesLayout(const BuildProfile &profile,
                                               const ProfileResolutionSnapshot &snapshot,
                                               const SymbolMemory &memory) {
    std::uint64_t blocks_offset{}, block_bits{}, entry_stride{}, length_shift{};
    std::string error;
    if (!SemanticLayoutValue(profile, "names.blocksOffset", blocks_offset, error) ||
        !SemanticLayoutValue(profile, "names.blockBits", block_bits, error) ||
        !SemanticLayoutValue(profile, "names.entryStride", entry_stride, error) ||
        !SemanticLayoutValue(profile, "names.headerLengthShift", length_shift, error)) {
        return {false, std::move(error)};
    }
    if (block_bits == 0 || block_bits >= 31 || entry_stride < sizeof(std::uint16_t) ||
        entry_stride % alignof(std::uint16_t) != 0 || length_shift == 0 || length_shift >= 16) {
        return {false, "name pool layout is outside the supported bound"};
    }
    const auto *const names = snapshot.FindSymbol("ue5.FNamePool");
    if (names == nullptr || !names->Available()) {
        return {false, "ue5.FNamePool is unavailable"};
    }
    std::uintptr_t first_block{};
    if (!ReadAt(memory, names->address, blocks_offset, first_block, "name pool first block",
                error)) {
        return {false, std::move(error)};
    }
    if (first_block == 0)
        return {false, "name pool is not initialized", true};

    // FName's zero entry is the engine's narrow "None" sentinel. Readability
    // alone accepts an unrelated zero-filled global as a working name pool.
    std::uint16_t header{};
    constexpr std::array<char, 4> kNone{'N', 'o', 'n', 'e'};
    std::array<char, kNone.size()> text{};
    if (!ReadAt(memory, first_block, 0, header, "name pool sentinel header", error) ||
        !ReadAt(memory, first_block, sizeof(header), text, "name pool sentinel text", error)) {
        return {false, std::move(error)};
    }
    if ((header & 1U) != 0 || (header >> length_shift) != kNone.size() || text != kNone) {
        return {false, "name pool zero entry is not None"};
    }
    return {true, {}};
}

FeatureValidationResult ValidateUe5ActorsReflection(const BuildProfile &profile,
                                                    const ProfileResolutionSnapshot &snapshot,
                                                    const SymbolMemory &memory) {
    constexpr std::array<std::string_view, 9> kRequiredLayout{
        "world.persistentLevel", "level.actors",      "object.class",
        "object.nameOffset",     "object.outer",      "names.blocksOffset",
        "names.blockBits",       "names.entryStride", "names.headerLengthShift",
    };
    std::string error;
    for (const std::string_view key : kRequiredLayout) {
        std::uint64_t value{};
        if (!SemanticLayoutValue(profile, key, value, error)) {
            return {false, std::move(error)};
        }
    }

    const auto *const world_symbol = snapshot.FindSymbol("ue5.GWorld");
    if (world_symbol == nullptr || !world_symbol->Available()) {
        return {false, "ue5.GWorld is unavailable"};
    }

    std::uintptr_t world{};
    if (!memory.Read(world_symbol->address, &world, sizeof(world))) {
        return {false, "world pointer storage is unreadable"};
    }
    // The proxy can initialize before UE has constructed a world. Keep the
    // optional feature unavailable until the game-thread revalidation runs.
    if (world == 0)
        return FeatureFailure("world is not initialized");
    if (!ValidatePointer(memory, world, "world pointer", error)) {
        return FeatureFailure(std::move(error));
    }

    std::uint64_t persistent_level_offset{};
    std::uint64_t actors_offset{};
    std::uint64_t class_offset{};
    std::uint64_t name_offset{};
    std::uint64_t outer_offset{};
    if (!SemanticLayoutValue(profile, "world.persistentLevel", persistent_level_offset, error) ||
        !SemanticLayoutValue(profile, "level.actors", actors_offset, error) ||
        !SemanticLayoutValue(profile, "object.class", class_offset, error) ||
        !SemanticLayoutValue(profile, "object.nameOffset", name_offset, error) ||
        !SemanticLayoutValue(profile, "object.outer", outer_offset, error)) {
        return FeatureFailure(std::move(error));
    }

    std::uintptr_t level{};
    if (!ReadAt(memory, world, persistent_level_offset, level, "world persistent level", error)) {
        return FeatureFailure(std::move(error));
    }
    if (level == 0)
        return FeatureFailure("persistent level is not initialized");
    if (!ValidatePointer(memory, level, "world persistent level", error)) {
        return FeatureFailure(std::move(error));
    }

    struct ActorArrayHeader final {
        std::uintptr_t data{};
        std::int32_t count{};
        std::int32_t capacity{};
    } actors;
    if (!ReadAt(memory, level, actors_offset, actors, "level actor array", error)) {
        return FeatureFailure(std::move(error));
    }
    if (actors.count < 0 || actors.count > kMaximumSemanticActors ||
        actors.capacity < actors.count) {
        return FeatureFailure("level actor array is outside the supported bound");
    }
    if (actors.data == 0) {
        if (actors.count != 0)
            return FeatureFailure("level actor array data is null");
        return {true, {}};
    }
    if (!ValidatePointer(memory, actors.data, "level actor array data", error)) {
        return FeatureFailure(std::move(error));
    }

    const auto probe_count = (std::min)(actors.count, kMaximumSemanticActorProbe);
    for (std::int32_t index{}; index < probe_count; ++index) {
        std::uintptr_t actor{};
        if (!ReadAt(memory, actors.data, static_cast<std::uint64_t>(index) * sizeof(std::uintptr_t),
                    actor, "actor array slot", error)) {
            return FeatureFailure(std::move(error));
        }
        if (actor == 0)
            continue;
        if (!ValidatePointer(memory, actor, "actor", error))
            return FeatureFailure(std::move(error));

        std::uintptr_t class_object{};
        std::uintptr_t outer{};
        std::uint32_t name{};
        if (!ReadAt(memory, actor, class_offset, class_object, "actor class", error) ||
            !ReadAt(memory, actor, name_offset, name, "actor name", error) ||
            !ReadAt(memory, actor, outer_offset, outer, "actor outer", error)) {
            return FeatureFailure(std::move(error));
        }
        if (!ValidatePointer(memory, class_object, "actor class", error)) {
            return FeatureFailure(std::move(error));
        }
        if (outer != 0 && !ValidatePointer(memory, outer, "actor outer", error)) {
            return FeatureFailure(std::move(error));
        }
        static_cast<void>(name);
        break;
    }
    return {true, {}};
}

FeatureValidationResult ValidateUe5FunctionsReflection(const BuildProfile &profile,
                                                       const ProfileResolutionSnapshot &snapshot,
                                                       const SymbolMemory &memory) {
    constexpr std::array<std::string_view, 20> kRequiredLayout{
        "object.class",
        "object.nameOffset",
        "object.outer",
        "ufunction.numParms",
        "ufunction.parmsSize",
        "ufunction.returnValueOffset",
        "names.blocksOffset",
        "names.blockBits",
        "names.entryStride",
        "names.headerLengthShift",
        "objects.itemsOffset",
        "objects.maxCountOffset",
        "objects.countOffset",
        "objects.maxChunksOffset",
        "objects.numChunksOffset",
        "objects.chunkCountSize",
        "objects.chunkSize",
        "objects.itemStride",
        "objects.objectOffset",
        "objects.serialOffset",
    };
    std::string error;
    for (const std::string_view key : kRequiredLayout) {
        std::uint64_t value{};
        if (!SemanticLayoutValue(profile, key, value, error)) {
            return {false, std::move(error)};
        }
    }

    for (const std::string_view key :
         {"ufunction.numParms", "ufunction.parmsSize", "ufunction.returnValueOffset"}) {
        std::uint64_t value{};
        if (!SemanticLayoutValue(profile, key, value, error)) {
            return {false, std::move(error)};
        }
        if (value > kMaximumUFunctionHeaderOffset) {
            return {false, "UFunction layout offset exceeds the supported bound"};
        }
    }

    const auto *const objects = snapshot.FindSymbol("ue5.GObjects");
    if (objects == nullptr || !objects->Available()) {
        return {false, "ue5.GObjects is unavailable"};
    }
    const auto registry = ValidateObjectRegistry(profile, objects->address, memory);
    if (!registry.valid) {
        return {false, "object registry validation failed: " + registry.message};
    }

    std::uint64_t items_offset{};
    std::uint64_t count_offset{};
    std::uint64_t max_count_offset{};
    std::uint64_t max_chunks_offset{};
    std::uint64_t num_chunks_offset{};
    std::uint64_t chunk_count_size{};
    if (!SemanticLayoutValue(profile, "objects.itemsOffset", items_offset, error) ||
        !SemanticLayoutValue(profile, "objects.countOffset", count_offset, error) ||
        !SemanticLayoutValue(profile, "objects.maxCountOffset", max_count_offset, error) ||
        !SemanticLayoutValue(profile, "objects.maxChunksOffset", max_chunks_offset, error) ||
        !SemanticLayoutValue(profile, "objects.numChunksOffset", num_chunks_offset, error) ||
        !SemanticLayoutValue(profile, "objects.chunkCountSize", chunk_count_size, error)) {
        return {false, std::move(error)};
    }
    std::uintptr_t items{};
    std::uint32_t count{};
    std::uint32_t max_count{};
    std::uint32_t max_chunks{};
    std::uint32_t num_chunks{};
    if (!ReadAt(memory, objects->address, items_offset, items, "objects.items", error) ||
        !ReadAt(memory, objects->address, count_offset, count, "objects.count", error) ||
        !ReadAt(memory, objects->address, max_count_offset, max_count, "objects.maxCount", error)) {
        return {false, std::move(error)};
    }
    if (chunk_count_size == sizeof(std::uint16_t)) {
        std::uint16_t packed_max_chunks{};
        std::uint16_t packed_num_chunks{};
        if (!ReadAt(memory, objects->address, max_chunks_offset, packed_max_chunks,
                    "objects.maxChunks", error) ||
            !ReadAt(memory, objects->address, num_chunks_offset, packed_num_chunks,
                    "objects.numChunks", error)) {
            return {false, std::move(error)};
        }
        max_chunks = packed_max_chunks;
        num_chunks = packed_num_chunks;
    } else if (chunk_count_size == sizeof(std::uint32_t)) {
        if (!ReadAt(memory, objects->address, max_chunks_offset, max_chunks, "objects.maxChunks",
                    error) ||
            !ReadAt(memory, objects->address, num_chunks_offset, num_chunks, "objects.numChunks",
                    error)) {
            return {false, std::move(error)};
        }
    } else {
        return {false, "objects.chunkCountSize must be 2 or 4"};
    }
    if (items == 0 && count == 0 && max_count == 0 && max_chunks == 0 && num_chunks == 0) {
        return {false, "object registry is not initialized"};
    }
    return {true, {}};
}

FeatureValidationResult ValidateUe5AhudReflection(const BuildProfile &profile,
                                                  const ProfileResolutionSnapshot &,
                                                  const SymbolMemory &) {
    constexpr std::array<std::string_view, 13> kRequiredLayout{
        "ustruct.propertyLink",
        "ffield.class",
        "ffield.name",
        "ffieldClass.name",
        "fproperty.arrayDim",
        "fproperty.elementSize",
        "fproperty.offsetInternal",
        "fproperty.propertyLinkNext",
        "fstructProperty.struct",
        "fboolProperty.fieldSize",
        "fboolProperty.byteOffset",
        "fboolProperty.byteMask",
        "fboolProperty.fieldMask",
    };
    std::string error;
    for (const std::string_view key : kRequiredLayout) {
        std::uint64_t value{};
        if (!SemanticLayoutValue(profile, key, value, error)) {
            return {false, std::move(error)};
        }
        if (value > kMaximumUFunctionHeaderOffset) {
            return {false, "AHUD reflection layout offset exceeds the supported bound"};
        }
    }
    return {true, {}};
}

SymbolValidationResult ValidateObjectRegistry(const BuildProfile &profile, std::uintptr_t address,
                                              const SymbolMemory &memory) {
    std::uint64_t items_offset{};
    std::uint64_t count_offset{};
    std::uint64_t max_count_offset{};
    std::uint64_t max_chunks_offset{};
    std::uint64_t num_chunks_offset{};
    std::uint64_t chunk_count_size{sizeof(std::uint32_t)};
    std::uint64_t chunk_size{};
    std::uint64_t item_stride{};
    std::uint64_t object_offset{};
    std::uint64_t serial_offset{};
    std::string error;
    const std::array<std::pair<std::string_view, std::uint64_t *>, 9> layout_values{{
        {"objects.itemsOffset", &items_offset},
        {"objects.countOffset", &count_offset},
        {"objects.maxCountOffset", &max_count_offset},
        {"objects.maxChunksOffset", &max_chunks_offset},
        {"objects.numChunksOffset", &num_chunks_offset},
        {"objects.chunkSize", &chunk_size},
        {"objects.itemStride", &item_stride},
        {"objects.objectOffset", &object_offset},
        {"objects.serialOffset", &serial_offset},
    }};
    for (const auto [key, output] : layout_values) {
        if (!LayoutValue(profile, key, *output, error))
            return {false, std::move(error)};
    }
    if (const auto found = profile.layout.find("objects.chunkCountSize");
        found != profile.layout.end()) {
        if (found->second < 0) {
            return {false, "objects.chunkCountSize is negative"};
        }
        chunk_count_size = static_cast<std::uint64_t>(found->second);
    }

    constexpr std::uint64_t kMaximumHeaderOffset = 4096;
    constexpr std::uint64_t kMaximumObjects = 16ULL * 1024ULL * 1024ULL;
    constexpr std::uint64_t kMaximumChunks = 4096;
    if (items_offset > kMaximumHeaderOffset || count_offset > kMaximumHeaderOffset ||
        max_count_offset > kMaximumHeaderOffset || max_chunks_offset > kMaximumHeaderOffset ||
        num_chunks_offset > kMaximumHeaderOffset) {
        return {false, "object registry header offset exceeds the supported bound"};
    }
    if (chunk_size == 0 || chunk_size > kMaximumObjects) {
        return {false, "objects.chunkSize is outside the supported bound"};
    }
    if ((chunk_size & (chunk_size - 1U)) != 0) {
        return {false, "objects.chunkSize is not a power of two"};
    }
    if (item_stride < sizeof(std::uintptr_t) || item_stride > 4096) {
        return {false, "objects.itemStride is outside the supported bound"};
    }
    if (chunk_count_size != sizeof(std::uint16_t) && chunk_count_size != sizeof(std::uint32_t)) {
        return {false, "objects.chunkCountSize must be 2 or 4"};
    }
    if (object_offset > item_stride - sizeof(std::uintptr_t)) {
        return {false, "objects.objectOffset exceeds the item stride"};
    }
    if (serial_offset > item_stride - sizeof(std::uint32_t)) {
        return {false, "objects.serialOffset exceeds the item stride"};
    }

    const auto read_header = [&](std::uint64_t offset, auto &value, std::string_view label) {
        std::uintptr_t field{};
        if (!AddAddress(address, offset, field) || !memory.Read(field, &value, sizeof(value))) {
            error = std::string(label) + " is unreadable";
            return false;
        }
        return true;
    };
    std::uintptr_t items{};
    std::uint32_t count{};
    std::uint32_t max_count{};
    std::uint32_t max_chunks{};
    std::uint32_t num_chunks{};
    const auto read_chunk_count = [&](std::uint64_t offset, std::uint32_t &value,
                                      std::string_view label) {
        if (chunk_count_size == sizeof(std::uint16_t)) {
            std::uint16_t packed{};
            if (!read_header(offset, packed, label))
                return false;
            value = packed;
            return true;
        }
        return read_header(offset, value, label);
    };
    if (!read_header(items_offset, items, "objects.items") ||
        !read_header(count_offset, count, "objects.count") ||
        !read_header(max_count_offset, max_count, "objects.maxCount") ||
        !read_chunk_count(max_chunks_offset, max_chunks, "objects.maxChunks") ||
        !read_chunk_count(num_chunks_offset, num_chunks, "objects.numChunks")) {
        return {false, std::move(error)};
    }
    // FObjectArray is zero-initialized before the engine starts publishing
    // objects. The symbol remains valid; the optional reflection feature
    // reports itself unavailable until a later game-thread revalidation.
    if (items == 0 && count == 0 && max_count == 0 && max_chunks == 0 && num_chunks == 0) {
        return {true, {}};
    }
    if (items == 0 || (items & (alignof(std::uintptr_t) - 1U)) != 0) {
        return {false, "objects.items is null or misaligned"};
    }
    if (max_count == 0 || max_count > kMaximumObjects) {
        return {false, "objects.maxCount is outside the supported bound"};
    }
    if (count > max_count)
        return {false, "objects.count exceeds objects.maxCount"};
    if (max_chunks == 0 || max_chunks > kMaximumChunks) {
        return {false, "objects.maxChunks is outside the supported bound"};
    }
    if (num_chunks > max_chunks) {
        return {false, "objects.numChunks exceeds objects.maxChunks"};
    }
    if (chunk_size > (std::numeric_limits<std::uint64_t>::max)() / max_chunks ||
        max_count > chunk_size * max_chunks) {
        return {false, "objects.maxCount exceeds chunk capacity"};
    }
    const std::uint64_t required_chunks =
        (static_cast<std::uint64_t>(count) + chunk_size - 1U) / chunk_size;
    if (required_chunks > num_chunks) {
        return {false, "objects.count requires more chunks than objects.numChunks"};
    }
    if (count == 0)
        return {true, {}};

    const auto read_chunk = [&](std::uint64_t page, std::string_view label, std::uintptr_t &chunk) {
        if (page > (std::numeric_limits<std::uint64_t>::max)() / sizeof(std::uintptr_t)) {
            error = std::string(label) + " page-table offset overflows";
            return false;
        }
        std::uintptr_t entry{};
        if (!AddAddress(items, page * sizeof(std::uintptr_t), entry) ||
            !memory.Read(entry, &chunk, sizeof(chunk))) {
            error = std::string(label) + " chunk pointer is unreadable";
            return false;
        }
        if (chunk == 0 || (chunk & (alignof(std::uintptr_t) - 1U)) != 0) {
            error = std::string(label) + " chunk pointer is null or misaligned";
            return false;
        }
        return true;
    };
    std::uintptr_t first_chunk{};
    std::uintptr_t last_chunk{};
    if (!read_chunk(0, "first", first_chunk) ||
        !read_chunk(required_chunks - 1U, "last", last_chunk)) {
        return {false, std::move(error)};
    }

    const auto read_slot = [&](std::uintptr_t chunk, std::uint64_t slot, std::string_view label) {
        if (slot >= chunk_size ||
            slot > (std::numeric_limits<std::uint64_t>::max)() / item_stride) {
            error = std::string(label) + " slot offset exceeds its chunk";
            return false;
        }
        std::uintptr_t item{};
        if (!AddAddress(chunk, slot * item_stride, item)) {
            error = std::string(label) + " item address overflows";
            return false;
        }
        std::uintptr_t object_field{};
        std::uintptr_t serial_field{};
        std::uintptr_t item_end{};
        std::uintptr_t object{};
        std::uint32_t serial{};
        std::uint8_t tail{};
        if (!AddAddress(item, object_offset, object_field) ||
            !AddAddress(item, serial_offset, serial_field) ||
            !AddAddress(item, item_stride - 1U, item_end) ||
            !memory.Read(object_field, &object, sizeof(object)) ||
            !memory.Read(serial_field, &serial, sizeof(serial)) ||
            !memory.Read(item_end, &tail, sizeof(tail))) {
            error = std::string(label) + " object item is unreadable";
            return false;
        }
        return true;
    };
    if (!read_slot(first_chunk, 0, "first") ||
        !read_slot(last_chunk, (count - 1U) % chunk_size, "last")) {
        return {false, std::move(error)};
    }
    return {true, {}};
}

std::optional<std::uintptr_t> ResolveAddress(const ProfileSymbol &symbol,
                                             std::uintptr_t instruction,
                                             const SymbolMemory &memory) {
    if (symbol.resolve.kind == ProfileResolveKind::Direct) {
        const auto value = static_cast<std::intptr_t>(instruction) + symbol.resolve.addend;
        if (value < 0)
            return std::nullopt;
        return static_cast<std::uintptr_t>(value);
    }
    if (symbol.resolve.instruction_size == 0 || symbol.resolve.offset > 64) {
        return std::nullopt;
    }
    std::int32_t displacement{};
    if (!memory.Read(instruction + symbol.resolve.offset, &displacement, sizeof(displacement))) {
        return std::nullopt;
    }
    const auto base = static_cast<std::intptr_t>(instruction) +
                      static_cast<std::intptr_t>(symbol.resolve.instruction_size);
    const auto target = base + displacement + symbol.resolve.addend;
    return target < 0 ? std::nullopt
                      : std::optional<std::uintptr_t>(static_cast<std::uintptr_t>(target));
}

SymbolValidationResult ValidateAll(const BuildProfile &profile, const ProfileSymbol &symbol,
                                   const abc::mem::ModuleInfo &module, std::uintptr_t address,
                                   const SymbolMemory &memory,
                                   const SymbolValidatorRegistry &validators,
                                   std::vector<std::string> *diagnostics) {
    for (const auto &validator : symbol.validators) {
        auto result = validators.Validate(validator, profile, symbol, module, address, memory);
        if (!result.valid) {
            if (diagnostics != nullptr) {
                diagnostics->push_back(validator + ": " + result.message);
            }
            return result;
        }
    }
    return {true, {}};
}

bool FeatureResolutionsEqual(const std::map<std::string, FeatureResolution, std::less<>> &left,
                             const std::map<std::string, FeatureResolution, std::less<>> &right) {
    if (left.size() != right.size())
        return false;
    for (const auto &[id, expected] : left) {
        const auto actual = right.find(id);
        if (actual == right.end() || expected.id != actual->second.id ||
            expected.available != actual->second.available ||
            expected.deferred_validation != actual->second.deferred_validation ||
            expected.missing_symbols != actual->second.missing_symbols ||
            expected.unavailable_dependencies != actual->second.unavailable_dependencies ||
            expected.validation_diagnostics != actual->second.validation_diagnostics) {
            return false;
        }
    }
    return true;
}

void ResolveFeatures(const BuildProfile &profile, ProfileResolutionSnapshot &snapshot,
                     const SymbolMemory &memory,
                     const FeatureLayoutValidatorRegistry &layout_validators,
                     const bool preserve_available = false) {
    enum class VisitState : std::uint8_t {
        Unvisited,
        Visiting,
        Completed
    };

    decltype(snapshot.features) previous_features;
    if (preserve_available)
        previous_features.swap(snapshot.features);
    else
        snapshot.features.clear();
    std::map<std::string, VisitState, std::less<>> visits;
    std::function<void(const std::string &)> resolve_feature;
    resolve_feature = [&](const std::string &id) {
        const auto definition = profile.features.find(id);
        if (definition == profile.features.end())
            return;
        const VisitState visit = visits[id];
        if (visit == VisitState::Completed)
            return;
        if (visit == VisitState::Visiting)
            return;

        visits[id] = VisitState::Visiting;
        if (const auto previous = previous_features.find(id);
            previous != previous_features.end() && previous->second.available) {
            // A validated capability is stable for this immutable Profile. A later
            // world transition may temporarily remove its game-owned objects.
            snapshot.features.emplace(id, previous->second);
            visits[id] = VisitState::Completed;
            return;
        }
        FeatureResolution feature;
        feature.id = id;
        bool validator_failed{};
        bool every_failed_validator_deferred = true;
        for (const auto &requirement : definition->second) {
            const auto found = snapshot.symbols.find(requirement);
            if (found == snapshot.symbols.end() || !found->second.Available()) {
                feature.missing_symbols.push_back(requirement);
            }
        }

        if (const auto dependencies = profile.feature_dependencies.find(id);
            dependencies != profile.feature_dependencies.end()) {
            for (const auto &dependency : dependencies->second) {
                if (!profile.features.contains(dependency)) {
                    feature.unavailable_dependencies.push_back(dependency);
                    feature.validation_diagnostics.push_back("unknown feature dependency " +
                                                             dependency);
                    continue;
                }
                if (visits[dependency] == VisitState::Visiting) {
                    feature.unavailable_dependencies.push_back(dependency);
                    feature.validation_diagnostics.push_back("feature dependency cycle through " +
                                                             dependency);
                    continue;
                }
                resolve_feature(dependency);
                const auto resolved = snapshot.features.find(dependency);
                if (resolved == snapshot.features.end() || !resolved->second.available) {
                    feature.unavailable_dependencies.push_back(dependency);
                }
            }
        }

        if (feature.missing_symbols.empty() && feature.unavailable_dependencies.empty()) {
            if (const auto validators = profile.feature_layout_validators.find(id);
                validators != profile.feature_layout_validators.end()) {
                for (const auto &validator : validators->second) {
                    const auto result =
                        layout_validators.Validate(validator, profile, id, snapshot, memory);
                    if (!result.valid) {
                        validator_failed = true;
                        every_failed_validator_deferred =
                            every_failed_validator_deferred && result.deferred;
                        feature.validation_diagnostics.push_back(validator + ": " + result.message);
                    }
                }
            }
        }
        feature.available = feature.missing_symbols.empty() &&
                            feature.unavailable_dependencies.empty() &&
                            feature.validation_diagnostics.empty();
        feature.deferred_validation = !feature.available && feature.missing_symbols.empty() &&
                                      feature.unavailable_dependencies.empty() &&
                                      validator_failed && every_failed_validator_deferred;
        snapshot.features.insert_or_assign(id, std::move(feature));
        visits[id] = VisitState::Completed;
    };

    bool has_required_feature{};
    bool every_required_feature = true;
    for (const auto &[id, unused] : profile.features) {
        static_cast<void>(unused);
        resolve_feature(id);
    }
    for (const auto &[id, feature] : snapshot.features) {
        if (!profile.optional_features.contains(id)) {
            has_required_feature = true;
            every_required_feature = every_required_feature && feature.available;
        }
    }
    snapshot.state = has_required_feature && every_required_feature
                         ? ProfileResolutionState::Ready
                         : ProfileResolutionState::Degraded;
}

} // namespace

bool SelectProfileLayout(BuildProfile &profile, const SymbolMemory &memory, std::string &error) {
    error.clear();
    if (profile.layout_candidates.empty())
        return true;

    std::map<std::wstring, std::optional<abc::mem::ModuleInfo>, std::less<>> modules;
    struct BatchGroup {
        abc::mem::ModuleInfo module;
        std::string section;
        std::vector<std::size_t> candidate_indices;
        std::vector<std::string_view> patterns;
    };
    std::map<std::pair<std::uintptr_t, std::string>, std::size_t> group_index;
    std::vector<BatchGroup> groups;
    for (std::size_t i = 0; i < profile.layout_candidates.size(); ++i) {
        const auto &candidate = profile.layout_candidates[i];
        auto [it, inserted] = modules.try_emplace(candidate.module);
        if (inserted)
            it->second = memory.FindModule(candidate.module);
        if (!it->second)
            continue;
        const auto key = std::make_pair(it->second->base, candidate.section);
        auto [git, ginserted] = group_index.try_emplace(key, groups.size());
        if (ginserted) {
            groups.push_back(BatchGroup{*it->second, candidate.section, {}, {}});
        }
        auto &group = groups[git->second];
        group.candidate_indices.push_back(i);
        group.patterns.push_back(candidate.pattern);
    }

    std::vector<std::vector<std::uintptr_t>> all_matches(profile.layout_candidates.size());
    for (const auto &group : groups) {
        const auto batch_results =
            group.patterns.size() > 1
                ? memory.ScanBatch(group.module, group.section, group.patterns, 2)
                : std::vector<std::vector<std::uintptr_t>>{
                      memory.Scan(group.module, group.section, group.patterns.front(), 2)};
        for (std::size_t j = 0; j < group.candidate_indices.size() && j < batch_results.size();
             ++j) {
            all_matches[group.candidate_indices[j]] = batch_results[j];
        }
    }

    const ProfileLayoutCandidate *selected{};
    for (std::size_t i = 0; i < profile.layout_candidates.size(); ++i) {
        const auto &candidate = profile.layout_candidates[i];
        const auto &matches = all_matches[i];
        if (matches.size() > 1) {
            error = "layout signature is ambiguous";
            return false;
        }
        if (matches.empty() || candidate.entry.empty())
            continue;
        std::vector<std::uint8_t> actual(candidate.entry.size());
        if (!memory.Read(matches.front(), actual.data(), actual.size()) ||
            actual != candidate.entry)
            continue;
        if (selected != nullptr) {
            error = "multiple layout candidates matched";
            return false;
        }
        selected = &candidate;
    }
    if (selected == nullptr) {
        error = "no layout candidate passed signature and entry validation";
        return false;
    }
    for (const auto &[name, pattern] : selected->symbol_patterns) {
        if (!profile.symbols.contains(name)) {
            error = "layout candidate references undeclared symbol " + name;
            return false;
        }
    }
    for (const auto &[key, value] : selected->values)
        profile.layout.insert_or_assign(key, value);
    for (const auto &[name, pattern] : selected->symbol_patterns)
        profile.symbols.at(name).pattern = pattern;
    return true;
}

LiveSymbolMemory::LiveSymbolMemory(CoreMemoryServices services, std::shared_ptr<HookManager> hooks)
    : services_(NormalizeCoreMemoryServices(std::move(services))), hooks_(std::move(hooks)) {}

std::optional<abc::mem::ModuleInfo> LiveSymbolMemory::FindModule(std::wstring_view name) const {
    return services_.memory->FindModule(name);
}

std::vector<abc::mem::SectionInfo> LiveSymbolMemory::Sections(
    const abc::mem::ModuleInfo &module) const {
    return services_.memory->EnumerateSections(module);
}

namespace {
void MergeOriginalSymbolMatches(const CoreMemoryServices &services, HookManager &hooks,
                                const abc::mem::SectionInfo &section,
                                const abc::mem::Pattern &pattern, std::string_view text,
                                std::vector<std::uintptr_t> &matches, std::size_t limit) {
    if (!limit) {
        matches.clear();
        return;
    }
    std::vector<std::uint8_t> pristine(pattern.Size());
    std::size_t raw_limit = limit;
    for (;;) {
        const auto raw_count = matches.size();
        std::erase_if(matches, [&](const auto address) {
            return !hooks.ReadOriginalBytes(address, pristine.data(), pristine.size()) ||
                   pattern.FindAll(pristine, 1).empty();
        });
        if (raw_count < raw_limit || matches.size() >= limit)
            break;
        raw_limit += raw_count - matches.size();
        matches = services.patterns->ScanSection(section, pattern, raw_limit);
    }
    auto restored = hooks.FindMatchingHookedAnchors(section.base, section.virtual_size, text);
    matches.insert(matches.end(), restored.begin(), restored.end());
    std::ranges::sort(matches);
    matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
    if (matches.size() > limit)
        matches.resize(limit);
}
} // namespace

std::vector<std::uintptr_t> LiveSymbolMemory::Scan(const abc::mem::ModuleInfo &module,
                                                   std::string_view section,
                                                   std::string_view pattern,
                                                   std::size_t limit) const {
    const auto parsed = services_.patterns->Parse(pattern);
    auto matches = services_.patterns->ScanSection(module, section, parsed, limit);
    if (hooks_) {
        for (const auto &candidate : Sections(module)) {
            if (candidate.name == section)
                MergeOriginalSymbolMatches(services_, *hooks_, candidate, parsed, pattern, matches,
                                           limit);
        }
    }
    return matches;
}

std::vector<std::vector<std::uintptr_t>> LiveSymbolMemory::ScanBatch(
    const abc::mem::ModuleInfo &module, std::string_view section,
    std::span<const std::string_view> patterns, std::size_t limit) const {
    std::vector<std::vector<std::uintptr_t>> results(patterns.size());
    if (patterns.empty() || limit == 0)
        return results;
    const auto sections = services_.memory->EnumerateSections(module);
    const auto found = std::ranges::find_if(
        sections, [&](const auto &candidate) { return candidate.name == section; });
    if (found == sections.end() || found->virtual_size == 0)
        return results;
    std::vector<abc::mem::Pattern> parsed;
    parsed.reserve(patterns.size());
    for (const auto text : patterns)
        parsed.push_back(services_.patterns->Parse(text));
    results = services_.patterns->ScanSectionBatch(*found, parsed, limit);
    if (hooks_) {
        for (std::size_t index = 0; index < patterns.size(); ++index)
            MergeOriginalSymbolMatches(services_, *hooks_, *found, parsed[index], patterns[index],
                                       results[index], limit);
    }
    return results;
}

bool LiveSymbolMemory::Read(std::uintptr_t address, void *destination, std::size_t size) const {
    return hooks_ ? hooks_->ReadOriginalBytes(address, destination, size)
                  : services_.memory->ReadMemoryInto(address, destination, size);
}

bool LiveSymbolMemory::Write(std::uintptr_t address, const void *source, std::size_t size) const {
    return services_.memory->WriteMemory(address, source, size);
}

std::optional<SymbolMemoryRegion> LiveSymbolMemory::Query(std::uintptr_t address) const {
    MEMORY_BASIC_INFORMATION information{};
    if (VirtualQuery(reinterpret_cast<const void *>(address), &information, sizeof(information)) ==
        0) {
        return std::nullopt;
    }
    return SymbolMemoryRegion{
        reinterpret_cast<std::uintptr_t>(information.BaseAddress),
        information.RegionSize,
        information.State,
        information.Protect,
        information.Type,
    };
}

SymbolValidatorRegistry::SymbolValidatorRegistry() {
    Register("address-in-module", [](const BuildProfile &, const ProfileSymbol &,
                                     const abc::mem::ModuleInfo &module, std::uintptr_t address,
                                     const SymbolMemory &) {
        return Contains(module.base, module.size, address)
                   ? SymbolValidationResult{true, {}}
                   : SymbolValidationResult{false, "address is outside the declared module"};
    });
    Register("readable",
             [](const BuildProfile &, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address,
                const SymbolMemory &memory) { return ReadableAddress(address, memory); });
    Register("readable-pointer",
             [](const BuildProfile &, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address,
                const SymbolMemory &memory) { return PointerShape(address, memory, false); });
    Register("nullable-readable-pointer",
             [](const BuildProfile &, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address,
                const SymbolMemory &memory) { return PointerShape(address, memory, true); });
    Register("executable", [](const BuildProfile &, const ProfileSymbol &,
                              const abc::mem::ModuleInfo &, std::uintptr_t address,
                              const SymbolMemory &memory) {
        const auto region = memory.Query(address);
        return region && region->state == MEM_COMMIT && IsExecutableProtection(region->protection)
                   ? SymbolValidationResult{true, {}}
                   : SymbolValidationResult{false, "address is not executable"};
    });
    Register("function-prologue-v1", [](const BuildProfile &, const ProfileSymbol &,
                                        const abc::mem::ModuleInfo &, std::uintptr_t address,
                                        const SymbolMemory &memory) {
        const auto region = memory.Query(address);
        std::array<std::uint8_t, 4> bytes{};
        if (!region || !IsExecutableProtection(region->protection) ||
            !memory.Read(address, bytes.data(), bytes.size())) {
            return SymbolValidationResult{false, "function prefix is unreadable or not executable"};
        }
        return bytes[0] != 0x00 && bytes[0] != 0xCC && bytes[0] != 0xC3
                   ? SymbolValidationResult{true, {}}
                   : SymbolValidationResult{false, "function prefix is implausible"};
    });
    Register("tick-anchor-v1", [](const BuildProfile &, const ProfileSymbol &,
                                  const abc::mem::ModuleInfo &, std::uintptr_t address,
                                  const SymbolMemory &memory) {
        const auto region = memory.Query(address);
        std::array<std::uint8_t, 8> bytes{};
        if (!region || !IsExecutableProtection(region->protection) ||
            !memory.Read(address, bytes.data(), bytes.size())) {
            return SymbolValidationResult{false, "tick anchor is unreadable or not executable"};
        }
        const bool plausible =
            bytes[0] != 0x00 && bytes[0] != 0xCC && bytes[0] != 0xC3 &&
            std::ranges::any_of(bytes, [](std::uint8_t value) { return value != 0x90; });
        return plausible ? SymbolValidationResult{true, {}}
                         : SymbolValidationResult{false, "tick anchor prefix is implausible"};
    });
    Register("world-shape-v1",
             [](const BuildProfile &, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address,
                const SymbolMemory &memory) { return PointerShape(address, memory, true); });
    Register("object-registry-v1",
             [](const BuildProfile &profile, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address, const SymbolMemory &memory) {
                 return ValidateObjectRegistry(profile, address, memory);
             });
    Register("name-pool-v1",
             [](const BuildProfile &, const ProfileSymbol &, const abc::mem::ModuleInfo &,
                std::uintptr_t address,
                const SymbolMemory &memory) { return ReadableAddress(address, memory); });
}

void SymbolValidatorRegistry::Register(std::string id, Validator validator) {
    if (id.empty() || !validator)
        throw std::invalid_argument("invalid symbol validator");
    validators_.insert_or_assign(std::move(id), std::move(validator));
}

SymbolValidationResult SymbolValidatorRegistry::Validate(
    std::string_view id, const BuildProfile &profile, const ProfileSymbol &symbol,
    const abc::mem::ModuleInfo &module, std::uintptr_t address, const SymbolMemory &memory) const {
    constexpr std::string_view call_prefix = "call-target:";
    if (id.starts_with(call_prefix)) {
        const auto arguments = id.substr(call_prefix.size());
        const auto separator = arguments.find(':');
        if (separator == std::string_view::npos)
            return {false, "call-target requires a symbol and layout key"};
        const auto target = profile.symbols.find(arguments.substr(0, separator));
        const auto offset = profile.layout.find(arguments.substr(separator + 1));
        if (target == profile.symbols.end() || offset == profile.layout.end() ||
            offset->second < 0 || static_cast<std::uint64_t>(offset->second) > module.size ||
            target->second.module != symbol.module ||
            target->second.resolve.kind != ProfileResolveKind::Direct ||
            target->second.resolve.addend != 0)
            return {false, "call-target declaration is unsupported"};
        const auto call_offset = static_cast<std::size_t>(offset->second);
        if (!Contains(module.base, module.size, address, call_offset + 5U))
            return {false, "call-target instruction is outside the module"};
        std::array<std::uint8_t, 5> call{};
        if (!memory.Read(address + call_offset, call.data(), call.size()) || call[0] != 0xE8)
            return {false, "call-target instruction is not a readable E8 rel32"};
        std::int32_t displacement{};
        std::memcpy(&displacement, call.data() + 1, sizeof(displacement));
        const auto callee = static_cast<std::uintptr_t>(
            static_cast<std::intptr_t>(address + call_offset + call.size()) + displacement);
        // Thunks can have identical instruction templates. Their declared
        // callee distinguishes them without fixing link-dependent rel32 bytes.
        try {
            const auto pattern = abc::mem::Pattern::Parse(target->second.pattern);
            if (!Contains(module.base, module.size, callee, pattern.Size()))
                return {false, "call-target destination is outside the module"};
            std::vector<std::uint8_t> bytes(pattern.Size());
            if (!memory.Read(callee, bytes.data(), bytes.size()) ||
                pattern.FindAll(bytes, 1) != std::vector<std::size_t>{0})
                return {false, "call-target destination does not match the declared symbol"};
        } catch (const std::invalid_argument &) {
            return {false, "call-target pattern is invalid"};
        }
        return {true, {}};
    }
    constexpr std::string_view prefix = "address-in-section:";
    if (id.starts_with(prefix)) {
        const std::string_view section_name = id.substr(prefix.size());
        const auto sections = memory.Sections(module);
        const auto section = std::ranges::find_if(
            sections, [&](const auto &candidate) { return candidate.name == section_name; });
        if (section == sections.end())
            return {false, "declared section is unavailable"};
        return Contains(section->base, section->virtual_size, address)
                   ? SymbolValidationResult{true, {}}
                   : SymbolValidationResult{false, "address is outside the declared section"};
    }
    const auto found = validators_.find(id);
    if (found == validators_.end())
        return {false, "validator is not registered"};
    return found->second(profile, symbol, module, address, memory);
}

FeatureLayoutValidatorRegistry::FeatureLayoutValidatorRegistry() {
    Register("ue5-names-layout-v1",
             [](const BuildProfile &profile, std::string_view,
                const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) {
                 return ValidateUe5NamesLayout(profile, snapshot, memory);
             });

    Register("ue5-actors-reflection-v1",
             [](const BuildProfile &profile, std::string_view,
                const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) {
                 return ValidateUe5ActorsReflection(profile, snapshot, memory);
             });
    Register("ue5-functions-reflection-v1",
             [](const BuildProfile &profile, std::string_view,
                const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) {
                 return ValidateUe5FunctionsReflection(profile, snapshot, memory);
             });
    Register("ue5-ahud-reflection-v1",
             [](const BuildProfile &profile, std::string_view,
                const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) {
                 return ValidateUe5AhudReflection(profile, snapshot, memory);
             });
    Register("ue5-streaming-source-layout-v1",
             [](const BuildProfile &profile, std::string_view,
                const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) {
                 return ValidateUe5StreamingSource(profile, snapshot, memory);
             });
}

void FeatureLayoutValidatorRegistry::Register(std::string id, Validator validator) {
    if (id.empty() || !validator)
        throw std::invalid_argument("invalid feature layout validator");
    validators_.insert_or_assign(std::move(id), std::move(validator));
}

FeatureValidationResult FeatureLayoutValidatorRegistry::Validate(
    std::string_view id, const BuildProfile &profile, std::string_view feature_id,
    const ProfileResolutionSnapshot &snapshot, const SymbolMemory &memory) const {
    const auto found = validators_.find(id);
    if (found == validators_.end())
        return {false, "validator is not registered"};
    return found->second(profile, feature_id, snapshot, memory);
}

const ResolvedSymbol *ProfileResolutionSnapshot::FindSymbol(std::string_view id) const noexcept {
    const auto found = symbols.find(id);
    return found == symbols.end() ? nullptr : &found->second;
}

bool ProfileResolutionSnapshot::FeatureAvailable(std::string_view id) const noexcept {
    const auto found = features.find(id);
    return found != features.end() && found->second.available;
}

SymbolResolver::SymbolResolver(std::shared_ptr<const SymbolMemory> memory,
                               SymbolValidatorRegistry validators, SymbolResolverOptions options,
                               FeatureLayoutValidatorRegistry feature_layout_validators)
    : memory_(std::move(memory)), validators_(std::move(validators)), options_(options),
      feature_layout_validators_(std::move(feature_layout_validators)) {
    if (!memory_)
        throw std::invalid_argument("SymbolResolver requires memory");
    if (options_.maximum_candidates == 0) {
        throw std::invalid_argument("maximum_candidates must be positive");
    }
}

ProfileResolutionSnapshot SymbolResolver::Resolve(const BuildFingerprint &fingerprint,
                                                  const BuildProfile *profile,
                                                  const std::stop_token stop) const {
    const auto started = std::chrono::steady_clock::now();
    ProfileResolutionSnapshot snapshot;
    snapshot.build_id = fingerprint.id;
    if (profile == nullptr) {
        snapshot.duration = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started);
        return snapshot;
    }
    snapshot.state = ProfileResolutionState::ProfileLoaded;
    snapshot.profile_hash = profile->source_hash;

    // Cache module and section metadata for this Resolve() pass so 37+ symbols
    // and their validators don't re-enumerate modules and PE headers repeatedly.
    class CachedResolveMemory final : public SymbolMemory {
      public:
        explicit CachedResolveMemory(const SymbolMemory &inner) : inner_(inner) {}

        std::optional<abc::mem::ModuleInfo> FindModule(std::wstring_view name) const override {
            const auto found = modules_.find(name);
            if (found != modules_.end())
                return found->second;
            auto resolved = inner_.FindModule(name);
            modules_.emplace(std::wstring(name), resolved);
            return resolved;
        }
        std::vector<abc::mem::SectionInfo> Sections(
            const abc::mem::ModuleInfo &module) const override {
            const auto found = sections_.find(module.base);
            if (found != sections_.end())
                return found->second;
            auto resolved = inner_.Sections(module);
            sections_.emplace(module.base, resolved);
            return resolved;
        }
        std::vector<std::uintptr_t> Scan(const abc::mem::ModuleInfo &module,
                                         std::string_view section, std::string_view pattern,
                                         std::size_t limit) const override {
            return inner_.Scan(module, section, pattern, limit);
        }
        std::vector<std::vector<std::uintptr_t>> ScanBatch(
            const abc::mem::ModuleInfo &module, std::string_view section,
            std::span<const std::string_view> patterns, std::size_t limit) const override {
            return inner_.ScanBatch(module, section, patterns, limit);
        }
        bool Read(std::uintptr_t address, void *destination, std::size_t size) const override {
            return inner_.Read(address, destination, size);
        }
        bool Write(std::uintptr_t address, const void *source, std::size_t size) const override {
            return inner_.Write(address, source, size);
        }
        std::optional<SymbolMemoryRegion> Query(std::uintptr_t address) const override {
            return inner_.Query(address);
        }

      private:
        const SymbolMemory &inner_;
        mutable std::map<std::wstring, std::optional<abc::mem::ModuleInfo>, std::less<>> modules_;
        mutable std::map<std::uintptr_t, std::vector<abc::mem::SectionInfo>> sections_;
    };
    const CachedResolveMemory cached_memory(*memory_);

    // Group valid patterns by (module, section) and batch-scan each section once.
    struct SymbolBatchGroup {
        abc::mem::ModuleInfo module;
        std::string section;
        std::vector<std::string_view> ids;
        std::vector<std::string_view> patterns;
    };
    std::map<std::pair<std::uintptr_t, std::string>, std::size_t> batch_group_index;
    std::vector<SymbolBatchGroup> batch_groups;
    std::map<std::string_view, std::vector<std::uintptr_t>> prefetched_matches;
    std::map<std::string_view, std::string> pattern_parse_errors;
    if (!stop.stop_requested()) {
        for (const auto &[id, definition] : profile->symbols) {
            const auto module = cached_memory.FindModule(definition.module);
            if (!module)
                continue;
            const auto sections = cached_memory.Sections(*module);
            const auto section = std::ranges::find_if(sections, [&](const auto &candidate) {
                return candidate.name == definition.section;
            });
            if (section == sections.end())
                continue;
            try {
                static_cast<void>(abc::mem::Pattern::Parse(definition.pattern));
            } catch (const std::invalid_argument &exception) {
                pattern_parse_errors.emplace(id, exception.what());
                continue;
            }
            const auto key = std::make_pair(module->base, definition.section);
            auto [it, inserted] = batch_group_index.try_emplace(key, batch_groups.size());
            if (inserted) {
                batch_groups.push_back(SymbolBatchGroup{*module, definition.section, {}, {}});
            }
            batch_groups[it->second].ids.push_back(id);
            batch_groups[it->second].patterns.push_back(definition.pattern);
        }
        for (const auto &group : batch_groups) {
            if (stop.stop_requested())
                break;
            if (group.patterns.size() <= 1)
                continue;
            try {
                auto results = cached_memory.ScanBatch(group.module, group.section, group.patterns,
                                                       options_.maximum_candidates + 1);
                for (std::size_t i = 0; i < group.ids.size() && i < results.size(); ++i) {
                    prefetched_matches.emplace(group.ids[i], std::move(results[i]));
                }
            } catch (const std::exception &) {
                // Fall back to individual scanning in the per-symbol loop below.
            }
        }
    }

    struct UpdaterBatchGuard {
        SignatureUpdater *updater{};
        explicit UpdaterBatchGuard(SignatureUpdater *target) noexcept : updater(target) {
            if (updater)
                updater->BeginBatch();
        }
        ~UpdaterBatchGuard() {
            if (updater) {
                try {
                    static_cast<void>(updater->EndBatch());
                } catch (...) {
                }
            }
        }
    };
    const UpdaterBatchGuard updater_batch(options_.signature_updater.get());

    for (const auto &[id, definition] : profile->symbols) {
        if (stop.stop_requested())
            break;
        ResolvedSymbol symbol;
        symbol.id = id;
        symbol.module = definition.module;
        symbol.active_pattern = definition.pattern;
        const auto module = cached_memory.FindModule(definition.module);
        if (!module) {
            symbol.state = SymbolResolutionState::ModuleMissing;
            symbol.diagnostics.push_back("module is unavailable");
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        const auto sections = cached_memory.Sections(*module);
        const auto section = std::ranges::find_if(
            sections, [&](const auto &candidate) { return candidate.name == definition.section; });
        if (section == sections.end()) {
            symbol.state = SymbolResolutionState::SectionMissing;
            symbol.diagnostics.push_back("section is unavailable");
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }

        SignatureScanContext scan_context{
            *module, *section,
            [&](auto address, auto destination, auto size) {
                return cached_memory.Read(address, destination, size);
            },
            [&](auto pattern, auto limit) {
                return cached_memory.Scan(*module, definition.section, pattern, limit);
            },
            [&](std::span<const std::string_view> patterns, std::size_t limit) {
                return cached_memory.ScanBatch(*module, definition.section, patterns, limit);
            }};
        const std::string contract = SymbolDeclarationContract(definition) + ":" + id;
        bool recovery_attempted{};
        bool using_recovery{};
        std::string recovery_pattern;
        const auto recover = [&]() -> std::optional<std::uintptr_t> {
            if (!options_.signature_updater || stop.stop_requested())
                return std::nullopt;
            recovery_attempted = true;
            try {
                const auto recovery = options_.signature_updater->Recover(scan_context, contract,
                                                                          definition.pattern, stop);
                if (!recovery.diagnostic.empty())
                    symbol.diagnostics.push_back(recovery.diagnostic);
                if (recovery.instruction == 0)
                    return std::nullopt;
                recovery_pattern = recovery.pattern;
                return recovery.instruction;
            } catch (const std::exception &exception) {
                symbol.diagnostics.push_back("signature recovery: " +
                                             std::string(exception.what()));
                return std::nullopt;
            }
        };

        std::vector<std::uintptr_t> matches;
        if (const auto parse_err = pattern_parse_errors.find(id);
            parse_err != pattern_parse_errors.end()) {
            symbol.state = SymbolResolutionState::PatternInvalid;
            symbol.diagnostics.push_back(parse_err->second);
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        if (const auto prefetched = prefetched_matches.find(id);
            prefetched != prefetched_matches.end()) {
            matches = std::move(prefetched->second);
        } else {
            try {
                matches = cached_memory.Scan(*module, definition.section, definition.pattern,
                                             options_.maximum_candidates + 1);
            } catch (const std::invalid_argument &exception) {
                symbol.state = SymbolResolutionState::PatternInvalid;
                symbol.diagnostics.push_back(exception.what());
                snapshot.symbols.emplace(id, std::move(symbol));
                continue;
            } catch (const std::exception &exception) {
                symbol.state = SymbolResolutionState::NotFound;
                symbol.diagnostics.push_back(exception.what());
                snapshot.symbols.emplace(id, std::move(symbol));
                continue;
            }
        }
        if (matches.empty()) {
            if (const auto recovered = recover()) {
                matches.push_back(*recovered);
                symbol.active_pattern = recovery_pattern;
                using_recovery = true;
            }
        }
        symbol.candidate_count = matches.size();
        if (matches.empty()) {
            symbol.state = SymbolResolutionState::NotFound;
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        if (matches.size() > options_.maximum_candidates) {
            symbol.state = SymbolResolutionState::Ambiguous;
            symbol.diagnostics.push_back("candidate limit exceeded");
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        struct Candidate {
            std::uintptr_t instruction{};
            std::uintptr_t address{};
        };
        std::vector<Candidate> valid;
        std::optional<Candidate> deferred_candidate;
        bool address_failed{};
        bool validation_failed{};
        for (const auto instruction : matches) {
            const auto address = ResolveAddress(definition, instruction, cached_memory);
            if (!address) {
                address_failed = true;
                continue;
            }
            std::vector<std::string> diagnostics;
            if (!ValidateAll(*profile, definition, *module, *address, cached_memory, validators_,
                             &diagnostics)
                     .valid) {
                validation_failed = true;
                if (matches.size() == 1) {
                    deferred_candidate = Candidate{instruction, *address};
                }
                for (auto &diagnostic : diagnostics) {
                    symbol.diagnostics.push_back("candidate " +
                                                 std::to_string(instruction - module->base) + ": " +
                                                 std::move(diagnostic));
                }
                continue;
            }
            valid.push_back({instruction, *address});
        }
        if (valid.empty() && !recovery_attempted) {
            if (const auto recovered = recover()) {
                const auto address = std::ranges::find(matches, *recovered) == matches.end()
                                         ? ResolveAddress(definition, *recovered, cached_memory)
                                         : std::nullopt;
                if (address && Contains(module->base, module->size, *address) &&
                    ValidateAll(*profile, definition, *module, *address, cached_memory, validators_,
                                &symbol.diagnostics)
                        .valid) {
                    valid.push_back({*recovered, *address});
                    symbol.candidate_count = 1;
                    symbol.active_pattern = recovery_pattern;
                    using_recovery = true;
                }
            }
        }
        if (valid.size() != 1) {
            symbol.state = valid.size() > 1    ? SymbolResolutionState::Ambiguous
                           : validation_failed ? SymbolResolutionState::ValidationFailed
                           : address_failed    ? SymbolResolutionState::AddressResolutionFailed
                                               : SymbolResolutionState::NotFound;
            if (symbol.state == SymbolResolutionState::ValidationFailed &&
                deferred_candidate.has_value()) {
                symbol.instruction = deferred_candidate->instruction;
                symbol.address = deferred_candidate->address;
            }
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        symbol.state = SymbolResolutionState::Resolved;
        symbol.instruction = valid.front().instruction;
        symbol.address = valid.front().address;
        if (symbol.address < module->base || symbol.address - module->base >= module->size) {
            symbol.state = SymbolResolutionState::ValidationFailed;
            symbol.diagnostics.push_back("resolved address is outside the declared module");
            snapshot.symbols.emplace(id, std::move(symbol));
            continue;
        }
        symbol.rva = symbol.address - module->base;
        symbol.recovered = using_recovery;
        if (symbol.recovered)
            symbol.diagnostics.push_back("signature recovered from instruction structure");
        if (options_.signature_updater && !stop.stop_requested()) {
            try {
                const bool original_unique = !using_recovery && matches.size() == 1;
                const auto diagnostic =
                    options_.signature_updater->Learn(scan_context, contract, definition.pattern,
                                                      symbol.instruction, stop, original_unique);
                if (!diagnostic.empty())
                    symbol.diagnostics.push_back(diagnostic);
            } catch (const std::exception &exception) {
                symbol.diagnostics.push_back("signature learning: " +
                                             std::string(exception.what()));
            }
        }
        snapshot.symbols.emplace(id, std::move(symbol));
    }

    ResolveFeatures(*profile, snapshot, cached_memory, feature_layout_validators_);
    snapshot.duration = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started);
    return snapshot;
}

bool SymbolResolver::RevalidateDeferredCandidates(const BuildProfile &profile,
                                                  ProfileResolutionSnapshot &snapshot) const {
    if (snapshot.profile_hash != profile.source_hash) {
        return false;
    }
    const bool has_deferred_symbol = std::ranges::any_of(snapshot.symbols, [](const auto &entry) {
        const auto &symbol = entry.second;
        return symbol.state == SymbolResolutionState::ValidationFailed &&
               symbol.candidate_count == 1 && symbol.address != 0;
    });
    const bool has_deferred_feature = std::ranges::any_of(
        snapshot.features, [](const auto &entry) { return entry.second.deferred_validation; });
    if (!has_deferred_symbol && !has_deferred_feature)
        return false;

    const auto started = std::chrono::steady_clock::now();
    const auto previous_features = snapshot.features;
    const ProfileResolutionState previous_state = snapshot.state;
    bool changed{};
    for (const auto &[id, definition] : profile.symbols) {
        const auto found = snapshot.symbols.find(id);
        if (found == snapshot.symbols.end())
            continue;
        auto &symbol = found->second;
        if (symbol.state != SymbolResolutionState::ValidationFailed ||
            symbol.candidate_count != 1 || symbol.address == 0) {
            continue;
        }

        const auto module = memory_->FindModule(definition.module);
        if (!module || symbol.address < module->base ||
            symbol.address - module->base >= module->size) {
            continue;
        }
        std::vector<std::string> diagnostics;
        if (!ValidateAll(profile, definition, *module, symbol.address, *memory_, validators_,
                         &diagnostics)
                 .valid) {
            continue;
        }

        symbol.state = SymbolResolutionState::Resolved;
        symbol.rva = symbol.address - module->base;
        symbol.recovered =
            !symbol.active_pattern.empty() && symbol.active_pattern != definition.pattern;
        symbol.diagnostics.clear();
        symbol.diagnostics.push_back("deferred candidate revalidated");
        if (symbol.recovered)
            symbol.diagnostics.push_back("signature recovered from instruction structure");
        changed = true;
    }
    if (profile.features.empty()) {
        if (!changed)
            return false;
    } else {
        ResolveFeatures(profile, snapshot, *memory_, feature_layout_validators_, true);
    }
    if (!changed && previous_state == snapshot.state &&
        FeatureResolutionsEqual(previous_features, snapshot.features)) {
        return false;
    }
    snapshot.duration += std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started);
    return true;
}

} // namespace ue5
ABC_NAMESPACE_END
