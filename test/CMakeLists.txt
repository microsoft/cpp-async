if(NOT DEFINED CMAKE_CXX_STANDARD)
    set(CMAKE_CXX_STANDARD 20)
endif()
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CPP_ASYNC_SANITIZERS "" CACHE STRING
    "Semicolon-separated sanitizers for the tests (GCC/Clang), for example address;undefined or thread.")

find_package(Catch2 2 QUIET)

if(NOT Catch2_FOUND)
    include(FetchContent)
    FetchContent_Declare(Catch2
        URL https://github.com/catchorg/Catch2/archive/refs/tags/v2.13.10.tar.gz
        URL_HASH SHA256=d54a712b7b1d7708bc7a819a8e6e47b2fde9536f487b89ccbca295072a7d9943
        DOWNLOAD_EXTRACT_TIMESTAMP ON
        SYSTEM)
    FetchContent_MakeAvailable(Catch2)
endif()

add_library(cpp-async-test-options INTERFACE)
target_link_libraries(cpp-async-test-options INTERFACE cpp-async::cpp-async)

if(MSVC)
    target_compile_options(cpp-async-test-options INTERFACE /W4 /WX /utf-8 /permissive-)

    if(CMAKE_CXX_STANDARD LESS 20)
        target_compile_options(cpp-async-test-options INTERFACE /await:strict)
    endif()
else()
    target_compile_options(cpp-async-test-options INTERFACE -Wall -Wextra -Wpedantic -Werror)
    find_package(Threads REQUIRED)
    target_link_libraries(cpp-async-test-options INTERFACE Threads::Threads)

    if(CPP_ASYNC_SANITIZERS)
        list(JOIN CPP_ASYNC_SANITIZERS "," sanitizers)
        target_compile_options(cpp-async-test-options INTERFACE
            -fsanitize=${sanitizers} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
        target_link_options(cpp-async-test-options INTERFACE -fsanitize=${sanitizers})
    endif()
endif()

add_executable(cpp-async-tests
    allocation_counter.cpp
    atomic_acq_rel_tests.cpp
    awaitable_get_tests.cpp
    awaitable_result_tests.cpp
    awaitable_then_tests.cpp
    incomplete_result_task.cpp
    program.cpp
    task_canceled_tests.cpp
    task_completion_source_tests.cpp
    task_state_tests.cpp
    task_tests.cpp
    to_future_tests.cpp
    user_operator_co_await_task.cpp)
target_link_libraries(cpp-async-tests PRIVATE cpp-async-test-options Catch2::Catch2)

# The allocation-counting tests replace the global operator new and delete, which the sanitizer runtimes also replace.
if(NOT CPP_ASYNC_SANITIZERS)
    target_compile_definitions(cpp-async-tests PRIVATE CPP_ASYNC_TEST_COUNT_ALLOCATIONS)
endif()
add_test(NAME cpp-async-tests COMMAND cpp-async-tests)

add_executable(cpp-async-terminate-tests terminate_tests.cpp)
target_link_libraries(cpp-async-terminate-tests PRIVATE cpp-async-test-options)

foreach(scenario IN ITEMS
        awaitable_then_continuation_throws_after_synchronous_completion
        awaitable_then_continuation_throws_after_asynchronous_completion
        task_completion_source_constructor_scheduler_post_throws
        task_completion_source_task_on_moved_from_source
        task_resume_on_post_throws_when_task_completes
        task_resume_on_post_throws_when_task_already_completed)
    add_test(NAME terminate.${scenario} COMMAND cpp-async-terminate-tests ${scenario})
endforeach()

# Compile each public header on its own (twice, to check its include guard) so a missing #include fails the build.
file(GLOB public_headers CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/include/async/*.h)
set(header_check_sources)

foreach(header IN LISTS public_headers)
    get_filename_component(header_name ${header} NAME_WE)
    set(source ${CMAKE_CURRENT_BINARY_DIR}/header_check/${header_name}.cpp)
    file(CONFIGURE OUTPUT ${source}
        CONTENT "#include \"async/${header_name}.h\"\n#include \"async/${header_name}.h\"\n")
    list(APPEND header_check_sources ${source})
endforeach()

add_library(cpp-async-header-check OBJECT ${header_check_sources})
target_link_libraries(cpp-async-header-check PRIVATE cpp-async-test-options)
