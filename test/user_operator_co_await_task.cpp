// © Microsoft Corporation. All rights reserved.

// Compile-only: a user-declared non-template operator co_await for a task type is still selected over the library's,
// without ambiguity, as it was before task<T> had an operator co_await. This file has its own translation unit so the
// user's operator doesn't apply to the other tests.

#include <coroutine>
#include <type_traits>
#include <utility>
#include "async/task.h"

struct user_operator_co_await_result final
{
};

struct user_task_int_awaiter final
{
    [[nodiscard]] constexpr bool await_ready() const noexcept { return true; }

    constexpr void await_suspend(std::coroutine_handle<>) const noexcept {}

    [[nodiscard]] constexpr user_operator_co_await_result await_resume() const noexcept { return {}; }
};

user_task_int_awaiter operator co_await(const async::task<int>&) noexcept { return {}; }

async::task<void> co_await_task_int_with_user_operator_co_await(async::task<int> task, const async::task<int>& constTask)
{
    auto lvalue{ co_await task };
    static_assert(std::is_same_v<decltype(lvalue), user_operator_co_await_result>);
    auto rvalue{ co_await std::move(task) };
    static_assert(std::is_same_v<decltype(rvalue), user_operator_co_await_result>);
    auto constLvalue{ co_await constTask };
    static_assert(std::is_same_v<decltype(constLvalue), user_operator_co_await_result>);
}
