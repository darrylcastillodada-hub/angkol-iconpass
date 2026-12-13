cmake_minimum_required(VERSION 3.22)
project(iconpass LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)
FetchContent_Declare(and64
  GIT_REPOSITORY https://github.com/Rprop/And64InlineHook.git
  GIT_TAG master
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR _none)      # fetch sources only, do not add_subdirectory
FetchContent_MakeAvailable(and64)

add_library(iconpass SHARED
  src/main.cpp
  ${and64_SOURCE_DIR}/And64InlineHook.cpp)
target_include_directories(iconpass PRIVATE ${and64_SOURCE_DIR})
target_compile_options(iconpass PRIVATE -O2 -Wall -fvisibility=hidden)
target_link_libraries(iconpass PRIVATE android log dl)
target_link_options(iconpass PRIVATE -Wl,--gc-sections)
