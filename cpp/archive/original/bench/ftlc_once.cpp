// Reference path for ftlc_iteration.py. Link the exact same transform into
// a new host and verify two ordinary service calls before exiting.
#include <rutis/host.hpp>
#include "service.hpp"
#include <iostream>
#include "edited.inc"

using namespace rutis;
struct Linked final : resident::Transform {
    int eval(int x, int state) const override { return transform(x,state); }
};

int main() {
    resident::Slot slot;
    Host host({slot.plugin()});
    host.load("rutis.json");
    host.call("rutis/compute","step",Json::array({7}));
    std::shared_ptr<resident::Transform> next=std::make_shared<Linked>();
    slot.swap(next);
    auto a=host.call("rutis/compute","eval",Json::array({3}));
    auto b=host.call("rutis/compute","eval",Json::array({-2}));
    host.shutdown();
    std::cout << Json::array({a,b}).dump() << std::endl;
}
