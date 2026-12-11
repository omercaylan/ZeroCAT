cmake_minimum_required(VERSION 3.16)
project(cardputer-command-runner LANGUAGES CXX)

add_executable(cardputer-command-runner src/main.cpp)
target_compile_features(cardputer-command-runner PRIVATE cxx_std_17)
