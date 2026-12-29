#pragma once
#include <memory>
#include <string>

namespace rutis::resident {
struct Transform {
    virtual ~Transform() = default;
    virtual int eval(int x, int state) const = 0;
    virtual std::string suffix() const { return {}; }
};

class Compiler {
public:
    Compiler();
    ~Compiler();
    std::unique_ptr<Transform> module(const std::string& source,bool diagnostic=false);
    std::unique_ptr<Transform> compile(const std::string& source, bool diagnostic);
private:
    struct Worker;
    std::unique_ptr<Worker> worker;
};
} // namespace rutis::resident
