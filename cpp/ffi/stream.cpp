#include "application.hpp"

namespace rutis::ffi {
void Watch::terminal(const std::string& outcome,Json error) {
    if (ended) return;
    Json frame={{"type","end"},{"outcome",outcome},{"seq",seq++}};
    if (!error.is_null()) frame["error"]=std::move(error);
    frames.push_back(std::move(frame));
    ended=true;
    changed.notify_all();
}
void Watch::finish(const std::string& outcome,Json error) {
    std::lock_guard guard(mutex);
    terminal(abort && abort->cancelled?"cancelled":outcome,std::move(error));
}
void Watch::event(Json data) {
    std::lock_guard guard(mutex);
    if (ended) return;
    if (abort && abort->cancelled) {terminal("cancelled");return;}
    auto& kind=data.at("kind");
    auto key=kind=="loader_changed"?"loader":kind=="service_changed"?"services":kind=="fiber_status"?"fibers":"errors";
    if (!options.value(key,false)) return;
    if (frames.size()>=256) {
        terminal("errored",Fault(5002,"watch consumer fell behind").envelope());
        return;
    }
    frames.push_back({{"type","event"},{"seq",seq++},{"data",std::move(data)}});
    changed.notify_one();
}
std::optional<Json> Watch::next(uint64_t timeout) {
    std::unique_lock guard(mutex);
    auto deadline=until(timeout);
    while (frames.empty() && !exhausted) {
        if (abort && abort->cancelled) {terminal("cancelled");break;}
        if (Clock::now()>=deadline) throw Fault(4005,"watch receive timeout");
        changed.wait_until(guard,abort?std::min(deadline,Clock::now()+10ms):deadline);
    }
    if (frames.empty()) return {};
    auto next=std::move(frames.front());
    frames.pop_front();
    if (next.at("type")=="end") exhausted=true;
    return next;
}
namespace {
std::unique_ptr<RutisStream> make_stream(uint64_t id,const char* op,const char* input) {
    auto name=required(op);
    if (name!="host.watch") throw Fault(1004,"expected a stream operation");
    auto state=std::make_shared<Watch>();
    state->options=params(input);
    for (auto key : {"loader","services","fibers","errors"})
        if (state->options.contains(key)) (void)state->options.at(key).get<bool>();
    try {state->abort=token(state->options);}
    catch (const Fault& e) {
        if (e.code!=1005) throw;
        state->finish("cancelled");
    }
    auto stream=std::make_unique<RutisStream>();
    stream->state=state;
    find<Application>(id)->run([&](Application& app)->Json {app.watch(state);return nullptr;},true);
    return stream;
}
}
} // namespace rutis::ffi

using namespace rutis::ffi;
extern "C" {
RutisStream* rutis_stream_open(uint64_t host,const char* op,const char* input,RutisError** err) {
    return protect(err,(RutisStream*)nullptr,[&]{return make_stream(host,op,input).release();});
}
char* rutis_stream_next(RutisStream* s,uint64_t timeout,RutisError** err) {
    return protect(err,(char*)nullptr,[&]() -> char* {
        if (!s) invalid("null stream");
        auto frame=s->state->next(timeout);
        return frame?owned(frame->dump()):nullptr;
    });
}
void rutis_stream_free(RutisStream* s) {delete s;}
int32_t rutis_stream(uint64_t host,const char* op,const char* args,RutisStreamCallback cb,void* data,RutisError** err) {
    return protect(err,-1,[&]{
        if (!cb) invalid("missing stream callback");
        auto stream=make_stream(host,op,args);
        while (auto frame=stream->state->next(UINT64_MAX)) cb(frame->dump().c_str(),data);
        return 0;
    });
}
}
