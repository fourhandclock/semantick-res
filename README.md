
## Introduction

Modern operating systems manage virtual memory through pages, reclaiming them under memory pressure and restoring their contents when needed, typically from swap or backing storage.

But what if, instead of retrieving an evicted page, we could **reconstruct its contents through computation?**

The central question is whether preserving the data itself is cheaper than preserving the information required to regenerate it.

Similar ideas have been explored in tensor rematerialization and application-aware memory systems such as Midas. OBASE addresses a related problem involving object-aware memory placement.

## Objectives

Develop a semantics-aware runtime that can:

- Track reconstructable objects, their dependencies, and recovery costs.
- Decide between recomputation, decompression, and retrieval from storage.
- Account for dependency chains when estimating reconstruction costs.
- Determine what to preserve during eviction to minimize future recovery overhead.

The architecture separates two components:

- **Semantic Registry:** Maintains reconstruction recipes, dependencies, object versions, and recovery metadata.
- **Recovery Planner / Interface:** Selects recovery strategies and eventually executes storage, retrieval, decompression, or regeneration operations.

The long-term goal is to explore automatic semantic discovery through compiler analysis. Arduino makes for a good controlled testing ground as compared to my opensuse main system. 


## Build and Test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2
ctest --test-dir build --output-on-failure

./build/reclaim_demo 2000  # Simulated slow network (RTT in μs)
./build/reclaim_demo 50    # Simulated fast network
```

## References

- [Dynamic Tensor Rematerialization](https://github.com/uwsampl/dtr-prototype)
- [Midas (NSDI 2024)](https://github.com/uclasystem/midas)
- [OBASE (OSDI 2026)](https://github.com/WiscADSL/obase)
- Capuchin: Tensor recomputation versus swapping
- AIFM / Atlas: Application-integrated far memory

All Tests were performed on OpenSUSE Tumbleweed.
