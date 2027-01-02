#pragma once
#include <rutis/module.hpp>
#include <functional>
#include <filesystem>
#include <string>
namespace rutis::detail {
using Image = std::function<void(Module&)>;
Image rust_image(const std::filesystem::path& path);
Image compile_module(const std::string& source,const std::string& key);
const char* module_backend();
}
