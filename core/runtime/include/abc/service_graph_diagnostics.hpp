#pragma once

#include <abc/brand_config.hpp>

#include "abc/service_graph.hpp"

#include <string>

ABC_NAMESPACE_BEGIN

[[nodiscard]] std::string SerializeServiceGraphSnapshotJson(
    const ServiceGraphSnapshot& snapshot);

ABC_NAMESPACE_END
