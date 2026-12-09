// © Microsoft Corporation. All rights reserved.

#pragma once

#include <atomic>
#include <exception>
#include "async/unobserved_exception_handler.h"

// Installs a handler that records the unobserved exceptions it receives, and restores the previous handler when
// destroyed. Only one may exist at a time.
struct unobserved_exception_handler_spy final
{
    unobserved_exception_handler_spy() noexcept :
        m_previous{ async::set_unobserved_exception_handler(&unobserved_exception_handler_spy::record) }
    {
        s_calls = 0;
        s_exception = {};
    }

    unobserved_exception_handler_spy(const unobserved_exception_handler_spy&) = delete;
    unobserved_exception_handler_spy& operator=(const unobserved_exception_handler_spy&) = delete;

    ~unobserved_exception_handler_spy() noexcept
    {
        async::set_unobserved_exception_handler(m_previous);
        s_exception = {};
    }

    [[nodiscard]] int calls() const noexcept { return s_calls; }

    [[nodiscard]] std::exception_ptr exception() const noexcept { return s_exception; }

private:
    static void record(std::exception_ptr exception) noexcept
    {
        s_exception = exception;
        ++s_calls;
    }

    static inline std::atomic<int> s_calls{ 0 };
    static inline std::exception_ptr s_exception{};

    async::unobserved_exception_handler m_previous;
};
