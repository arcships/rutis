#pragma once

#include <rutis/core.hpp>
#include <mutex>

namespace rutis::detail {
// Values 1..6 match the public core site ids. Only registration locations
// can introduce an additional id, never a plugin's payload, name or error.
enum class Phase : unsigned { admission=1, selection, lookup, apply, cleanup, listener };
enum class Outcome : unsigned { ok, error, cancelled, timeout, unknown };

class Recorder {
public:
    explicit Recorder(bool sample,bool source_map);
    unsigned site(SourceSite where);
    void count(Phase phase);
    void enter();
    void record(Phase phase,unsigned site,Outcome outcome,uint64_t ns);
    Json snapshot() const;
    Json sites() const;
    bool mapped() const {return map_;}
private:
    static constexpr unsigned site_limit=256, sample_limit=64;
    struct Row {
        uint64_t counts[5]{};
        uint64_t buckets[9]{};
        bool used=false;
    };
    struct Sample {
        unsigned site;
        Outcome outcome;
        uint64_t elapsed;
    };
    struct Location {
        std::string file;
        unsigned line,column;
    };
    const bool sample_,map_;
    mutable std::mutex mutex_;
    unsigned active_=0,head_=0,count_=0;
    std::vector<Location> locations_;
    Row rows_[7+site_limit]{};
    Sample samples_[sample_limit]{};
};

// The independent recorder can safely outlive a timed-out native generation.
// Disabled roots allocate no recorder and do not read the clock.
class Measure {
public:
    Measure(const std::shared_ptr<Recorder>& recorder,Phase phase,unsigned id=0);
    Measure(const Measure&)=delete;
    Measure& operator=(const Measure&)=delete;
    ~Measure();
    void end(Outcome outcome);
private:
    std::shared_ptr<Recorder> recorder_;
    Phase phase_;
    unsigned site_;
    int exceptions_=0;
    std::chrono::steady_clock::time_point start_{};
};
using Reading = std::shared_ptr<Measure>;
} // namespace rutis::detail
