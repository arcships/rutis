#include "session.hpp"
#include <algorithm>

namespace rutis {
void WaitGraph::remove(const std::string& id) {
    std::erase_if(hops_,[&](auto& item){return item.id==id;});
}

void WaitGraph::add(const std::string& tag,const std::string& id,
                    const std::vector<std::string>& path,bool stacked,bool reentrant,bool entry) {
    // A call can only introduce a cycle containing itself. Keep the old
    // graph untouched until this candidate passes the check.
    Hop candidate{tag,id,path,stacked,reentrant,entry};
    if (hops_.empty()) { hops_.push_back(std::move(candidate)); return; }
    size_t last=hops_.size();
    auto at=[&](size_t i)->const Hop& {return i==last ? candidate : hops_[i];};
    std::map<std::string,size_t> index;
    std::map<std::string,std::vector<size_t>> into,out;
    for (size_t i=0;i<=last;++i) {
        auto& hop=at(i);
        index[hop.id]=i;
        into[hop.destination].push_back(i);
        if (!hop.entry && !hop.path.empty()) {
            auto& origin=hop.path.back();
            out[origin.substr(0,origin.find('/')+1)].push_back(i);
        }
    }
    std::vector<std::vector<size_t>> edges(last+1);
    std::vector<char> started(last+1);
    for (size_t i=0;i<=last;++i) {
        auto& hop=at(i);
        if (hop.entry || hop.path.empty()) continue;
        for (auto it=hop.path.rbegin();it!=hop.path.rend();++it) {
            auto parent=index.find(*it);
            if (parent==index.end()) continue;
            auto n=parent->second;
            if (hop.path.back().starts_with(at(n).destination)) started[n]=1;
            edges[n].push_back(i);
            if (at(n).entry) break;
        }
    }
    for (auto& [destination,incoming] : into) {
        auto& profile=at(incoming.front());
        if (!profile.stacked) continue;
        auto& outgoing=out[destination];
        Names origins;
        if (!profile.reentrant)
            for (auto i : outgoing) origins.insert(at(i).path.back());
        auto top=last+1;
        for (auto it=incoming.rbegin();it!=incoming.rend();++it) {
            auto i=*it;
            auto& hop=at(i);
            // A stacked runtime must finish newer work before older work.
            if (top<=last) edges[i].push_back(top);
            if (started[i]) top=i;
            if (hop.entry || started[i] || origins.empty()) continue;
            // Non-reentrant runtimes defer unrelated work only. A callback
            // on the waiting stack can still run on that same stack.
            bool related=false;
            for (auto& parent : hop.path) if (origins.contains(parent)) related=true;
            if (!related) for (auto j : outgoing) if (j!=i) edges[i].push_back(j);
        }
    }
    std::vector<size_t> stack{last},from(last+1,last+1);
    while (!stack.empty()) {
        auto i=stack.back();
        stack.pop_back();
        for (auto j : edges[i]) {
            if (j==last) {
                auto cycle=id;
                for (auto n=i;n!=last;n=from[n]) cycle=at(n).id+" -> "+cycle;
                throw RemoteError({{"name","SyncWaitCycle"},{"message",id+" -> "+cycle}});
            }
            if (from[j]>last) { from[j]=i; stack.push_back(j); }
        }
    }
    hops_.push_back(std::move(candidate));
}
} // namespace rutis
