// © Microsoft Corporation. All rights reserved.

#pragma once

#include <cassert>
#include <coroutine>
#include <utility>

template <typename T>
struct awaitable_value_rvalue_member_operator_co_await final
{
    explicit awaitable_value_rvalue_member_operator_co_await(T value) : m_value{ std::move(value) } {}

    struct awaitable final
    {
        explicit awaitable(T value) : m_value{ std::move(value) } {}

        [[nodiscard]] constexpr bool await_ready() const noexcept { return true; }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<>) const noexcept
        {
            assert(false);
            return false;
        }

        [[nodiscard]] T await_resume() noexcept { return std::move(m_value); }

    private:
        T m_value;
    };

    awaitable operator co_await() && { return awaitable{ std::move(m_value) }; }

private:
    T m_value;
};
