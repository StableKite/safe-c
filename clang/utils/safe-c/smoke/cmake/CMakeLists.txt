cmake_minimum_required(VERSION 3.21)
project(smoke C CXX)
# Probes like this one are not Safe C; the toolchain file keeps safecc away from them.
find_package(Threads REQUIRED)
add_executable(good good.c)
target_link_libraries(good Threads::Threads)
add_executable(goodxx good.cpp)
# Built only when asked: safecc must refuse it.
add_executable(bad EXCLUDE_FROM_ALL bad.c)
