#pragma once

#include <abc/brand_config.hpp>
#include "abc/plugin_scope.hpp"
#include <abc/services_brand_config.hpp>
#include <abc/brand_abi_aliases.hpp>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

ABC_NAMESPACE_BEGIN
class McpService final {
public:
    using Dispatcher = std::function<bool(const std::shared_ptr<PluginScope>&,std::uint32_t,std::function<void()>)>;
    using Callback = std::function<void(abi::GenerationHandleV1,std::string_view)>;
    explicit McpService(Dispatcher dispatcher);
    ~McpService();
    McpService(const McpService&) = delete;
    McpService& operator=(const McpService&) = delete;
    [[nodiscard]] bool Start() noexcept;
    void Stop() noexcept;
    [[nodiscard]] abi::StatusV1 Register(const std::shared_ptr<PluginScope>& scope,const abi::McpToolSpecV1& spec,Callback callback,abi::GenerationHandleV1* handle);
    [[nodiscard]] abi::StatusV1 Release(const std::shared_ptr<PluginScope>& scope,abi::GenerationHandleV1 handle);
    [[nodiscard]] abi::StatusV1 Complete(const std::shared_ptr<PluginScope>& scope,abi::GenerationHandleV1 request,std::string_view result_json);
    [[nodiscard]] abi::StatusV1 RequestActive(const std::shared_ptr<PluginScope>& scope,abi::GenerationHandleV1 request,std::int32_t* active) const;
    [[nodiscard]] std::size_t ToolCount() const;
    [[nodiscard]] std::string Endpoint() const;
private:
    class Impl;
    std::shared_ptr<Impl> impl_;
};
ABC_NAMESPACE_END
