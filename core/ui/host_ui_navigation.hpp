#pragma once

#include <abc/brand_config.hpp>

struct ImRect;

ABC_NAMESPACE_BEGIN

// Published by the shell before the plugin draw pass of the same frame.
void SetHostUiNavigationBounds(const ImRect& bounds) noexcept;

ABC_NAMESPACE_END
