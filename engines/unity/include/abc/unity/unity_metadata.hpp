#pragma once
#include <abc/unity/il2cpp.hpp>
#include <abc/hook_manager.hpp>

#include <abc/brand_abi_aliases.hpp>

ABC_NAMESPACE_BEGIN
namespace unity {



// Internal implementation; the adapter validates generation and Game admission.
abi::StatusV1 ResolveUnityMetadataMethod(
    const abi::UnityMethodRequestV1* request, abi::UnityMethodResultV1* result);
abi::StatusV1 ResolveUnityMetadataMethod(
    const abi::UnityMethodRequestV1* request, abi::UnityMethodResultV1* result, HookManager* hooks);
abi::StatusV1 ResolveUnityMetadataMethodHandle(
    const abi::UnityMethodRequestV1* request, abi::UnityMethodResultV1* result,
    const il2cpp::MethodInfo** selected, HookManager* hooks = nullptr);
abi::StatusV1 ResolveUnityMetadataInstanceField(
    const abi::UnityFieldRequestV1* request, abi::UnityFieldResultV1* result);

} // namespace unity
ABC_NAMESPACE_END
