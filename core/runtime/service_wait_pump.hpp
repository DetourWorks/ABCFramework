#pragma once

#include <abc/brand_config.hpp>
#include <functional>
#include <stop_token>

ABC_NAMESPACE_BEGIN
namespace detail {

// RuntimeSession can wait for both dispatcher work and graph completion.
// Other WaitPump callers only provide a non-blocking poll function.
struct ServiceWaitPump {
    std::function<void(std::stop_token)> pump;
    void operator()() const { pump({}); }
};

}  // namespace detail
ABC_NAMESPACE_END
