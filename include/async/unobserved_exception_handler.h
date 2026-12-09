// © Microsoft Corporation. All rights reserved.

#pragma once

#include <atomic>
#include <exception>

namespace async
{
    using unobserved_exception_handler = void (*)(std::exception_ptr) noexcept;
}

namespace async::details
{
    // An inline variable, so each module (on Windows, each DLL or EXE) that includes this header has its own handler.
    inline std::atomic<unobserved_exception_handler> unobservedExceptionHandler{ nullptr };

    inline void report_unobserved_exception(const std::exception_ptr& exception) noexcept
    {
        const unobserved_exception_handler handler{ unobservedExceptionHandler.load(std::memory_order_acquire) };

        if (handler)
        {
            handler(exception);
        }
    }
}

namespace async
{
    // Sets the function called with an exception from a task that nothing will observe, and returns the previous one.
    // nullptr (the default) drops such exceptions.
    inline unobserved_exception_handler set_unobserved_exception_handler(unobserved_exception_handler handler) noexcept
    {
        return details::unobservedExceptionHandler.exchange(handler, std::memory_order_acq_rel);
    }

    inline unobserved_exception_handler get_unobserved_exception_handler() noexcept
    {
        return details::unobservedExceptionHandler.load(std::memory_order_acquire);
    }
}
