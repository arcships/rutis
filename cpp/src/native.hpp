#pragma once
#include <rutis/core.hpp>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace rutis::detail {
class Mailbox;
struct ServiceProbe {
    static std::weak_ptr<Executor> bound(const Context&,const std::string&);
};
// An interpreter blocked on a synchronous service call may still service
// data-only requests for its own live objects. Never dispatch service jobs here.
struct WaitPort {
    static thread_local WaitPort* active;
    std::atomic_bool pending=false;
    virtual void listening(Mailbox*)=0;
    virtual void service_one()=0;
    virtual ~WaitPort()=default;
};
// Workers only hold the mailbox and their own generation. The owner is the
// sole reader of the graph and the sole consumer of posted continuations.
class Mailbox {
    const std::thread::id owner = std::this_thread::get_id();
    std::mutex mutex;
    // Posting work wakes the owner only. Awaiters need a completed message
    // or a data-port notification, not a wakeup on every enqueue.
    std::condition_variable posted,wake;
    struct Message {Cleanup work;bool signal;};
    std::deque<Message> messages;
    std::atomic_bool closed{false};
public:
    bool local() const { return owner==std::this_thread::get_id(); }
    bool post(Cleanup message,bool signal=true);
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
