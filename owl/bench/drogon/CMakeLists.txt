cmake_minimum_required(VERSION 4.3)
project(drogon_bench CXX)

# Built only by owl/bench/Dockerfile, against a drogon it installs; drogon
# is not a dependency of owl, so this is its own project rather than a
# target in owl/CMakeLists.txt.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Drogon CONFIG REQUIRED)
add_executable(drogon_bench drogon_bench.cpp)
target_link_libraries(drogon_bench PRIVATE Drogon::Drogon)
