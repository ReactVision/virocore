cmake_minimum_required(VERSION 3.18.1)
project(androidxr_probe CXX)

find_package(OpenXR REQUIRED CONFIG)

add_library(androidxr_probe SHARED probe.cpp)
target_compile_features(androidxr_probe PRIVATE cxx_std_17)
target_link_libraries(androidxr_probe OpenXR::openxr_loader log)
