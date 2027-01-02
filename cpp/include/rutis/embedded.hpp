#pragma once
#include <rutis/runtime.hpp>

namespace rutis {
// Optional rutis::embedded target. Only for trusted packages.
void add_embedded_packages(RuntimeRegistry&);

// Move an object/array tree or ASCII text into a stable, read-only C++ view.
// Embedded runtimes also expose live mutable views of their own containers.
Value view(Value source);
Value view_get(const Value& handle,const Value& key);
void view_set(const Value& handle,const Value& key,const Value& value);
// One owner-side operation. All operands and the sum must be safe integers.
int64_t view_add(const Value& handle,const Value& key,int64_t delta=1);
size_t view_size(const Value& handle);
std::string view_text(const Value& handle);
}
