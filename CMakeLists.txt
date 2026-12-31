cmake_minimum_required(VERSION 3.18)
project(reclaim_lab VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(RECLAIM_ENABLE_SANITIZERS "Enable ASan and UBSan for GCC/Clang" OFF)

add_library(reclaim_core
    src/registry.cpp
    src/planner.cpp
    src/optimized_planner.cpp
    src/runtime.cpp
)
target_include_directories(reclaim_core PUBLIC include)
target_compile_options(reclaim_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion)

if(RECLAIM_ENABLE_SANITIZERS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(reclaim_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(reclaim_core PUBLIC -fsanitize=address,undefined)
    else()
        message(FATAL_ERROR "Sanitizers option requires GCC or Clang")
    endif()
endif()

add_executable(reclaim_demo apps/demo.cpp)
target_link_libraries(reclaim_demo PRIVATE reclaim_core)

add_executable(reclaim_local_demo apps/local_demo.cpp)
target_link_libraries(reclaim_local_demo PRIVATE reclaim_core)

add_executable(reclaim_budget_demo apps/budget_demo.cpp)
target_link_libraries(reclaim_budget_demo PRIVATE reclaim_core)

add_executable(reclaim_policy_bench apps/policy_benchmark.cpp)
target_link_libraries(reclaim_policy_bench PRIVATE reclaim_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(reclaim_tests tests/test_planner.cpp)
    target_link_libraries(reclaim_tests PRIVATE reclaim_core)
    add_test(NAME planner_tests COMMAND reclaim_tests)
    add_executable(reclaim_optimized_tests tests/test_optimized.cpp)
    target_link_libraries(reclaim_optimized_tests PRIVATE reclaim_core)
    add_test(NAME optimized_planner_tests COMMAND reclaim_optimized_tests)
    add_executable(reclaim_runtime_tests tests/test_runtime.cpp)
    target_link_libraries(reclaim_runtime_tests PRIVATE reclaim_core)
    add_test(NAME runtime_tests COMMAND reclaim_runtime_tests)
    add_executable(reclaim_budget_tests tests/test_budget.cpp)
    target_link_libraries(reclaim_budget_tests PRIVATE reclaim_core)
    add_test(NAME budget_tests COMMAND reclaim_budget_tests)
    add_test(NAME policy_benchmark_smoke COMMAND reclaim_policy_bench
        --dependents 8 --budget-pages 2 --request-rounds 1 --warm-accesses 2 --trials 1)
endif()

add_executable(reclaim_bench apps/benchmark.cpp)
target_link_libraries(reclaim_bench PRIVATE reclaim_core)
if(BUILD_TESTING)
    add_test(NAME benchmark_smoke COMMAND reclaim_bench --size 4096 --depth 3 --shape diamond --warmup 1 --train 2 --trials 3)
endif()
