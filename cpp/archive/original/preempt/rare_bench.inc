#include "rare_abi.h"
VENDOR(vendor_intermittent) unsigned occasional(RareInput*);
VENDOR(vendor_intermittent) unsigned alias_occasional(RareInput*);
#ifdef RUTIS_FTLC_LEARN
extern "C" uint64_t rutis_import_stat(unsigned);
#endif
static void import_stats(Json& report) {
#ifdef RUTIS_FTLC_LEARN
    const char* fields[]={"direct","offloaded","promoted","quarantined","live","handoffs",
                          "handoff_parks","slow","submit_errors"};
    for (unsigned i=0;i<9;++i) report[fields[i]]=rutis_import_stat(i);
#else
    report["offloaded"]=rutis_isolated_calls();
#endif
}
static void rare(const std::string& kind,unsigned seed) {
    RareInput input{};
    input.begin=make_gate(nullptr,0,0,nullptr);
    input.end=make_gate(nullptr,0,0,nullptr);
    check(input.begin && input.end && seed,"event init");
    input.seed=seed;
    input.delay_ms=80;
    input.force_first=kind=="cold";
    unsigned lane=0;
    constexpr unsigned calls=50000;
    std::atomic_bool done{false};
    std::atomic_uint acknowledged{0};
    Core core;
    std::vector<Plugin> plugins{{"fast","1",{},[](Context ctx,const Json&){
        ctx.provide("fast",{{{"ping","sync"}},[](auto&,auto&)->Json{return 42;}});
    }}};
    core.reconcile_async(plugins);
    until(core,[&]{return core.providers().contains("fast");});
    for (int i=0;i<50;++i) check(core.call("fast","ping")==42,"warmup");
    Json report=Json::object();
    report["initial_threads"]=thread_count();
    plugins.push_back({"occasional","1",{},[&](Context,const Json&){
        lane=calling_tid();
        for (unsigned i=1;i<=calls;++i) {
            // "rare" has exactly one import call site. The alias test
            // alternates declarations to verify a shared export profile.
            unsigned value=kind=="aliases" && (i&1) ? alias_occasional(&input) : occasional(&input);
            check(value==i,"wrong sequence");
            // Auto-reset events coalesce if a direct loop reaches a second
            // stall before the owner has collected the first end signal.
            // Yield only AFTER the opaque operation has returned.
            while (acknowledged.load()<input.stalls) std::this_thread::sleep_for(1ms);
        }
        if (kind=="aliases") {
            // An unrelated export must still warm up even if this one has
            // become risky. Verify stack arguments and LastError after promotion.
            for (unsigned i=0;i<128;++i) {
                set_code(761);
                double r=mixed(0.25,-3,1.5f,0xabcdef1122334455ULL,2,2.75,"ok",3,4,5,6,7);
                unsigned e=get_code();
                check(r==140.5 && e==762,"mixed ABI or last error");
            }
        }
        check(calling_tid()==lane,"caller affinity");
        done=true;
    }});
    std::vector<double> samples;
    samples.reserve(60000);
    unsigned max_threads=0;
    double cpu=cpu_ms();
    auto start=Clock::now();
    core.reconcile_async(plugins);
    for (unsigned k=0;k<4;++k) {
        until(core,[&]{return wait_mutex_handle(input.begin,0)==0;});
        auto t=Clock::now();
        unsigned during=0;
        double first=0;
        for (;;) {
            auto begin=Clock::now();
            check(core.call("fast","ping")==42,"bad peer response");
            double us=elapsed(begin)*1000;
            if (!first) first=us;
            samples.push_back(us);
            if (wait_mutex_handle(input.end,0)==0) break;
            if (!during) max_threads=std::max(max_threads,thread_count());
            ++during;
            check(elapsed(t)<3000,"DLL did not signal");
        }
        acknowledged=k+1;
        auto tag=std::to_string(k);
        report["first_us_"+tag]=first;
        report["during_"+tag]=during;
    }
    until(core,[&]{return done.load();});
    auto wall=elapsed(start);
    report["wall_ms"]=wall;
    report["cores"]=(cpu_ms()-cpu)/wall;
    report["threads"]=std::max(max_threads,thread_count());
    check(input.count==calls && input.stalls==4,"DLL count");
    for (unsigned k=0;k<4;++k) {
        auto tag=std::to_string(k);
        report["at_"+tag]=input.at[k];
        report["inline_"+tag]=unsigned(input.tid[k]==lane);
        report["before_"+tag]=unsigned(input.before[k]==lane);
        report["after_"+tag]=unsigned(input.after[k]==lane);
    }
    std::sort(samples.begin(),samples.end());
    report["max_us"]=samples.back();
    report["p99_us"]=samples[(samples.size()*99+99)/100-1];
    report["samples"]=samples.size();
    report["calls"]=input.count;
    report["spares"]=rutis_compensations();
    report["seed"]=seed;
    Counters mem{};
    check(memory_of(process(),&mem,sizeof(mem)),"memory");
    report["ws_mib"]=mem.ws/1048576.;
    report["private_mib"]=mem.private_bytes/1048576.;
    import_stats(report);
    check(core.call("fast","ping")==42,"recovery");
    core.shutdown();
    check(!rutis_compensations() && core.take_errors().empty(),"cleanup");
    close_handle(input.begin);
    close_handle(input.end);
    std::printf("%s\n",report.dump().c_str());
}
