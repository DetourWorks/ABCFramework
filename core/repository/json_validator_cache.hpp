#pragma once

#include <abc/brand_config.hpp>

#include <nlohmann/json-schema.hpp>
#include <nlohmann/json.hpp>

#include <cstddef>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>

ABC_NAMESPACE_BEGIN
namespace detail {

// Namespace-scope storage preserves lazy construction without a guarded local
// static. MSVC call_once uses InitOnceBeginInitialize/InitOnceComplete, not TLS.
class JsonValidatorCache final {
public:
    constexpr JsonValidatorCache() noexcept = default;
    ~JsonValidatorCache() {
        if (validator_ != nullptr) std::destroy_at(validator_);
    }
    JsonValidatorCache(const JsonValidatorCache&) = delete;
    JsonValidatorCache& operator=(const JsonValidatorCache&) = delete;

    [[nodiscard]] const nlohmann::json_schema::json_validator& Get(
        std::string_view schema_json) {
        std::call_once(once_, [this, schema_json] {
            auto schema = nlohmann::json::parse(schema_json.begin(), schema_json.end());
            // Publish only after construction succeeds; call_once retries after
            // an exception, matching the original lazy validator contract.
            validator_ = ::new (static_cast<void*>(storage_))
                nlohmann::json_schema::json_validator(std::move(schema));
        });
        return *validator_;
    }

private:
    std::once_flag once_;
    alignas(nlohmann::json_schema::json_validator)
        std::byte storage_[sizeof(nlohmann::json_schema::json_validator)]{};
    nlohmann::json_schema::json_validator* validator_{};
};

}  // namespace detail
ABC_NAMESPACE_END
