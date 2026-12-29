#pragma once
#include <rutis/value.hpp>
namespace rutis {
struct Value::Fields {
    Object values;
    std::vector<std::string> order;
};
} // namespace rutis
