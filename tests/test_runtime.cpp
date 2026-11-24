#include "reclaim/runtime.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>
using namespace reclaim;
void require(bool p, const char* msg) { if(!p) throw std::runtime_error(msg); }
template<class F> void fails(F fn) { bool failed=false; try { fn(); } catch(const std::exception&) { failed=true; } require(failed,"Expected failure"); }
Bytes fill(std::byte b) { return Bytes(4096,b); }
bool equal(ByteView a, const Bytes& b) { return std::ranges::equal(a,b); }
int main() {
    try {
        Runtime r;
        const auto original = fill(std::byte{42});
        int calls = 0;
        r.add({.id="A@1",.size_bytes=4096,.compute_us=10,.local_read_us=100},original,
            [&](auto, auto out){ ++calls; std::ranges::fill(out,std::byte{42}); });
        r.add({.id="B@1",.size_bytes=4096,.dependencies={"A@1"},.compute_us=10},original,
            [](auto in, auto out){ std::ranges::copy(in[0],out.begin()); });
        r.add({.id="C@1",.size_bytes=4096,.dependencies={"A@1"},.compute_us=10},original,
            [](auto in, auto out){ std::ranges::copy(in[0],out.begin()); });
        r.add({.id="D@1",.size_bytes=4096,.dependencies={"B@1","C@1"},.compute_us=10},original,
            [](auto in, auto out){ if(!std::ranges::equal(in[0],in[1])) throw std::runtime_error("Different inputs"); std::ranges::copy(in[0],out.begin()); });
        r.discard("A@1"); r.discard("B@1"); r.discard("C@1"); r.discard("D@1");
        require(r.resident_bytes()==0,"Resident payload not released");
        auto report = r.materialize("D@1");
        require(report.plan.steps.size()==4 && calls==1,"Shared dependency recovered more than once");
        require(equal(r.view("D@1"),original),"Reconstructed bytes differ");
        require(r.materialize("D@1").plan.steps.empty(),"Resident hit should not restore");
        Runtime local;
        local.add({.id="X@1",.size_bytes=4096,.local_read_us=1},original);
        fails([&]{local.discard("X@1");});
        require(local.resident("X@1"),"Unsafe discard lost data");
        local.preserve("X@1"); local.discard("X@1");
        require(local.materialize("X@1").plan.steps.at(0).kind==RecoveryKind::LocalRead,"Expected local retrieval");
        require(equal(local.view("X@1"),original),"Stored bytes differ");
        Runtime wrong;
        wrong.add({.id="X@1",.size_bytes=4096,.compute_us=1},original,
            [](auto,auto out){std::ranges::fill(out,std::byte{0});});
        wrong.discard("X@1"); fails([&]{wrong.materialize("X@1");});
        require(!wrong.resident("X@1"),"Invalid reconstruction was published");
        Runtime throwing;
        throwing.add({.id="X@1",.size_bytes=4096,.compute_us=1},original,
            [](auto,auto){throw std::runtime_error("Recipe failed");});
        throwing.discard("X@1"); fails([&]{throwing.materialize("X@1");});
        require(!throwing.resident("X@1"),"Failed callback published bytes");
        fails([&]{throwing.add({.id="Y@1",.size_bytes=4096,.compute_us=1},original);});
        fails([&]{throwing.add({.id="Y@1",.size_bytes=4096,.remote_server_us=1},original);});
        std::cout<<"All runtime tests passed.\n";
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
