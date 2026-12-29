#pragma once
#include <rutis/core.hpp>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace rutis::detail {
// Workers only hold the mailbox and their own generation. The owner is the
// sole reader of the graph and the sole consumer of posted continuations.
class Mailbox {
    const std::thread::id owner = std::this_thread::get_id();
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Cleanup> messages;
    std::atomic_bool closed{false};
public:
    bool local() const { return owner==std::this_thread::get_id(); }
    bool post(Cleanup message);
    // A worker can borrow stack storage until this rendezvous returns.
    // Closing cancels undelivered requests, never a running request.
    void sync(Cleanup message);
    bool await(const std::atomic_bool& done,std::chrono::milliseconds timeout={});
    bool pump(std::chrono::milliseconds wait);
    void wait_for_work(std::chrono::milliseconds wait);
    void notify();
    bool close();
};

// A blocked job does not reserve the only worker. Workers are reused across
// generations. Idle threads exit on close, busy threads own no graph data.
#ifdef RUTIS_FTLC_FIBERS
bool on_fiber();
void fiber_configure(const std::atomic_bool* flag,const Plugin* plugin);
bool fiber_await(const std::atomic_bool& done,const std::atomic_bool& closed,
                 std::chrono::milliseconds timeout);
void fiber_wake();
#ifdef RUTIS_FTLC_AUTO
void fiber_io_wake();
#endif
#endif
class Workers final : public Executor {
    struct State;
    std::shared_ptr<State> state;
public:
    Workers();
    ~Workers();
    void submit(Cleanup job) override;
};
void check_native(const std::vector<Plugin>& plugins);
} // namespace rutis::detail
