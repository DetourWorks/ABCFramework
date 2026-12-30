#pragma once

#include <abc/brand_config.hpp>

#include <cstdint>
#include <string_view>

ABC_NAMESPACE_BEGIN
namespace ue {

enum class UeGeneration : std::uint8_t {
    Ue4 = 4,
    Ue5 = 5,
};

enum class UeVectorPrecision : std::uint8_t {
    Float32 = 4,
    Float64 = 8,
};

struct UeGenerationTraits final {
    UeGeneration generation{UeGeneration::Ue5};
    UeVectorPrecision vector_precision{UeVectorPrecision::Float64};

    std::string_view prefix;
    std::string_view label_upper;

    // Core reflection / world symbols
    std::string_view gworld_symbol;
    std::string_view gobjects_symbol;
    std::string_view fnamepool_symbol;
    std::string_view game_tick_symbol;

    // Core feature IDs
    std::string_view framework_feature;
    std::string_view world_feature;
    std::string_view names_feature;
    std::string_view objects_feature;
    std::string_view actors_feature;
    std::string_view functions_feature;
    std::string_view ahud_feature;
    std::string_view streaming_source_feature;
    std::string_view assets_feature;
    std::string_view ftext_feature;
    std::string_view object_find_feature;
    std::string_view process_event_feature;
    std::string_view actor_process_event_feature;
    std::string_view outbound_bit_count_feature;

    // Built-in layout validator IDs
    std::string_view names_layout_validator;
    std::string_view actors_reflection_validator;
    std::string_view functions_reflection_validator;
    std::string_view ahud_reflection_validator;
    std::string_view streaming_source_layout_validator;
    std::string_view assets_validator;
    std::string_view ftext_validator;
    std::string_view static_find_object_validator;
    std::string_view process_event_validator;
    std::string_view actor_process_event_validator;

    // Feature-specific symbol IDs
    std::string_view derived_classes_symbol;
    std::string_view memory_free_symbol;
    std::string_view ftext_display_getter_symbol;
    std::string_view ftext_table_getter_symbol;
    std::string_view ftext_reference_getter_symbol;
    std::string_view string_table_registry_symbol;
    std::string_view static_find_object_symbol;
    std::string_view static_find_object_impl_symbol;
    std::string_view process_event_symbol;
    std::string_view process_event_arguments_symbol;
    std::string_view process_event_frame_symbol;
    std::string_view process_event_out_parms_symbol;
    std::string_view process_event_dispatch_symbol;
    std::string_view ufunction_invoke_symbol;
    std::string_view actor_process_event_symbol;

    // Hook labels
    std::string_view streaming_source_label;
    std::string_view outbound_bit_count_label;
};

inline constexpr UeGenerationTraits kUe4Traits{
    UeGeneration::Ue4,
    UeVectorPrecision::Float32,
    "ue4",
    "UE4",
    "ue4.GWorld",
    "ue4.GObjects",
    "ue4.FNamePool",
    "ue4.GameTick",
    "ue4.framework",
    "ue4.world",
    "ue4.names",
    "ue4.objects",
    "ue4.actors",
    "ue4.functions",
    "ue4.ahud",
    "ue4.streaming-source",
    "ue4.assets",
    "ue4.ftext",
    "ue4.object-find",
    "ue4.process-event",
    "ue4.actor-process-event",
    "ue4.outbound-bit-count-probe",
    "ue4-names-layout-v1",
    "ue4-actors-reflection-v1",
    "ue4-functions-reflection-v1",
    "ue4-ahud-reflection-v1",
    "ue4-streaming-source-layout-v1",
    "ue4-assets-abi-v1",
    "ue4-ftext-layout-v1",
    "ue4-static-find-object-abi-v1",
    "ue4-process-event-abi-v1",
    "ue4-actor-process-event-abi-v1",
    "ue4.AssetRegistry.GetDerivedClassNames",
    "ue4.FMemory.Free",
    "ue4.FTextData.GetDisplayString",
    "ue4.FTextDataStringTableEntry.GetSharedDisplayString",
    "ue4.FStringTableReference.GetSharedDisplayString",
    "ue4.StringTableRegistry",
    "ue4.StaticFindObject",
    "ue4.StaticFindObjectImplementation",
    "ue4.ProcessEvent",
    "ue4.ProcessEvent.Arguments",
    "ue4.ProcessEvent.Frame",
    "ue4.ProcessEvent.OutParms",
    "ue4.ProcessEvent.Dispatch",
    "ue4.UFunction.Invoke",
    "ue4.AActorProcessEvent",
    "ue4-streaming-source",
    "ue4-outbound-bit-count",
};

inline constexpr UeGenerationTraits kUe5Traits{
    UeGeneration::Ue5,
    UeVectorPrecision::Float64,
    "ue5",
    "UE5",
    "ue5.GWorld",
    "ue5.GObjects",
    "ue5.FNamePool",
    "ue5.GameTick",
    "ue5.framework",
    "ue5.world",
    "ue5.names",
    "ue5.objects",
    "ue5.actors",
    "ue5.functions",
    "ue5.ahud",
    "ue5.streaming-source",
    "ue5.assets",
    "ue5.ftext",
    "ue5.object-find",
    "ue5.process-event",
    "ue5.actor-process-event",
    "ue5.outbound-bit-count-probe",
    "ue5-names-layout-v1",
    "ue5-actors-reflection-v1",
    "ue5-functions-reflection-v1",
    "ue5-ahud-reflection-v1",
    "ue5-streaming-source-layout-v1",
    "ue5-assets-abi-v1",
    "ue5-ftext-layout-v1",
    "ue5-static-find-object-abi-v1",
    "ue5-process-event-abi-v1",
    "ue5-actor-process-event-abi-v1",
    "ue5.AssetRegistry.GetDerivedClassNames",
    "ue5.FMemory.Free",
    "ue5.FTextData.GetDisplayString",
    "ue5.FTextDataStringTableEntry.GetSharedDisplayString",
    "ue5.FStringTableReference.GetSharedDisplayString",
    "ue5.StringTableRegistry",
    "ue5.StaticFindObject",
    "ue5.StaticFindObjectImplementation",
    "ue5.ProcessEvent",
    "ue5.ProcessEvent.Arguments",
    "ue5.ProcessEvent.Frame",
    "ue5.ProcessEvent.OutParms",
    "ue5.ProcessEvent.Dispatch",
    "ue5.UFunction.Invoke",
    "ue5.AActorProcessEvent",
    "ue5-streaming-source",
    "ue5-outbound-bit-count",
};

}  // namespace ue
ABC_NAMESPACE_END
