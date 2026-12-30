#include <abc/ue/ftext.hpp>
#include <abc/pattern.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

ABC_NAMESPACE_BEGIN
namespace ue {
namespace {

constexpr std::string_view kLayouts[]{
    "ftext.textData",
    "ftextData.textSource",
    "ftextData.displayStringGetter",
    "ftextData.sharedDisplayStringGetter",
    "ftextData.sharedDisplayString",
    "ftextData.stringTableReference",
    "ftextStringTableReference.tableId",
    "ftextStringTableReference.keyId",
    "ftextStringTableReference.keySize",
    "ftextStringTableReference.cachedDisplayString",
    "sharedString.value",
    "stringTable.entries",
    "stringTableEntry.sourceString",
    "stringTable.mapElementStride",
    "stringTable.mapValue",
    "stringTable.entryElementStride",
    "stringTable.entryValue",
    "fstring.data",
    "fstring.count",
    "fstring.capacity",
    "dataTable.rowMapData",
    "dataTable.rowMapNum",
    "dataTable.rowMapMax",
    "dataTable.rowMapNumFree",
    "dataTable.rowMapInlineFlags",
    "dataTable.rowMapFlagsData",
    "dataTable.rowMapFlagsNum",
    "dataTable.rowMapFlagsMax",
};
constexpr std::int32_t kMaximumEntries = 4096;

std::int64_t Offset(const BuildProfile& profile, std::string_view key) {
    const auto found = profile.layout.find(std::string(key));
    return found == profile.layout.end() ? -1 : found->second;
}

std::uintptr_t Address(std::uintptr_t base, std::int64_t offset) {
    if (base == 0 || offset < 0 || static_cast<std::uint64_t>(offset) >
            (std::numeric_limits<std::uintptr_t>::max)() - base) return 0;
    return base + static_cast<std::uintptr_t>(offset);
}

template <typename T>
bool Read(const SymbolMemory& memory, std::uintptr_t address, T& result) {
    return address != 0 && memory.Read(address, &result, sizeof(result));
}

template <typename T, std::size_t N>
bool Field(const std::array<std::uint8_t, N>& bytes, std::int64_t offset, T& value) {
    if (offset < 0 || static_cast<std::size_t>(offset) > N ||
        sizeof(T) > N - static_cast<std::size_t>(offset)) return false;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return true;
}

FeatureValidationResult ValidateLayout(
    const BuildProfile& profile, std::string_view feature,
    const ProfileResolutionSnapshot& resolution, const SymbolMemory& memory,
    const UeGenerationTraits& traits) {
    if (feature != traits.ftext_feature) return {false, "FText validator used by another feature"};
    for (const auto key : kLayouts) {
        const auto offset = Offset(profile, key);
        if (offset < 0 || offset > 4096) return {false, "FText layout unavailable: " + std::string(key)};
    }
    struct StringHeader { std::uintptr_t data; std::int32_t count, capacity; };
    if (Offset(profile, "ftext.textData") != 0 ||
        Offset(profile, "fstring.data") != offsetof(StringHeader, data) ||
        Offset(profile, "fstring.count") != offsetof(StringHeader, count) ||
        Offset(profile, "fstring.capacity") != offsetof(StringHeader, capacity) ||
        Offset(profile, "ftextData.displayStringGetter") % sizeof(void*) != 0 ||
        Offset(profile, "ftextData.sharedDisplayStringGetter") % sizeof(void*) != 0) {
        return {false, "unsupported FText value ABI"};
    }
    const auto declared = profile.features.find(std::string(feature));
    for (const auto id : {traits.ftext_display_getter_symbol, traits.ftext_table_getter_symbol,
                          traits.string_table_registry_symbol, traits.ftext_reference_getter_symbol}) {
        const auto* symbol = resolution.FindSymbol(id);
        if (declared == profile.features.end() ||
            std::find(declared->second.begin(), declared->second.end(), id) == declared->second.end() ||
            symbol == nullptr || !symbol->Available()) {
            return {false, "FText symbol unavailable: " + std::string(id)};
        }
    }
    const auto matches = [&](std::string_view id) {
        const auto* symbol = resolution.FindSymbol(id);
        const auto declaration = profile.symbols.find(id);
        if (!symbol || !symbol->Available() || declaration == profile.symbols.end() ||
            declaration->second.resolve.kind != ProfileResolveKind::Direct ||
            declaration->second.resolve.addend != 0) return false;
        const auto pattern = abc::mem::Pattern::Parse(declaration->second.pattern);
        if (pattern.Size() == 0) return false;
        std::vector<std::uint8_t> bytes(pattern.Size());
        return memory.Read(symbol->address, bytes.data(), bytes.size()) && !pattern.FindAll(bytes, 1).empty();
    };
    const auto* display = resolution.FindSymbol(traits.ftext_display_getter_symbol);
    const auto* table = resolution.FindSymbol(traits.ftext_table_getter_symbol);
    if (!matches(traits.ftext_display_getter_symbol) || !matches(traits.ftext_table_getter_symbol))
        return {false, "ITextData getters differ from the Profile"};
    // Decode the observed MOV RDX,[RCX+disp8]; ADD RCX,imm8 getter and
    // correlate both operands with the layout consumed by the reader.
    std::array<std::uint8_t, 8> getter{};
    if (!Read(memory, display->address, getter) ||
        getter[0] != 0x48 || getter[1] != 0x8B || getter[2] != 0x51 ||
        getter[4] != 0x48 || getter[5] != 0x83 || getter[6] != 0xC1 ||
        static_cast<std::int8_t>(getter[3]) != Offset(profile, "ftextData.sharedDisplayString") ||
        static_cast<std::int8_t>(getter[7]) != Offset(profile, "ftextData.textSource"))
        return {false, "ITextData display operands differ from the Profile layout"};
    const auto reference_load_offset = Offset(profile, "ftext.tableReferenceLoadOffset");
    std::array<std::uint8_t, 4> reference_load{};
    if (reference_load_offset < 0 || reference_load_offset > 4096 ||
        !Read(memory, table->address + reference_load_offset, reference_load) ||
        reference_load[0] != 0x48 || reference_load[1] != 0x8B || reference_load[2] != 0x49 ||
        static_cast<std::int8_t>(reference_load[3]) != Offset(profile, "ftextData.stringTableReference"))
        return {false, "ITextData string-table reference differs from the Profile layout"};
    const auto* reference = resolution.FindSymbol(traits.ftext_reference_getter_symbol);
    {
        const auto call_offset = Offset(profile, "ftext.tableGetterCallOffset");
        const auto cache_check = Offset(profile, "ftext.referenceCacheCheckOffset");
        if (!matches(reference->id) || call_offset < 0 || call_offset > 4096 ||
            cache_check < 0 || cache_check > 4096) return {false, "FText reference evidence is unavailable"};
        std::array<std::uint8_t, 5> call{}, check{};
        std::int32_t displacement{};
        if (!Read(memory, table->address + call_offset, call) || call[0] != 0xE8 ||
            !Read(memory, reference->address + cache_check, check) ||
            check[0] != 0x48 || check[1] != 0x83 || check[2] != 0x7D || check[4] != 0 ||
            static_cast<std::int8_t>(check[3]) != Offset(profile, "ftextStringTableReference.cachedDisplayString"))
            return {false, "FText reference cache operands differ from the Profile"};
        std::memcpy(&displacement, call.data() + 1, sizeof(displacement));
        if (static_cast<std::intptr_t>(table->address + call_offset + call.size()) + displacement !=
            static_cast<std::intptr_t>(reference->address)) return {false, "FText reference call target changed"};
    }
    const auto key_size = Offset(profile, "ftextStringTableReference.keySize");
    if (key_size != 4 && key_size != 8) return {false, "unsupported string-table key ABI"};
    if (key_size == 8 && (Offset(profile, "stringTable.entryElementStride") < 16 ||
        Offset(profile, "stringTable.entryValue") < 8)) return {false, "string-table entry layout is unavailable"};
    return {true, {}};
}

// Read one bounded sparse-map snapshot; holes must not expose retired entries.
template <typename Key>
std::uintptr_t FindMapValue(const BuildProfile& profile, const SymbolMemory& memory,
                            std::uintptr_t map, Key key, bool entry_map = false) {
    std::array<std::uint8_t, 80> header{};
    std::uintptr_t data{}, flags_data{};
    std::int32_t count{}, capacity{}, free{}, flags_count{}, flags_capacity{};
    if (!Read(memory, map, header) ||
        !Field(header, Offset(profile, "dataTable.rowMapData"), data) ||
        !Field(header, Offset(profile, "dataTable.rowMapNum"), count) ||
        !Field(header, Offset(profile, "dataTable.rowMapMax"), capacity) ||
        !Field(header, Offset(profile, "dataTable.rowMapNumFree"), free) ||
        !Field(header, Offset(profile, "dataTable.rowMapFlagsData"), flags_data) ||
        !Field(header, Offset(profile, "dataTable.rowMapFlagsNum"), flags_count) ||
        !Field(header, Offset(profile, "dataTable.rowMapFlagsMax"), flags_capacity) ||
        count <= 0 || count > capacity || capacity > kMaximumEntries ||
        free < 0 || free >= count || flags_count < count || flags_count > kMaximumEntries ||
        flags_capacity < flags_count || data == 0) return 0;
    const auto words = static_cast<std::size_t>((flags_count + 31) / 32);
    std::vector<std::uint32_t> flags(words);
    if (flags_data == 0) {
        if (words > 4) return 0;
        flags_data = Address(map, Offset(profile, "dataTable.rowMapInlineFlags"));
    }
    const auto stride = Offset(profile, entry_map ? "stringTable.entryElementStride" : "stringTable.mapElementStride");
    const auto value_offset = Offset(profile, entry_map ? "stringTable.entryValue" : "stringTable.mapValue");
    if (stride < static_cast<std::int64_t>(sizeof(Key)) || stride > 128 || value_offset < 0 ||
        value_offset + static_cast<std::int64_t>(sizeof(std::uintptr_t)) > stride ||
        flags_data == 0 || !memory.Read(flags_data, flags.data(), words * sizeof(std::uint32_t))) return 0;
    std::vector<std::uint8_t> rows(static_cast<std::size_t>(count) * static_cast<std::size_t>(stride));
    if (!memory.Read(data, rows.data(), rows.size())) return 0;
    for (std::int32_t index = 0; index < count; ++index) {
        if ((flags[static_cast<std::size_t>(index) / 32] & (1U << (index % 32))) == 0) continue;
        const auto* row = rows.data() + static_cast<std::size_t>(index) * stride;
        Key candidate{};
        std::memcpy(&candidate, row, sizeof(candidate));
        if (candidate != key) continue;
        std::uintptr_t value{};
        std::memcpy(&value, row + value_offset, sizeof(value));
        return value;
    }
    return 0;
}

std::string ReadString(const BuildProfile& profile, const SymbolMemory& memory,
                       std::uintptr_t address) {
    std::array<std::uint8_t, 16> header{};
    std::uintptr_t data{};
    std::int32_t count{}, capacity{};
    if (!Read(memory, address, header) ||
        !Field(header, Offset(profile, "fstring.data"), data) ||
        !Field(header, Offset(profile, "fstring.count"), count) ||
        !Field(header, Offset(profile, "fstring.capacity"), capacity) ||
        data == 0 || count <= 1 || count > 4096 || capacity < count || capacity > 8192) return {};
    std::vector<wchar_t> wide(static_cast<std::size_t>(count));
    if (!memory.Read(data, wide.data(), wide.size() * sizeof(wchar_t)) || wide.back() != L'\0') return {};
    wide.pop_back();
    if (std::any_of(wide.begin(), wide.end(), [](wchar_t ch) {
            return (ch < 0x20 && ch != L'\t' && ch != L'\n' && ch != L'\r') || ch == 0x7F;
        })) return {};
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) return {};
    std::string value(static_cast<std::size_t>(size), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
            value.data(), size, nullptr, nullptr) != size) return {};
    return value;
}

}  // namespace

void RegisterUeFTextValidator(
    FeatureLayoutValidatorRegistry& validators, const UeEnginePolicy& policy,
    const UeGenerationTraits& traits) {
    validators.Register(
        std::string(traits.ftext_validator),
        policy.ftext ? policy.ftext : FeatureLayoutValidatorRegistry::Validator{
            [traits](const BuildProfile& profile, std::string_view feature,
                     const ProfileResolutionSnapshot& resolution, const SymbolMemory& memory) {
                return ValidateLayout(profile, feature, resolution, memory, traits);
            }});
}

std::string ReadUeFTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, const std::array<std::uint8_t, 16>& text, UeFTextReadPolicy policy,
    const UeGenerationTraits& traits) noexcept {
    try {
        if (!resolution.FeatureAvailable(traits.ftext_feature)) return {};
        const auto* display_getter = resolution.FindSymbol(traits.ftext_display_getter_symbol);
        const auto* table_getter = resolution.FindSymbol(traits.ftext_table_getter_symbol);
        const auto* registry = resolution.FindSymbol(traits.string_table_registry_symbol);
        if (!display_getter || !table_getter || !registry) return {};
        std::uintptr_t data{}, vtable{}, getter{};
        if (!Field(text, Offset(profile, "ftext.textData"), data) || !Read(memory, data, vtable) ||
            !Read(memory, Address(vtable, Offset(profile, "ftextData.displayStringGetter")), getter)) return {};
        if (getter == display_getter->address) {
            std::uintptr_t shared{};
            if (!Read(memory, Address(data, Offset(profile, "ftextData.sharedDisplayString")), shared)) return {};
            return ReadString(profile, memory, shared != 0
                ? Address(shared, Offset(profile, "sharedString.value"))
                : Address(data, Offset(profile, "ftextData.textSource")));
        }
        if (!Read(memory, Address(vtable, Offset(profile, "ftextData.sharedDisplayStringGetter")), getter) ||
            getter != table_getter->address) return {};
        std::uintptr_t reference{}, shared{};
        if (!Read(memory, Address(data, Offset(profile, "ftextData.stringTableReference")), reference) ||
            !Read(memory, Address(reference, Offset(profile, "ftextStringTableReference.cachedDisplayString")), shared)) return {};
        if (shared != 0) return ReadString(profile, memory, Address(shared, Offset(profile, "sharedString.value")));
        std::uint64_t table_id{};
        std::uint64_t key{};
        if (!Read(memory, Address(reference, Offset(profile, "ftextStringTableReference.tableId")), table_id)) return {};
        const auto key_address = Address(reference, Offset(profile, "ftextStringTableReference.keyId"));
        if (policy == UeFTextReadPolicy::ProfileDefined && Offset(profile, "ftextStringTableReference.keySize") == 8) {
            if (!Read(memory, key_address, key)) return {};
        } else {
            std::uint32_t id{};
            if (!Read(memory, key_address, id)) return {};
            key = id;
        }
        const auto table = FindMapValue(profile, memory, registry->address, table_id);
        const auto entries = Address(table, Offset(profile, "stringTable.entries"));
        const auto entry = policy == UeFTextReadPolicy::ProfileDefined && Offset(profile, "ftextStringTableReference.keySize") == 8
            ? FindMapValue(profile, memory, entries, key, true)
            : FindMapValue(profile, memory, entries, static_cast<std::uint32_t>(key), policy == UeFTextReadPolicy::ProfileDefined);
        return ReadString(profile, memory, Address(entry, Offset(profile, "stringTableEntry.sourceString")));
    } catch (...) {
        return {};
    }
}

std::string ReadUeFTextUtf8(
    const BuildProfile& profile, const ProfileResolutionSnapshot& resolution,
    const SymbolMemory& memory, std::uintptr_t address, UeFTextReadPolicy policy,
    const UeGenerationTraits& traits) noexcept {
    try {
        std::array<std::uint8_t, 16> text{};
        return Read(memory, address, text)
            ? ReadUeFTextUtf8(profile, resolution, memory, text, policy, traits)
            : std::string{};
    } catch (...) {
        return {};
    }
}

}  // namespace ue
ABC_NAMESPACE_END
