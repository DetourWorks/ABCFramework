#pragma once

#include <abc/brand_config.hpp>

#include <abc/analyzer.hpp>

#include <stop_token>
#include <string>

ABC_NAMESPACE_BEGIN

std::wstring BuildPipeName(std::wstring_view prefix, unsigned long process_id);
void RunPipeServer(
    const Analyzer& analyzer,
    const std::wstring& pipe_name,
    std::stop_token stop_token);

ABC_NAMESPACE_END
