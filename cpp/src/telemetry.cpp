#include "telemetry.hpp"

namespace rutis::detail {
namespace {
constexpr uint64_t bounds[]={100000,500000,1000000,5000000,10000000,50000000,100000000,500000000,UINT64_MAX};
constexpr const char* codes[]={"ok","error","cancelled","timeout","unknown"};
constexpr const char* phases[]={"Listener","Admission","Selection","Lookup","Apply","Cleanup","Listener"};
constexpr const char* labels[]={"unknown","event.dispatch.admission","event.dispatch.selection",
    "service.call.lookup","fiber.lifecycle.apply","fiber.lifecycle.cleanup","event.dispatch.remote_listener"};
Json describe(unsigned i) {
    return {{"operation",i==3?"ServiceCall":i==4||i==5?"FiberLifecycle":"EventDispatch"},
            {"phase",phases[i<7?i:0]},{"code_site",i<7?i:0x10000000u+i-7}};
}
}
Recorder::Recorder(bool sample,bool map) : sample_(sample),map_(map) {}
unsigned Recorder::site(SourceSite where) {
    if (!map_ || !where.file || !*where.file || !where.line) return 0;
    std::lock_guard guard(mutex_);
    for (unsigned i=0;i<locations_.size();++i) {
        const auto& at=locations_[i];
        if (at.line==where.line && at.column==where.column && at.file==where.file) return 7+i;
    }
    if (locations_.size()>=site_limit || std::char_traits<char>::length(where.file)>4096) return 0;
    locations_.push_back({where.file,where.line,where.column});
    return 6+static_cast<unsigned>(locations_.size());
}
void Recorder::count(Phase phase) {
    auto& row=rows_[static_cast<unsigned>(phase)];
    std::lock_guard guard(mutex_);
    row.used=true;
    ++row.counts[0];
}
void Recorder::enter() {
    std::lock_guard guard(mutex_);
    ++active_;
}
void Recorder::record(Phase phase,unsigned id,Outcome outcome,uint64_t ns) {
    std::lock_guard guard(mutex_);
    if (phase==Phase::listener) --active_;
    Row& row=rows_[id];
    row.used=true;
    ++row.counts[static_cast<unsigned>(outcome)];
    unsigned b=0;
    while (ns>bounds[b]) ++b;
    ++row.buckets[b];
    if (!sample_) return;
    samples_[head_]={id,outcome,ns};
    head_=(head_+1)%sample_limit;
    if (count_<sample_limit) ++count_;
}
Json Recorder::snapshot() const {
    Json rows=Json::array(),samples=Json::array();
    std::lock_guard guard(mutex_);
    for (unsigned i=0;i<7+locations_.size();++i) {
        const auto& row=rows_[i];
        if (!row.used) continue;
        auto item=describe(i);
        for (unsigned j=0;j<5;++j) item[codes[j]]=row.counts[j];
        Json times=Json::array();
        for (auto count : row.buckets) times.push_back(count);
        item["buckets"]=std::move(times);
        rows.push_back(std::move(item));
    }
    for (unsigned i=0;i<count_;++i) {
        const auto& s=samples_[(head_+sample_limit-count_+i)%sample_limit];
        auto item=describe(s.site);
        item["outcome"]=codes[static_cast<unsigned>(s.outcome)];
        item["elapsed_ns"]=s.elapsed;
        samples.push_back(std::move(item));
    }
    return {{"mode",sample_?"sampled":"metrics"},{"active_listeners",active_},{"rows",rows},{"samples",samples}};
}
Json Recorder::sites() const {
    Json entries=Json::array();
    std::lock_guard guard(mutex_);
    for (unsigned i=1;i<=6;++i)
        entries.push_back({{"code_site",i},{"name",labels[i]},{"file",nullptr},{"line",0},{"column",0}});
    for (unsigned i=0;i<locations_.size();++i) {
        auto& item=locations_[i];
        entries.push_back({{"code_site",0x10000000u+i},{"name","event.dispatch.listener"},
                           {"file",item.file},{"line",item.line},{"column",item.column}});
    }
    return entries;
}
Measure::Measure(const std::shared_ptr<Recorder>& recorder,Phase phase,unsigned site)
    : recorder_(recorder),phase_(phase),site_(phase==Phase::listener?site:static_cast<unsigned>(phase)) {
    if (!recorder_) return;
    exceptions_=std::uncaught_exceptions();
    start_=std::chrono::steady_clock::now();
    if (phase==Phase::listener) recorder_->enter();
}
Measure::~Measure() {
    if (recorder_) end(std::uncaught_exceptions()>exceptions_?Outcome::error:Outcome::ok);
}
void Measure::end(Outcome outcome) {
    if (!recorder_) return;
    auto dt=std::chrono::steady_clock::now()-start_;
    recorder_->record(phase_,site_,outcome,std::chrono::duration_cast<std::chrono::nanoseconds>(dt).count());
    recorder_.reset();
}
} // namespace rutis::detail
