// © Microsoft Corporation. All rights reserved.

// Tests that must observe std::terminate. Each scenario runs in its own process (see CMakeLists.txt); the terminate
// handler exits successfully, so returning from main or letting an exception escape means the scenario failed.

#include <coroutine>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>
#include "async/awaitable_then.h"
#include "async/task_completion_source.h"
#include "awaitable_void.h"

namespace
{
    [[noreturn]] void exit_success_on_terminate() noexcept
    {
        std::fputs("std::terminate called\n", stdout);
        std::fflush(stdout);
        std::_Exit(EXIT_SUCCESS);
    }

    void throw_from_continuation(async::awaitable_result<void>) { throw std::runtime_error{ "continuation" }; }

    void awaitable_then_continuation_throws_after_synchronous_completion()
    {
        async::awaitable_then(awaitable_void{}, throw_from_continuation);
    }

    void awaitable_then_continuation_throws_after_asynchronous_completion()
    {
        async::task_completion_source<void> source{};
        async::awaitable_then(source.task(), throw_from_continuation);
        std::exception_ptr completionException{};
        std::ignore = source.try_set_value(completionException);
    }

    struct throwing_scheduler final
    {
        void post(std::coroutine_handle<>) { throw std::runtime_error{ "post" }; }
    };

    async::task<void> co_await_void(async::task<void> awaitable) { co_await std::move(awaitable); }

    void task_completion_source_constructor_scheduler_post_throws()
    {
        throwing_scheduler scheduler{};
        async::task_completion_source<void> source{ scheduler };
        co_await_void(source.task());
        std::exception_ptr completionException{};
        std::ignore = source.try_set_value(completionException);
    }

    void task_completion_source_task_on_moved_from_source()
    {
        async::task_completion_source<void> source{};
        async::task_completion_source<void> moved{ std::move(source) };
        std::ignore = source.task();
    }

    async::task<void> co_await_void_resume_on(async::task<void> awaitable, throwing_scheduler& scheduler)
    {
        co_await awaitable.resume_on(scheduler);
    }

    void task_resume_on_post_throws_when_task_completes()
    {
        async::task_completion_source<void> source{};
        throwing_scheduler scheduler{};
        co_await_void_resume_on(source.task(), scheduler);
        std::exception_ptr completionException{};
        std::ignore = source.try_set_value(completionException);
    }

    void task_resume_on_post_throws_when_task_already_completed()
    {
        async::task_completion_source<void> source{};
        source.set_value();
        throwing_scheduler scheduler{};
        co_await_void_resume_on(source.task(), scheduler);
    }
}

int main(int argc, char* argv[])
{
    if (argc != 2)
    {
        std::fputs("usage: cpp-async-terminate-tests <scenario>\n", stderr);
        return 2;
    }

    std::set_terminate(exit_success_on_terminate);
    const std::string_view scenario{ argv[1] };

    try
    {
        if (scenario == "awaitable_then_continuation_throws_after_synchronous_completion")
        {
            awaitable_then_continuation_throws_after_synchronous_completion();
        }
        else if (scenario == "awaitable_then_continuation_throws_after_asynchronous_completion")
        {
            awaitable_then_continuation_throws_after_asynchronous_completion();
        }
        else if (scenario == "task_completion_source_constructor_scheduler_post_throws")
        {
            task_completion_source_constructor_scheduler_post_throws();
        }
        else if (scenario == "task_completion_source_task_on_moved_from_source")
        {
            task_completion_source_task_on_moved_from_source();
        }
        else if (scenario == "task_resume_on_post_throws_when_task_completes")
        {
            task_resume_on_post_throws_when_task_completes();
        }
        else if (scenario == "task_resume_on_post_throws_when_task_already_completed")
        {
            task_resume_on_post_throws_when_task_already_completed();
        }
        else
        {
            std::fputs("unknown scenario\n", stderr);
            return 2;
        }
    }
    catch (...)
    {
        std::fputs("an exception escaped instead of calling std::terminate\n", stderr);
        return 1;
    }

    std::fputs("returned without calling std::terminate\n", stderr);
    return 1;
}
