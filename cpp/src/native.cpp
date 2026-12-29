#include "native.hpp"

namespace rutis::detail {
bool Mailbox::post(Cleanup message) {
    std::lock_guard lock(mutex);
    if (closed) return false;
    messages.push_back(std::move(message));
    wake.notify_all();
    return true;
}

void Mailbox::sync(Cleanup message) {
    if (local()) { message(); return; }
    std::atomic_bool done{false};
    std::exception_ptr error;
    if (!post([&] {
        try { message(); } catch (...) { error=std::current_exception(); }
        done=true;
    })) throw std::runtime_error("plugin context expired");
    await(done);
    if (error) std::rethrow_exception(error);
}

bool Mailbox::await(const std::atomic_bool& done,std::chrono::milliseconds timeout) {
#ifdef RUTIS_FTLC_FIBERS
    if (on_fiber()) return fiber_await(done,closed,timeout);
#endif
    std::unique_lock lock(mutex);
    auto ready=[&] { return done.load() || closed; };
    if (!timeout.count()) wake.wait(lock,ready);
    else if (!wake.wait_for(lock,timeout,ready)) return false;
    if (!done.load()) throw std::runtime_error("plugin context expired");
    return true;
}

bool Mailbox::pump(std::chrono::milliseconds wait) {
    Cleanup message;
    {
        std::unique_lock lock(mutex);
        if (messages.empty() && wait.count()>0)
            wake.wait_for(lock,wait,[&]{ return closed || !messages.empty(); });
        if (messages.empty()) return false;
        message=std::move(messages.front());
        messages.pop_front();
    }
    message();
    notify();
    return true;
}
void Mailbox::wait_for_work(std::chrono::milliseconds wait) {
    std::unique_lock lock(mutex);
    wake.wait_for(lock,wait,[&]{return closed || !messages.empty();});
}
void Mailbox::notify() {
#ifdef RUTIS_FTLC_FIBERS
    fiber_wake();
#endif
    std::lock_guard lock(mutex);
    wake.notify_all();
}

bool Mailbox::close() {
    std::lock_guard lock(mutex);
    if (!messages.empty()) return false;
    closed=true;
#ifdef RUTIS_FTLC_FIBERS
    fiber_wake();
#endif
    wake.notify_all();
    return true;
}

#ifndef RUTIS_FTLC_FIBERS
struct Workers::State {
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<Cleanup> jobs;
    struct Lane {
        std::thread thread;
        bool finished=false; // guarded by mutex
    };
    std::vector<std::shared_ptr<Lane>> lanes;
    size_t idle=0, count=0;
    bool closing=false;

    void run(Lane& lane) {
        std::unique_lock lock(mutex);
        for (;;) {
            if (jobs.empty()) {
                if (closing || idle>=4) {
                    --count;
                    lane.finished=true;
                    if (closing) ready.notify_all();
                    return;
                }
                ++idle;
                ready.wait(lock,[&]{return closing || !jobs.empty();});
                --idle;
                continue;
            }
            auto work=std::move(jobs.front());
            jobs.pop_front();
            lock.unlock();
            work();
            work={};
            lock.lock();
        }
    }
};
Workers::Workers() : state(std::make_shared<State>()) {}
Workers::~Workers() {
    // Join normal workers before the host unloads code or starts CRT
    // teardown. An abandoned, non-cooperative generation still owns its
    // state and cannot hang shutdown.
    std::unique_lock lock(state->mutex);
    state->closing=true;
    state->ready.notify_all();
    state->ready.wait_for(lock,std::chrono::milliseconds(100),[&]{return state->count==0;});
    auto lanes=std::move(state->lanes);
    for (auto& lane : lanes)
        if (!lane->finished) lane->thread.detach();
    lock.unlock();
    for (auto& lane : lanes)
        if (lane->thread.joinable()) lane->thread.join();
}
void Workers::submit(Cleanup job) {
    std::lock_guard lock(state->mutex);
    // Limit physical threads even if a large independent graph is loaded.
#ifndef RUTIS_THREAD_LIMIT
#define RUTIS_THREAD_LIMIT 64
#endif
    if (state->jobs.size()>=state->idle && state->count<RUTIS_THREAD_LIMIT) {
        std::erase_if(state->lanes,[](auto& lane) {
            if (!lane->finished) return false;
            lane->thread.join();
            return true;
        });
        auto lane=std::make_shared<State::Lane>();
        state->lanes.push_back(lane);
        try { lane->thread=std::thread([s=state,lane]{s->run(*lane);}); }
        catch (...) { state->lanes.pop_back(); throw; }
        ++state->count;
    }
    state->jobs.push_back(std::move(job));
    state->ready.notify_one();
}

#endif

// A check-only Host has no live graph and never enters apply. Validate
// independent native configurations concurrently with a finite probe limit.
void check_native(const std::vector<Plugin>& plugins) {
    Workers workers;
    auto box=std::make_shared<Mailbox>();
    std::vector<std::shared_ptr<Core::Completion>> results;
    for (auto& p : plugins) if (!p.host_adapter && p.validate_config) {
        auto result=std::make_shared<Core::Completion>();
        results.push_back(result);
        workers.submit([box,result,fn=p.validate_config,config=p.config] {
            try { fn(config); }
            catch (const std::exception& e) { result->error=e.what(); }
            catch (...) { result->error="unknown exception"; }
            result->done=true;
            box->post([]{});
        });
    }
    auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(1);
    for (auto& result : results) {
        while (!result->done.load()) {
            if (std::chrono::steady_clock::now()>=deadline)
                throw std::runtime_error("native validation timed out");
            box->pump(std::chrono::milliseconds(1));
        }
        if (!result->error.empty()) throw std::runtime_error(result->error);
    }
}
} // namespace rutis::detail
