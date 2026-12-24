cmake_minimum_required(VERSION 3.18)
project(ambertweaks CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CORE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/AmberCore)
if(NOT EXISTS ${CORE}/include/arkmod.h)
    set(CORE ${CMAKE_CURRENT_SOURCE_DIR}/../AmberCore)  # a clone next to this one
endif()

file(GLOB sources CONFIGURE_DEPENDS src/*.cpp)
add_library(ambertweaks SHARED ${sources})
target_include_directories(ambertweaks PRIVATE src ${CORE}/include)
target_compile_options(ambertweaks PRIVATE -fvisibility=hidden -O2 -Wall)
target_link_options(ambertweaks PRIVATE -static-libstdc++ -Wl,--gc-sections -s)
