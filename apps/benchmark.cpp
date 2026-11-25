#include "reclaim/runtime.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string_view>
using namespace reclaim;
using Clock = std::chrono::steady_clock;
struct Config {
    std::size_t size = 65536, rounds = 4, depth = 0, warmup = 3, train = 10, trials = 30;
    unsigned seed = 42;
    std::string shape = "chain", residency = "absent", cache = "warm", planner = "compare", validation = "strict";
    std::filesystem::path backing = std::filesystem::temp_directory_path();
};
std::size_t number(std::string_view s) {
    std::size_t n=0; auto [p,ec]=std::from_chars(s.data(),s.data()+s.size(),n);
    if(ec!=std::errc{} || p!=s.data()+s.size()) throw std::invalid_argument("Invalid integer: "+std::string(s));
    return n;
}
Config parse(int argc,char** argv) {
    Config c;
    for(int i=1;i<argc;++i) {
        std::string k=argv[i];
        if(k=="--help") {
            std::cout<<"reclaim_bench [--size bytes] [--rounds n] [--depth n] [--shape chain|diamond]\n"
                       " [--residency resident|half|absent] [--cache warm|cold-advised]\n"
                       " [--planner baseline|optimized|compare] [--validation strict|trusted-recipe]\n"
                       " [--warmup n] [--train n] [--trials n] [--seed n] [--backing-dir path]\n"
                       "Writes raw CSV to stdout; diagnostics to stderr.\n";
            std::exit(0);
        }
        if(++i>=argc) throw std::invalid_argument("Missing value for "+k);
        std::string v=argv[i];
        if(k=="--size") c.size=number(v); else if(k=="--rounds") c.rounds=number(v);
        else if(k=="--depth") c.depth=number(v); else if(k=="--warmup") c.warmup=number(v);
        else if(k=="--train") c.train=number(v); else if(k=="--trials") c.trials=number(v);
        else if(k=="--seed") {auto n=number(v); if(n>4294967295ULL) throw std::invalid_argument("Seed out of range"); c.seed=static_cast<unsigned>(n);}
        else if(k=="--shape") c.shape=v; else if(k=="--residency") c.residency=v;
        else if(k=="--planner") c.planner=v; else if(k=="--validation") c.validation=v;
        else if(k=="--cache") c.cache=v; else if(k=="--backing-dir") c.backing=v;
        else throw std::invalid_argument("Unknown argument: "+k);
    }
    if(c.size==0 || c.size>16*1024*1024 || c.depth>64 || c.rounds>256 || !c.train || !c.trials || c.train>10000 || c.trials>10000 || c.warmup>10000)
        throw std::invalid_argument("Invalid size/depth/rounds/iterations (size <=16 MiB, depth <=64, rounds <=256, train/trials 1..10000)");
    if(c.shape!="chain" && c.shape!="diamond") throw std::invalid_argument("Invalid shape");
    if(c.residency!="resident" && c.residency!="half" && c.residency!="absent") throw std::invalid_argument("Invalid residency");
    if(c.cache!="warm" && c.cache!="cold-advised") throw std::invalid_argument("Invalid cache mode");
    if(c.planner!="baseline" && c.planner!="optimized" && c.planner!="compare") throw std::invalid_argument("Invalid planner");
    if(c.validation!="strict" && c.validation!="trusted-recipe") throw std::invalid_argument("Invalid validation mode");
    // Cap payload even in the worst case; expected target copy and allocator overhead extra.
    if(c.size*(1+c.depth*(c.shape=="diamond"?2:1))>256ULL*1024*1024) throw std::invalid_argument("Graph payload exceeds 256 MiB");
    return c;
}
Recipe recipe(std::size_t rounds, std::size_t tag) {
    return [rounds,tag](std::span<const ByteView> in,std::span<std::byte> out) {
        // A truly cheap bulk-generation baseline, not a per-byte arithmetic loop.
        if (rounds == 0 && in.empty()) {
            std::ranges::fill(out, static_cast<std::byte>(tag & 255u));
            return;
        }
        // Deterministic unsigned arithmetic; tag and rounds are immutable scalar captures.
        for(std::size_t i=0;i<out.size();++i) {
            std::uint32_t x=static_cast<std::uint32_t>(i+tag*17);
            for(auto d:in) x=(x*33u)^std::to_integer<unsigned>(d[i]);
            for(std::size_t r=0;r<rounds;++r) {x^=x<<13; x^=x>>17; x^=x<<5; x+=0x9e3779b9u;}
            out[i]=static_cast<std::byte>(x&255u);
        }
    };
}
int main(int argc,char** argv) {
    try {
        const auto c=parse(argc,argv);
        Runtime rt(c.backing,c.validation=="strict"?ValidationMode::Strict:ValidationMode::TrustedRecipe);
        std::vector<ObjectId> ids, prev;
        std::vector<std::size_t> levels;
        Bytes expected;
        auto add=[&](std::size_t level, bool target) {
            const auto id="obj"+std::to_string(ids.size())+"@1";
            auto fn=recipe(c.rounds,ids.size()+1);
            std::vector<ByteView> inputs; for(auto& dep:prev) inputs.push_back(rt.view(dep));
            Bytes bytes(c.size); fn(inputs,bytes);
            if(target) expected=bytes;
            rt.add({.id=id,.size_bytes=c.size,.dependencies=prev,.compute_us=1.0,
                    .local_read_us=target?std::optional<double>(1.0):std::nullopt},std::move(bytes),fn);
            ids.push_back(id); levels.push_back(level); return id;
        };
        for(std::size_t l=0;l<c.depth;++l) {
            std::vector<ObjectId> next; next.push_back(add(l,false));
            if(c.shape=="diamond") next.push_back(add(l,false));
            prev=std::move(next);
        }
        const auto target=add(c.depth,true);
        const auto preserve_us=rt.preserve(target);
        std::mt19937 rng(c.seed);
        std::cout<<"size_bytes,rounds,depth,shape,residency,cache,seed,phase,trial,mode,chosen,steps,estimated_work_us,operation_us,validation_us,planning_us,total_us,discard_us,cache_prep_us,preserve_once_us,resident_before_bytes,resident_after_bytes,planner,validation,snapshot_us,registry_validation_us,search_us,visited,alternatives,pruned,state_copies,rolled_back_steps\n"<<std::setprecision(12);
        auto run=[&](std::string_view phase,std::size_t trial,int mode) {
            const bool baseline = mode==3 || c.planner=="baseline" || (c.planner=="compare" && mode<2);
            rt.set_planner(baseline?PlannerKind::Baseline:PlannerKind::Optimized);
            const auto start=Clock::now();
            for(std::size_t j=ids.size();j-->0;) {
                if(ids[j]==target || c.residency=="absent" || (c.residency=="half" && levels[j]>=c.depth/2)) rt.discard(ids[j]);
            }
            const auto discard_us=std::chrono::duration<double,std::micro>(Clock::now()-start).count();
            const auto resident_before=rt.resident_bytes();
            const auto prep=Clock::now();
            // Same cache preparation for all modes, including automatic and recomputation.
            rt.prepare_local_read(target,c.cache=="cold-advised");
            const auto prep_us=std::chrono::duration<double,std::micro>(Clock::now()-prep).count();
            std::optional<RecoveryKind> force;
            if(mode==0) force=RecoveryKind::Recompute; else if(mode==1) force=RecoveryKind::LocalRead;
            auto report=rt.materialize(target,force);
            if(!std::ranges::equal(rt.view(target),expected)) throw std::runtime_error("Byte-for-byte mismatch");
            if(report.measurements.empty() || report.measurements.back().step.object!=target || (force && report.measurements.back().step.kind!=*force))
                throw std::runtime_error("Unexpected recovery route");
            double op=0,val=0; for(const auto& m:report.measurements) {op+=m.operation_us; val+=m.validation_us;}
            const auto chosen=report.measurements.back().step.kind==RecoveryKind::Recompute?"recompute":"local_read";
            const std::array<const char*,4> names={"recompute","local_read","auto","auto_baseline"};
            std::cout<<c.size<<','<<c.rounds<<','<<c.depth<<','<<c.shape<<','<<c.residency<<','<<c.cache<<','<<c.seed<<','<<phase<<','<<trial<<','<<names[mode]<<','<<chosen<<','<<report.measurements.size()<<','<<report.plan.estimated_total_us<<','<<op<<','<<val<<','<<report.planning_us<<','<<report.total_us<<','<<discard_us<<','<<prep_us<<','<<preserve_us<<','<<resident_before<<','<<rt.resident_bytes()<<','<<(baseline?"baseline":"optimized")<<','<<c.validation<<','<<report.snapshot_us<<','<<report.planner_stats.registry_validation_us<<','<<report.search_us<<','<<report.planner_stats.visited<<','<<report.planner_stats.alternatives<<','<<report.planner_stats.pruned<<','<<report.planner_stats.state_copies<<','<<report.planner_stats.rolled_back_steps<<'\n';
        };
        auto pair=[&](std::string_view phase,std::size_t i){std::array<int,2> modes={0,1};std::shuffle(modes.begin(),modes.end(),rng); for(int m:modes) run(phase,i,m);};
        for(std::size_t i=0;i<c.warmup;++i) pair("warmup",i);
        rt.set_learning(true);
        for(std::size_t i=0;i<c.train;++i) pair("train",i);
        rt.set_learning(false);
        for(std::size_t i=0;i<c.trials;++i) {std::vector<int> modes={0,1,2};if(c.planner=="compare") modes.push_back(3);std::shuffle(modes.begin(),modes.end(),rng);for(int m:modes) run("test",i,m);}
        std::cerr<<"Completed: exact target-byte comparisons passed. Cache="<<c.cache<<"; no physical SSD guarantee.\n";
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
