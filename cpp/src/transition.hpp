#pragma once

// Side-effect-free decisions at host linearization points. Keep expressions
// in the subset read by cpp/verification/refinement.py. The data used to
// construct each observation stays in its owner (session, row or module).
namespace rutis::transition {
constexpr bool deliver(bool open,bool pending) { return open && pending; }
constexpr bool late(bool open,bool tombstone) { return open && tombstone; }
constexpr bool stage(bool live,bool running,bool queued) { return live && !running && !queued; }
constexpr bool start(bool busy) { return !busy; }
constexpr bool publish_graph(bool building,bool complete) { return building && complete; }
constexpr bool fire(bool active,bool cancelled) { return active && !cancelled; }
constexpr bool mismatch(bool framework,bool declared,bool different) {
    return !framework && declared && different;
}
constexpr bool matches(bool prefix,bool begins,bool exact) { return prefix ? begins : exact; }
constexpr bool live_key(bool current,bool ending) { return current && !ending; }
constexpr bool fresh(unsigned long long incoming,unsigned long long seen) { return incoming > seen; }
}
