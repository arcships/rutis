// Independent, finite observer of the four native protocols. No TLC input.
// Actual host decisions come from transition.hpp. The small sets, queues
// and ghost fields below are abstractions, not the host or its scheduler.
#include "../src/transition.hpp"
#include <array>
#include <deque>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>

namespace rules = rutis::transition;
namespace {
template<class State>
std::string key(const State& s) {
    std::string result;
    for (int x : s) {
        if (x<0 || x>255) throw std::runtime_error("state field outside byte domain");
        result += "0123456789abcdef"[x/16];
        result += "0123456789abcdef"[x%16];
    }
    return result;
}
template<class State, class Step>
void explore(const char* model, std::set<State> roots, Step step) {
    std::deque<State> work(roots.begin(),roots.end());
    for (auto& s : roots) std::cout<<model<<" I "<<key(s)<<'\n';
    while (!work.empty()) {
        State s=work.front();
        work.pop_front();
        auto source=key(s);
        step(s,[&](State next) {
            std::cout<<model<<" E "<<source<<' '<<key(next)<<'\n';
            if (roots.insert(next).second) work.push_back(next);
        });
        if (roots.size()>100000) throw std::runtime_error("observer exceeded state bound");
    }
}
void calls() {
    // One terminal reply, one cancellation record and one completion.
    using S=std::array<int,7>;
    enum {pending,tombstone,open,callback,settled,replied,released};
    enum {idle,running,done,threw};
    explore<S>("CallCompletion",{{1,0,1,idle,0,0,0}},[](S s,auto emit) {
        if (rules::deliver(s[open],s[pending])) {
            auto n=s;
            n[pending]=0;
            n[callback]=running;
            ++n[settled];
            auto cancel=n;
            cancel[tombstone]=1;
            emit(cancel);
            n[replied]=n[released]=1;
            emit(n);
        }
        if (rules::late(s[open],s[tombstone])) {
            auto n=s;
            n[tombstone]=0;
            emit(n); // acknowledgement
            n[replied]=n[released]=1;
            emit(n);
        }
        if (s[open]) {
            auto n=s;
            n[open]=n[pending]=n[tombstone]=0;
            if (s[pending]) {n[callback]=running; ++n[settled];}
            emit(n);
        } else if (s[callback]!=running) emit(s);
        if (s[callback]==running) {
            s[callback]=done; emit(s);
            s[callback]=threw; emit(s);
        }
    });
}
void transaction() {
    using S=std::array<int,10>;
    enum {phase,busy,started,cancelled,durable,staged,applied,version,cleaned,sibling};
    enum {live,preparing,checked,failed,published};
    explore<S>("NativeTransaction",{{live,0,0,0,0,0,0,1,0,0}},[](S s,auto emit) {
        for (int bit : {1,2}) {
            if (s[phase]==live && !(s[started]&bit)) {
                auto n=s;
                n[started]|=bit; n[busy]|=bit; emit(n);
            }
            if (!(s[busy]&bit)) continue;
            if (!(s[cancelled]&bit)) { auto n=s; n[cancelled]|=bit; emit(n); }
            auto n=s;
            n[busy]&=~bit; n[applied]|=bit; n[durable]|=bit; emit(n);
        }
        // The observed busy set contains both running and queued work.
        if (rules::stage(s[phase]==live,s[busy]!=0,false)) {
            auto n=s; n[staged]=s[durable]; n[phase]=preparing; emit(n);
        }
        if (s[phase]==preparing || s[phase]==checked) {
            auto n=s; n[phase]=failed; n[staged]=0; emit(n);
            n=s;
            if (s[phase]==preparing) n[phase]=checked;
            else {n[phase]=published; n[version]=2; n[durable]=s[staged];}
            emit(n);
        }
        if (s[phase]==published && !s[cleaned]) {auto n=s; n[cleaned]=1; emit(n);}
        if (s[phase]>=failed) emit(s);
        if (!s[sibling]) {s[sibling]=1; emit(s);}
    });
}
void reload() {
    using S=std::array<int,8>;
    enum {top,current,pending,resident,rejected,first};
    explore<S>("ModuleReload",{{1,1,0,1,0,0,0,0}},[](S s,auto emit) {
        int pinned=0;
        for (int i=first;i<first+3;++i) {
            auto n=s;
            if (rules::start(s[i]!=0)) n[i]=s[current];
            else {pinned|=1<<(s[i]-1); n[i]=0;}
            emit(n);
        }
        if (s[pending]) {
            auto n=s;
            n[pending]=0;
            auto failure=n;
            failure[rejected]|=1<<(s[pending]-1); emit(failure);
            n[current]=s[pending]; emit(n);
        } else if (s[top]<4) {
            auto n=s;
            n[pending]=++n[top]; n[resident]|=1<<(n[top]-1); emit(n);
        }
        for (int i=1;i<=4;++i) {
            int mask=1<<(i-1);
            if ((s[resident]&mask) && !(pinned&mask) && i!=s[current] && i!=s[pending]) {
                auto n=s; n[resident]&=~mask; emit(n);
            }
        }
    });
}
void migration() {
    using S=std::array<int,11>;
    enum {phase,active,bad,reader,seen,links,pending=8};
    enum {idle,build,aborted,done};
    std::set<S> roots;
    for (int a=1;a<=3;++a) for (int b=1;b<=3;++b) for (int c=1;c<=3;++c)
        roots.insert({idle,1,0,0,0,a,b,c,0,0,0});
    explore<S>("GraphMigration",roots,[](S s,auto emit) {
        if (s[phase]==idle) {auto n=s; n[phase]=build; emit(n);}
        if (!s[reader]) {auto n=s; n[reader]=s[active]; emit(n);}
        int count=0;
        for (int i=0;i<3;++i) {
            if (s[pending+i]) ++count;
            else if (s[phase]==build) {auto n=s; n[pending+i]=s[links+i]; emit(n);}
            if (s[reader] && !(s[seen]&(1<<i))) {auto n=s; n[seen]|=1<<i; emit(n);}
        }
        if (rules::publish_graph(s[phase]==build,count==3)) {
            auto n=s; n[active]=2; n[phase]=done; emit(n);
        }
        if (s[phase]==build) {
            auto n=s; n[phase]=aborted; n[bad]=1;
            n[8]=n[9]=n[10]=0; emit(n);
        }
        if (s[phase]>=aborted && s[seen]==7) emit(s);
    });
}
} // namespace

int main() {
    calls();
    transaction();
    reload();
    migration();
    return std::cout ? 0 : 1;
}
