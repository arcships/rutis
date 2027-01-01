#pragma once
#include <memory>
#include <string>

namespace rutis::resident {
struct ModuleImage {
    virtual ~ModuleImage() = default;
    virtual void apply(void* frame) const = 0;
};

class Compiler {
public:
    Compiler();
    ~Compiler();
    std::unique_ptr<ModuleImage> module(const std::string& source);
private:
    struct Worker;
    std::unique_ptr<Worker> worker;
};
} // namespace rutis::resident
