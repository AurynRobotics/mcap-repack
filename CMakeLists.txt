cmake_minimum_required(VERSION 3.16)
project(mcap_repack CXX)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(COMPRESSION REQUIRED IMPORTED_TARGET libzstd liblz4)

add_executable(mcap-repack src/main.cpp)
target_compile_features(mcap-repack PRIVATE cxx_std_20)
target_include_directories(mcap-repack SYSTEM PRIVATE third_party)
target_compile_options(mcap-repack PRIVATE -Wall -Wextra)
target_link_libraries(mcap-repack PRIVATE PkgConfig::COMPRESSION)
