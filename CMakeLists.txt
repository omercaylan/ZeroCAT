cmake_minimum_required(VERSION 3.16)
project(cardputer-command-runner LANGUAGES CXX)

find_package(nlohmann_json 3.11 REQUIRED)
add_executable(cardputer-command-runner src/main.cpp)
target_compile_features(cardputer-command-runner PRIVATE cxx_std_17)
target_link_libraries(cardputer-command-runner PRIVATE nlohmann_json::nlohmann_json)
