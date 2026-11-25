#include "reclaim/planner.hpp"
#include <cmath>
#include <iostream>
#include <random>
#include <stdexcept>
using namespace reclaim;
void require(bool ok, const char* msg) { if (!ok) throw std::runtime_error(msg); }
void compare(const SemanticRegistry& r, const ObjectId& target, NetworkConditions net={}) {
    std::optional<RecoveryPlan> a,b;
    try { a=RecoveryPlanner(r).plan(target,net); } catch(const std::runtime_error&) {}
    try { b=OptimizedPlanner(r).plan(target,net); } catch(const std::runtime_error&) {}
    require(bool(a)==bool(b),"Feasibility differs");
    if (!a) return;
    require(a->estimated_total_us==b->estimated_total_us && a->steps.size()==b->steps.size(),"Plan cost or length differs");
    for (std::size_t i=0;i<a->steps.size();++i) {
        const auto& x=a->steps[i]; const auto& y=b->steps[i];
        require(x.object==y.object && x.kind==y.kind && x.estimated_us==y.estimated_us,"Plan step differs");
    }
}
int main() { try {
    SemanticRegistry r;
    r.add({.id="a",.size_bytes=4096,.compute_us=2});
    r.add({.id="b",.size_bytes=4096,.dependencies={"a"},.compute_us=3,.local_read_us=4});
    r.add({.id="c",.size_bytes=4096,.dependencies={"a","b"},.compute_us=1});
    compare(r,"c"); // rollback a after trying b if not already available
    r.add({.id="d",.size_bytes=4096,.dependencies={"c"},.compute_us=100,.local_read_us=1});
    PlannerStats stats;
    auto p=OptimizedPlanner(r).plan("d",{},&stats);
    require(p.steps.size()==1 && stats.visited==1 && stats.pruned==1 && stats.state_copies==0,"Immediate pruning failed");
    compare(r,"d");
    r.add({.id="tie",.size_bytes=4096,.dependencies={"a"},.compute_us=1,.decompress_us=3,.local_read_us=3});
    compare(r,"tie");
    require(OptimizedPlanner(r).plan("tie",{}).steps[0].kind==RecoveryKind::Decompress,"Tie order changed");
    r.add({.id="unavailable",.size_bytes=4096});
    r.add({.id="fallback",.size_bytes=4096,.dependencies={"a","unavailable"},.compute_us=0,.local_read_us=50});
    compare(r,"fallback"); compare(r,"unavailable");
    r.add({.id="overflow",.size_bytes=4096,.compute_us=1e308});
    r.add({.id="overflow2",.size_bytes=4096,.dependencies={"overflow"},.compute_us=1e308,.local_read_us=1.5e308});
    compare(r,"overflow2");
    std::mt19937 rng(20261124);
    for (int graph=0;graph<1000;++graph) {
        SemanticRegistry g;
        for(int i=0;i<24;++i) {
            Object o; o.id=std::to_string(i); o.size_bytes=4096; o.resident=rng()%5==0;
            auto cost=[&]() -> std::optional<double> {if(rng()%3==0) return {}; return double(rng()%20)/3;};
            o.compute_us=cost(); o.local_read_us=cost(); o.decompress_us=cost(); o.remote_server_us=cost();
            for(int j=0;j<3 && i>0;++j) if(rng()%2) o.dependencies.push_back(std::to_string(rng()%i));
            g.add(std::move(o));
        }
        for(int i=0;i<24;++i) compare(g,std::to_string(i),{double(rng()%10),100.0});
    }
    std::cout<<"24,000 randomized target comparisons and focused edge cases passed.\n";
} catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;} }
