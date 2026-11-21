cmake_minimum_required(VERSION 3.18)
project(reclaim_lab VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(RECLAIM_ENABLE_SANITIZERS "Enable ASan and UBSan for GCC/Clang" OFF)

add_library(reclaim_core
    src/registry.cpp
    src/planner.cpp
)
target_include_directories(reclaim_core PUBLIC include)
target_compile_options(reclaim_core PRIVATE -Wall -Wextra -Wpedantic -Wconversion)

if(RECLAIM_ENABLE_SANITIZERS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    else()
        message(FATAL_ERROR "Sanitizers option requires GCC or Clang")
    endif()
endif()

add_executable(reclaim_demo apps/demo.cpp)
target_link_libraries(reclaim_demo PRIVATE reclaim_core)

include(CTest)
if(BUILD_TESTING)
    add_executable(reclaim_tests tests/test_planner.cpp)
    target_link_libraries(reclaim_tests PRIVATE reclaim_core)
    add_test(NAME planner_tests COMMAND reclaim_tests)
endif()
