#include "reclaim/runtime.hpp"
#include <algorithm>
#include <iomanip>
#include <iostream>
#include <stdexcept>
using namespace reclaim;
int main() {
    try {
        constexpr std::size_t size=65536;
        auto generate=[](auto, std::span<std::byte> out){
            for(std::size_t i=0;i<out.size();++i) out[i]=static_cast<std::byte>((i*17+3)%251);
        };
        Bytes original(size); generate(std::span<const ByteView>{},original);
        for(bool recompute : {true,false}) {
            Runtime r;
            // Estimates deliberately force each route for a paired measurement.
            r.add({.id="A@1",.size_bytes=size,.compute_us=recompute?1.0:1000.0,.local_read_us=recompute?1000.0:1.0},original,generate);
            const auto write=r.preserve("A@1");
            r.discard("A@1");
            auto report=r.materialize("A@1");
            if(!std::ranges::equal(r.view("A@1"),original)) throw std::runtime_error("Incorrect recovery");
            auto& step=report.measurements.at(0);
            std::cout<<std::fixed<<std::setprecision(2)<<to_string(step.step.kind)
                <<": estimate="<<step.step.estimated_us<<" us, operation="<<step.operation_us
                <<" us, validation="<<step.validation_us<<" us, planning="<<report.planning_us
                <<" us, total="<<report.total_us<<" us, preserve="<<write<<" us\n";
        }
        std::cout<<"Byte-for-byte comparison passed. Single warm-file sample; not an SSD benchmark.\n";
    } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
