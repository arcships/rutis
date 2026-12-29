#pragma once
#include <rutis/host.hpp>
#include "session.hpp"
#include "local.hpp"
#include "network.hpp"
#include <deque>
#include <utility>

namespace rutis {
namespace detail {
namespace fs = std::filesystem;
using Labels = std::map<std::string,std::string>;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Key = std::pair<Session*,std::string>;
inline const std::string builtin = "\1rutis";
std::string state(State);
Json read(const fs::path& file, const RuntimeRegistry&);
struct Runtime {
    RuntimeCommand command;
    std::shared_ptr<NativeModule> module;
    unsigned long pid = 0;
    uint64_t version = 0;
    Session* session = nullptr;
    std::string policy;
    Names rows;
    Clock::time_point started = Clock::now(), retry = Clock::time_point::max();
    std::chrono::seconds delay{1};
    std::deque<Clock::time_point> attempts;
    void down();
};
void bind_runtime(Plugin&,const Runtime&,const std::string& identity);
struct Instance {
    std::string group, parent;
};
struct Descriptor {
    std::shared_ptr<Runtime> runtime;
    std::string entry;
    Json schema, scope;
    Labels isolate;
    Names inject, wire_inject;
    std::string row;
};
struct Source {
    std::string identity, entry;
    Json schema;
    std::vector<fs::path> files;
    std::shared_ptr<Runtime> runtime;
};
struct Peer {
    LocalConnection link;
    std::unique_ptr<Session> session;
};
struct Connection {
    std::string address,listener,token;
    bool operator==(const Connection&) const = default;
};
struct RemoteRow {
    std::string id,route,entry;
    Json row,scope;
    Labels labels;
};
struct Imported {
    std::string owner;
    uint64_t version=0;
    Json shape;
    std::shared_ptr<Json> target;
    Names via;
    bool projected=false;
};
struct Hosted {
    std::string id,entry;
    Source source;
    Json config;
    unsigned generation=0;
    bool reported=false;
};
struct Link {
    unsigned index=0;
    std::string route;
    Connection config;
    std::shared_ptr<Runtime> runtime;
    Clock::time_point since=Clock::now();
    uint64_t offers=0,version=0;
    Names families,unloaded,retired;
    std::map<std::string,uint64_t> epochs,exported;
    std::map<std::string,Imported> imports;
    std::map<std::string,Json> schemas;
    std::map<std::string,Hosted> hosted;
    std::map<std::string,Source> catalog;
    std::map<std::string,std::string> announced;
    std::map<std::string,Clock::time_point> unused;
    uint64_t listener_seq=0;
    // Two generations coexist until the controller commits or discards
    // its candidate. Keys are session-private and never reused.
    bool latest(const Hosted& row) const {
        for (auto& [key,h] : hosted)
            if (h.id==row.id && h.generation>row.generation) return false;
        return true;
    }
};
struct Retry {
    Millis delay{500};
    Clock::time_point at{};
    std::string error;
};
struct Desired {
    std::map<std::string,Connection> routes;
    std::map<std::string,std::shared_ptr<net::Listener>> ports;
    std::vector<RemoteRow> remote;
    std::vector<Plugin> connected;
    Labels remote_errors;
    std::map<std::string,Source> sources;
    fs::path file;
    Json document;
    std::vector<Plugin> plugins;
    std::map<std::string,Labels> scopes;
    Names instances;
    Json report = Json::array();
    Json events = Json::object();
    bool metrics=false;
    std::set<Session*> sessions;
    std::map<uint64_t,std::shared_ptr<Runtime>> processes;
    std::vector<Plugin> available() const;
};
struct Live {
    Context ctx;
    Labels labels;
    Json scope;
    std::string definition;
    bool ending = false;
};
struct Slot {
    std::string row;
    Json methods;
    std::string handle;
    uint64_t version = 0;
};
struct Listener {
    Session* session;
    std::string id, row, name, kind, plugin;
    bool global;
    Host::Handler handler = {};
    unsigned serial=0;
    bool prepend=false,connection=false;
    std::string runtime={};
    std::function<bool()> enabled={};
};
struct SessionStore {
    References refs;
    std::map<unsigned,Peer> sessions;
    std::map<Key,Live> live;
    std::map<Key,Slot> slots;
    std::map<std::string,std::set<Key>> publications;
    std::map<Key,std::pair<Context,std::string>> leases;
    std::vector<Key> releases;
    std::vector<std::pair<Context,std::string>> failures;
    Millis call_timeout{0};
    unsigned pumping=0;
    void sweep_releases(const std::set<Session*>& keep,const std::function<bool(Session*)>& retained);
};
struct EventBus {
    std::vector<Listener> listeners;
    std::vector<Json> changes;
    std::map<std::string,Names> warned;
    Cleanup subscribe(Context,const std::string&,EventRoute,unsigned);
    void remove(unsigned id);
    void clear() { listeners.clear(); changes.clear(); warned.clear(); }
};
struct ProjectState {
    Desired current;
    Names local_services;
    std::map<std::string,Instance> instances;
    std::vector<fs::path> layers;
    Json counts = Json::object();
    const Desired* staging = nullptr;
    bool editing = false, changing = false;
    void clear() {
        current={};
        staging=nullptr;
        instances.clear();
        layers.clear();
        counts=Json::object();
    }
};
struct NodeDirectory {
    std::map<Session*,Link> links;
    std::map<std::string,std::unique_ptr<net::Attempt>> dialing;
    std::vector<std::unique_ptr<net::Attempt>> accepting;
    std::map<std::string,Retry> retry;
    bool remote_dirty=false;
    Json connections(const Desired& current) const;
    bool retained(Session* s) const;
    bool linked(Session* s) const {return s && s->remote && s->supports("node");}
};
} // namespace detail

using namespace detail;
struct Host::Impl {
    SessionStore wire_state;
    EventBus bus;
    ProjectState project_state;
    NodeDirectory nodes;
    std::vector<Plugin> native;
    RuntimeRegistry registry;
    unsigned serial=0;
    bool checking=false;
    void publish_rows();
    Core core;

    void configure(Desired&,const Json&);
    void network();
    void attach(net::Result);
    void detach(Session*);
    void disconnected(const std::string&,const std::string&);
    Service imported_service(Session&,const std::string&,Imported);
    void plan_links(Desired&);
    void sync_links();
    void commit_hosted(Session&);
    void publish_link(Session&,Link&);
    Json incoming(Session&,const std::string&,const Json&);
    Json linked_event(Session&,const Json&);
    void prune(const std::set<Session*>& keep);
    bool visible(const Listener&) const;

    explicit Impl(std::vector<Plugin> plugins, RuntimeRegistry adapters, std::shared_ptr<Executor> executor);
    void pump(Millis timeout);
    void settle();
    void supervise();
    Session& connect(Runtime& runtime);
    void service(Session&, const Json&);
    Json event(Session*, const Json&);
    void instance(std::string group, const std::string& id, std::string parent, bool close);
    Json dispatch(Session&, const std::string& target, const std::string& method, const Json& args);
    void apply(const Descriptor&, Context, const Json&);
    Source describe(const std::string& name, const std::string& id, const Json& settings,
                    const fs::path& base, const std::string& lang, const std::string& entry,
                    const std::string& host, bool refresh,
                    std::map<std::string,std::shared_ptr<Runtime>>& candidates);
    Desired prepare(const fs::path& file, const Names& refresh, const Json& doc);
    void update(const fs::path& file, const Names& refresh, const Json& doc, bool persist, const Cleanup& accept = {});
    Json manage(const std::string& method, const Json& args);
    void shutdown();
};
} // namespace rutis
