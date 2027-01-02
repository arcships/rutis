#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace rutis {
// The launcher appends the connection address, endpoint ids and anchor.
struct RuntimeCommand {
    std::vector<std::string> argv;
    std::filesystem::path cwd, anchor;
    std::string endpoint;
    std::string python_path;
    std::string host = "host";
    bool replaceable_image = false;
    // Explicit opt-in by the application. A project file cannot request stdin.
    bool debug = false, terminal = false;
    // Debugger argv, followed by the staged image path, "--" and the runtime arguments.
    std::vector<std::string> debugger = {};
};
} // namespace rutis
