#include "reclaim/planner.hpp"

#include <cmath>
#include <exception>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace reclaim;

void require(bool pred, const std::string& message) {
    if (!pred) throw std::runtime_error(message);
}

bool near(double a, double b) { return std::abs(a-b) < 1e-7; }

void expected_failure(const std::function<void()>& fn, const std::string& message) {
    bool failed = false;
    try { fn(); } catch (const std::exception&) { failed = true; }
    require(failed, message);
}

int main() {
    try {
        {
            SemanticRegistry r;
            r.add({.id="X@1", .size_bytes=4096, .resident=true});
            auto p=RecoveryPlanner(r).plan("X@1", {});
            require(p.steps.empty() && near(p.estimated_total_us,0), "resident object should cost zero");
        }
        {
            SemanticRegistry r;
            r.add({.id="X@1", .size_bytes=4096, .compute_us=10.0,
                .local_read_us=40.0, .remote_server_us=0.0});
            auto p=RecoveryPlanner(r).plan("X@1", {.rtt_us=100.0, .bandwidth_bytes_per_us=100.0});
            require(p.steps.size()==1 && p.steps[0].kind==RecoveryKind::Recompute, "cheap recipe wins");
        }
        {
            SemanticRegistry r;
            r.add({.id="X@1", .size_bytes=4096, .resident=true});
            r.add({.id="A@1", .size_bytes=4096, .dependencies={"X@1"}, .compute_us=4000.0});
            r.add({.id="B@1", .size_bytes=4096, .dependencies={"A@1"},
                .compute_us=3000.0, .decompress_us=300.0});
            r.add({.id="C@1", .size_bytes=4096, .dependencies={"B@1"},
                .compute_us=200.0, .remote_server_us=50.0});
            auto slow=RecoveryPlanner(r).plan("C@1", {.rtt_us=2000.0, .bandwidth_bytes_per_us=100.0});
            require(slow.steps.size()==2 && slow.steps[0].kind==RecoveryKind::Decompress &&
                slow.steps[1].kind==RecoveryKind::Recompute && near(slow.estimated_total_us,500.0),
                "recover dependency by decompressing instead of recomputing its ancestors");
            auto fast=RecoveryPlanner(r).plan("C@1", {.rtt_us=50.0, .bandwidth_bytes_per_us=100.0});
            require(fast.steps.size()==1 && fast.steps[0].kind==RecoveryKind::RemoteFetch,
                "network change should alter choice");
        }
        {
            SemanticRegistry r;
            r.add({.id="S@1", .size_bytes=4096, .compute_us=100.0});
            r.add({.id="L@1", .size_bytes=4096, .dependencies={"S@1"}, .compute_us=20.0});
            r.add({.id="R@1", .size_bytes=4096, .dependencies={"S@1"}, .compute_us=20.0});
            r.add({.id="T@1", .size_bytes=4096, .dependencies={"L@1","R@1"}, .compute_us=10.0});
            auto p=RecoveryPlanner(r).plan("T@1", {});
            require(p.steps.size()==4 && near(p.estimated_total_us,150.0),
                "shared dependency should be recovered once");
        }
        {
            SemanticRegistry r;
            r.add({.id="A@1", .size_bytes=4096, .dependencies={"B@1"}, .compute_us=10.0});
            r.add({.id="B@1", .size_bytes=4096, .dependencies={"A@1"}, .compute_us=10.0});
            expected_failure([&]{ r.validate(); }, "cycle must be rejected");
        }
        {
            SemanticRegistry r;
            r.add({.id="A@1", .size_bytes=4096});
            expected_failure([&]{ (void)RecoveryPlanner(r).plan("A@1", {}); },
                "unrecoverable objects must fail explicitly");
        }
        {
            SemanticRegistry r;
            r.add({.id="A@1", .size_bytes=4096, .dependencies={"missing@1"}, .compute_us=10.0});
            expected_failure([&]{ r.validate(); }, "missing dependency must be rejected");
        }
        std::cout << "All planner tests passed.\n";
    } catch (const std::exception& e) {
        std::cerr << "TEST FAILED: " << e.what() << '\n';
        return 1;
    }
}
