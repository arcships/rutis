#pragma once
#include <rutis/value.hpp>
namespace rutis {
struct ConfigResult {
    Json config;
    std::vector<std::string> errors, warnings;
};
// Ordered patch layers (arrays or {name,patches}). Returns rows, per-field
// origins and skipped patches. Never evaluates expressions or changes input.
Json compose_patches(const Json& layers);
ConfigResult check_config(const Json& schema, Json config);
} // namespace rutis
