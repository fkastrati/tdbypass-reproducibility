cmake_minimum_required(VERSION 3.20)
project(tdbypass_reproducibility LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

foreach(app compare pruning workloads)
  add_executable(${app} src/${app}.cpp)
  target_include_directories(${app} PRIVATE include)
endforeach()
