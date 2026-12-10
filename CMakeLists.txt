cmake_minimum_required(VERSION 3.25)

project(cpp-async VERSION 1.4.0 LANGUAGES CXX)

add_library(cpp-async INTERFACE)
add_library(cpp-async::cpp-async ALIAS cpp-async)
target_include_directories(cpp-async INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

option(CPP_ASYNC_BUILD_TESTS "Build the cpp-async tests." ${PROJECT_IS_TOP_LEVEL})

if(CPP_ASYNC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(test)
endif()
