cmake_minimum_required(VERSION 3.20)
project(spate_package_smoke LANGUAGES CXX)

find_package(spate 0.7 CONFIG REQUIRED)

enable_testing()
add_executable(spate_package_smoke main.cpp)
target_link_libraries(spate_package_smoke PRIVATE spate::spate)
add_test(NAME spate.package_smoke COMMAND spate_package_smoke)
