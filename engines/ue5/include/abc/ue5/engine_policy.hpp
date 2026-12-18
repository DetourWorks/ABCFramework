#pragma once
#include <abc/ue5/symbol_resolver.hpp>
ABC_NAMESPACE_BEGIN
namespace ue5 {
// Native products may retain a stricter instruction/layout contract. The
// engine default uses only the supplied Profile and resolved evidence.
struct Ue5EnginePolicy {
    FeatureLayoutValidatorRegistry::Validator process_event;
    FeatureLayoutValidatorRegistry::Validator actor_process_event;
    FeatureLayoutValidatorRegistry::Validator object_lookup;
    FeatureLayoutValidatorRegistry::Validator ftext;
};
enum class Ue5FTextReadPolicy { ProfileDefined, LegacyName32 };
}
ABC_NAMESPACE_END
