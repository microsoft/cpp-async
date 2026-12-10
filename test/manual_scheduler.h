// © Microsoft Corporation. All rights reserved.

#pragma once

#include <coroutine>
#include <cstddef>
#include <deque>

// A scheduler that queues posted coroutines until the test runs them, and destroys any it never ran. Not thread-safe.
struct manual_scheduler final
{
    manual_scheduler() noexcept = default;

    manual_scheduler(const manual_scheduler&) = delete;
    manual_scheduler& operator=(const manual_scheduler&) = delete;

    ~manual_scheduler() noexcept
    {
        for (std::coroutine_handle<> handle : m_handles)
        {
            handle.destroy();
        }
    }

    void post(std::coroutine_handle<> handle) { m_handles.push_back(handle); }

    [[nodiscard]] std::size_t pending() const noexcept { return m_handles.size(); }

    void run_all()
    {
        while (!m_handles.empty())
        {
            std::coroutine_handle<> handle{ m_handles.front() };
            m_handles.pop_front();
            handle.resume();
        }
    }

private:
    std::deque<std::coroutine_handle<>> m_handles;
};
