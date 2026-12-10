// © Microsoft Corporation. All rights reserved.

// Tests for how a task<T> holds its state: reference-counted by the task's copies and its coroutine, and safe under
// concurrent completion, copying, dropping and external destruction.

#include <atomic>
#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#include <catch2/catch.hpp>
#include "async/awaitable_get.h"
#include "async/task.h"
#include "async/task_completion_source.h"
#include "allocation_counter.h"
#include "incomplete_result.h"
#include "manual_scheduler.h"
#include "unobserved_exception_handler_spy.h"

struct incomplete_result final
{
    int value;
};

namespace
{
    async::task<incomplete_result> incomplete_result_co_return(int value) { co_return incomplete_result{ value }; }
}

TEST_CASE("task<T> copies can be made, assigned and destroyed where T is incomplete")
{
    // Arrange
    async::task<incomplete_result> task{ incomplete_result_co_return(123) };

    // Act
    copy_assign_and_destroy(task);

    // Assert
    REQUIRE(task.await_resume().value == 123);
}

namespace
{
    async::task<int> value_co_return(int value) { co_return value; }

    async::task<int> value_co_await_plus_one(async::task<int> awaitable) { co_return co_await awaitable + 1; }

    async::task<int> value_co_await(async::task<int> awaitable) { co_return co_await awaitable; }

    // Stores the suspending coroutine's handle, so the test can resume or destroy it.
    struct suspend_into final
    {
        std::coroutine_handle<>* handle;

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> suspending) const noexcept { *handle = suspending; }

        constexpr void await_resume() const noexcept {}
    };

    async::task<int> value_after_suspend_into(std::coroutine_handle<>* handle, int value)
    {
        co_await suspend_into{ handle };
        co_return value;
    }

    // A coroutine whose frame the test owns, so it can destroy the frame while the coroutine is suspended.
    struct owned_coroutine final
    {
        struct promise_type final
        {
            owned_coroutine get_return_object() noexcept
            {
                return owned_coroutine{ std::coroutine_handle<promise_type>::from_promise(*this) };
            }

            constexpr std::suspend_never initial_suspend() const noexcept { return {}; }

            constexpr std::suspend_always final_suspend() const noexcept { return {}; }

            constexpr void return_void() const noexcept {}

            void unhandled_exception() const noexcept { std::terminate(); }
        };

        std::coroutine_handle<promise_type> handle;
    };

    owned_coroutine owned_co_await(async::task<int> awaitable, bool& resumed)
    {
        (void)co_await awaitable;
        resumed = true;
    }

    owned_coroutine owned_co_await_void(async::task<void> awaitable, bool& resumed)
    {
        co_await awaitable;
        resumed = true;
    }

    owned_coroutine owned_co_await_resume_on(async::task<int> awaitable, manual_scheduler& scheduler, bool& resumed)
    {
        (void)co_await awaitable.resume_on(scheduler);
        resumed = true;
    }

    // Awaits the caller's object itself, so the test can reassign or move from it while the coroutine is suspended.
    template <typename Awaitable>
    owned_coroutine owned_co_await_lvalue(Awaitable& awaitable, bool& resumed)
    {
        (void)co_await awaitable;
        resumed = true;
    }

    using task_int_resume_on_type =
        decltype(std::declval<async::task<int>&>().resume_on(std::declval<manual_scheduler&>()));
}

#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS)
TEST_CASE("task_completion_source<T> makes one allocation, shared by its copies and their tasks")
{
    // Arrange
    const std::size_t allocationsBefore{ this_thread_allocation_count() };

    // Act
    async::task_completion_source<int> promise{};
    async::task_completion_source<int> copy{ promise };
    async::task<int> task{ copy.task() };
    promise.set_value(123);
    const std::size_t allocations{ this_thread_allocation_count() - allocationsBefore };

    // Assert
    REQUIRE(allocations == 1);
    REQUIRE(task.await_resume() == 123);
}
#endif

TEST_CASE("task<T> does not resume an awaiting coroutine destroyed while holding the task's last copy")
{
    // Arrange
    std::coroutine_handle<> producer{};
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await(value_after_suspend_into(&producer, 123), resumed) };
    REQUIRE(!awaiting.handle.done());

    // Act
    awaiting.handle.destroy();
    producer.resume();

    // Assert
    REQUIRE(!resumed);
}

TEST_CASE("task<T> does not resume an awaiting coroutine destroyed while another copy of the task exists")
{
    // Arrange
    std::coroutine_handle<> producer{};
    async::task<int> task{ value_after_suspend_into(&producer, 123) };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await(task, resumed) };
    REQUIRE(!awaiting.handle.done());

    // Act
    awaiting.handle.destroy();
    producer.resume();

    // Assert
    REQUIRE(!resumed);
    REQUIRE(task.await_ready());
    REQUIRE(task.await_resume() == 123);
}

TEST_CASE("task_completion_source<T> does not resume an awaiting coroutine destroyed while suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await(promise.task(), resumed) };
    REQUIRE(!awaiting.handle.done());

    // Act
    awaiting.handle.destroy();
    promise.set_value(123);

    // Assert
    REQUIRE(!resumed);
}

TEST_CASE("task_completion_source<void> does not resume an awaiting coroutine destroyed while suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_void(task, resumed) };
    REQUIRE(!awaiting.handle.done());

    // Act
    awaiting.handle.destroy();
    promise.set_value();

    // Assert
    REQUIRE(!resumed);
    REQUIRE(task.await_ready());
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task<T>.resume_on() does not post an awaiting coroutine destroyed before the task completes")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_resume_on(task, scheduler, resumed) };
    REQUIRE(!awaiting.handle.done());

    // Act
    awaiting.handle.destroy();
    promise.set_value(123);

    // Assert
    REQUIRE(scheduler.pending() == 0);
    REQUIRE(!resumed);
    REQUIRE(task.await_resume() == 123);
}

TEST_CASE("task<T> does not resume an awaiting coroutine destroyed after the awaited task variable is reassigned")
{
    // Arrange
    async::task_completion_source<int> original{};
    async::task_completion_source<int> other{};
    async::task<int> task{ original.task() };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_lvalue(task, resumed) };
    REQUIRE(!awaiting.handle.done());
    task = other.task();

    // Act
    awaiting.handle.destroy();
    original.set_value(123);

    // Assert
    REQUIRE(!resumed);
    REQUIRE(!task.await_ready());
}

TEST_CASE("task<T> does not resume an awaiting coroutine destroyed after the awaited task variable is moved from")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_lvalue(task, resumed) };
    REQUIRE(!awaiting.handle.done());
    async::task<int> moved{ std::move(task) };

    // Act
    awaiting.handle.destroy();
    promise.set_value(123);

    // Assert
    REQUIRE(!resumed);
    REQUIRE(moved.await_resume() == 123);
}

TEST_CASE("task<T> resumes an awaiting coroutine with the original task's result after the variable is reassigned")
{
    // Arrange
    async::task_completion_source<int> original{};
    async::task_completion_source<int> other{};
    async::task<int> task{ original.task() };
    std::optional<int> value{};
    owned_coroutine awaiting{ [](async::task<int>& awaitable, std::optional<int>& result) -> owned_coroutine {
        result = co_await awaitable;
    }(task, value) };
    task = other.task();

    // Act
    original.set_value(123);

    // Assert
    REQUIRE(awaiting.handle.done());
    REQUIRE(value == 123);
    REQUIRE(!task.await_ready());
    awaiting.handle.destroy();
}

TEST_CASE("task<T>.resume_on() does not post an awaiting coroutine destroyed after the awaitable is reassigned")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> original{};
    async::task_completion_source<int> other{};
    task_int_resume_on_type awaitable{ original.task().resume_on(scheduler) };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_lvalue(awaitable, resumed) };
    REQUIRE(!awaiting.handle.done());
    awaitable = other.task().resume_on(scheduler);

    // Act
    awaiting.handle.destroy();
    original.set_value(123);

    // Assert
    REQUIRE(scheduler.pending() == 0);
    REQUIRE(!resumed);
}

TEST_CASE("task<T>.resume_on() does not post an awaiting coroutine destroyed after the awaitable is moved from")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    task_int_resume_on_type awaitable{ promise.task().resume_on(scheduler) };
    bool resumed{ false };
    owned_coroutine awaiting{ owned_co_await_lvalue(awaitable, resumed) };
    REQUIRE(!awaiting.handle.done());
    task_int_resume_on_type moved{ std::move(awaitable) };

    // Act
    awaiting.handle.destroy();
    promise.set_value(123);

    // Assert
    REQUIRE(scheduler.pending() == 0);
    REQUIRE(!resumed);
}

TEST_CASE("task<T>.resume_on() resumes an awaiting coroutine with the original task's result after the awaitable is "
          "reassigned")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> original{};
    async::task_completion_source<int> other{};
    task_int_resume_on_type awaitable{ original.task().resume_on(scheduler) };
    std::optional<int> value{};
    owned_coroutine awaiting{ [](task_int_resume_on_type& resumeOn, std::optional<int>& result) -> owned_coroutine {
        result = co_await resumeOn;
    }(awaitable, value) };
    awaitable = other.task().resume_on(scheduler);
    original.set_value(123);

    // Act
    scheduler.run_all();

    // Assert
    REQUIRE(awaiting.handle.done());
    REQUIRE(value == 123);
    awaiting.handle.destroy();
}

TEST_CASE("task<T> copies and assignments share one result")
{
    // Arrange
    async::task<int> original{ value_co_return(123) };

    // Act
    async::task<int> copy{ original };
    async::task<int> assigned{ value_co_return(0) };
    assigned = copy;
    async::task<int> moved{ std::move(copy) };
    async::task<int>& self{ assigned };
    assigned = self;
    original = std::move(moved);

    // Assert
    REQUIRE(assigned.await_ready());
    REQUIRE(assigned.await_resume() == 123);
    REQUIRE_THROWS_AS(original.await_resume(), std::runtime_error);
}

namespace
{
    // Blocks each caller of arrive_and_wait until count callers have arrived, then starts over (std::barrier is C++20).
    struct thread_barrier final
    {
        explicit thread_barrier(std::size_t count) noexcept : m_count{ count } {}

        thread_barrier(const thread_barrier&) = delete;
        thread_barrier& operator=(const thread_barrier&) = delete;

        void arrive_and_wait()
        {
            std::unique_lock<std::mutex> lock{ m_mutex };
            const std::size_t generation{ m_generation };

            if (++m_arrived == m_count)
            {
                m_arrived = 0;
                ++m_generation;
                m_released.notify_all();
                return;
            }

            m_released.wait(lock, [&] { return m_generation != generation; });
        }

    private:
        std::mutex m_mutex;
        std::condition_variable m_released;
        const std::size_t m_count;
        std::size_t m_arrived{};
        std::size_t m_generation{};
    };

    // Threads that each run one job per round, all released at once, so the jobs race.
    struct racing_threads final
    {
        explicit racing_threads(std::size_t count) : m_start{ count + 1 }, m_end{ count + 1 }, m_jobs(count)
        {
            for (std::size_t index{}; index < count; ++index)
            {
                m_threads.emplace_back([this, index] {
                    for (;;)
                    {
                        m_start.arrive_and_wait();

                        if (m_stop)
                        {
                            return;
                        }

                        m_jobs[index]();
                        m_end.arrive_and_wait();
                    }
                });
            }
        }

        racing_threads(const racing_threads&) = delete;
        racing_threads& operator=(const racing_threads&) = delete;

        ~racing_threads() noexcept
        {
            m_stop = true;
            m_start.arrive_and_wait();

            for (std::thread& thread : m_threads)
            {
                thread.join();
            }
        }

        void race(std::vector<std::function<void()>> jobs)
        {
            REQUIRE(jobs.size() == m_jobs.size());
            m_jobs = std::move(jobs);
            m_start.arrive_and_wait();
            m_end.arrive_and_wait();
        }

    private:
        thread_barrier m_start;
        thread_barrier m_end;
        std::vector<std::function<void()>> m_jobs;
        std::vector<std::thread> m_threads;
        bool m_stop{ false };
    };

    // Spins for a varying short time, so racing jobs start in varying orders.
    void jitter(unsigned seed) noexcept
    {
        volatile unsigned spins{ ((seed * 1103515245u + 12345u) >> 16) % 64 };

        while (spins != 0)
        {
            spins = spins - 1;
        }
    }

    // Holds the one coroutine a resume_on posts, for the test to resume.
    struct holding_scheduler final
    {
        std::atomic<void*> posted{ nullptr };

        void post(std::coroutine_handle<> handle) noexcept
        {
            posted.store(handle.address(), std::memory_order_release);
        }
    };

    async::task<int> value_co_await_resume_on(async::task<int> awaitable, holding_scheduler& scheduler)
    {
        co_return co_await awaitable.resume_on(scheduler);
    }

    constexpr int raceIterations{ 2000 };
}

TEST_CASE("task<T> state stays consistent when completion races co_await, copies and drops")
{
    racing_threads two{ 2 };
    racing_threads three{ 3 };

    for (int iteration{}; iteration < raceIterations; ++iteration)
    {
        const unsigned seed{ static_cast<unsigned>(iteration) * 2654435761u };

        // co_await races completion on another thread, while a third thread drops a copy.
        {
            async::task_completion_source<int> promise{};
            std::optional<async::task<int>> producer{ value_co_await_plus_one(promise.task()) };
            std::optional<async::task<int>> copy{ *producer };
            std::optional<async::task<int>> consumer{};
            three.race({ [&] {
                            jitter(seed);
                            promise.set_value(iteration);
                        },
                [&] {
                    jitter(seed >> 3);
                    consumer.emplace(value_co_await(std::move(*producer)));
                    producer.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    copy.reset();
                } });
            REQUIRE(async::awaitable_get(*consumer) == iteration + 1);
        }

        // Completion races dropping the last task, so the coroutine may find no task left.
        {
            async::task_completion_source<int> promise{};
            std::optional<async::task<int>> producer{ value_co_await_plus_one(promise.task()) };
            two.race({ [&] {
                          jitter(seed);
                          promise.set_value(iteration);
                      },
                [&] {
                    jitter(seed >> 3);
                    producer.reset();
                } });
        }

        // awaitable_get races completion.
        {
            async::task_completion_source<int> promise{};
            async::task<int> producer{ value_co_await_plus_one(promise.task()) };
            two.race({ [&] {
                          jitter(seed);
                          promise.set_value(iteration);
                      },
                [&] {
                    jitter(seed >> 3);
                    REQUIRE(async::awaitable_get(producer) == iteration + 1);
                } });
        }

        // resume_on races completion; the coroutine is then resumed on a third thread.
        {
            holding_scheduler scheduler{};
            async::task_completion_source<int> promise{};
            std::optional<async::task<int>> producer{ value_co_await_plus_one(promise.task()) };
            std::optional<async::task<int>> consumer{};
            two.race({ [&] {
                          jitter(seed);
                          promise.set_value(iteration);
                      },
                [&] {
                    jitter(seed >> 3);
                    consumer.emplace(value_co_await_resume_on(std::move(*producer), scheduler));
                    producer.reset();
                } });
            void* const posted{ scheduler.posted.load(std::memory_order_acquire) };
            REQUIRE(posted != nullptr);
            std::thread{ [posted] { std::coroutine_handle<>::from_address(posted).resume(); } }.join();
            REQUIRE(async::awaitable_get(*consumer) == iteration + 1);
        }

        // A suspended coroutine is destroyed externally while two copies of its task are dropped on other threads.
        {
            std::coroutine_handle<> handle{};
            std::optional<async::task<int>> first{ value_after_suspend_into(&handle, iteration) };
            std::optional<async::task<int>> second{ *first };
            three.race({ [&] {
                            jitter(seed);
                            handle.destroy();
                        },
                [&] {
                    jitter(seed >> 3);
                    first.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    second.reset();
                } });
        }
    }
}

TEST_CASE("task_completion_source<T> state stays consistent when setters race waiters, copies and drops")
{
    racing_threads three{ 3 };

    for (int iteration{}; iteration < raceIterations; ++iteration)
    {
        const unsigned seed{ static_cast<unsigned>(iteration) * 2654435761u };

        // Two copies race to set, while a third copy is dropped; exactly one wins.
        {
            std::optional<async::task_completion_source<int>> promise{ std::in_place };
            async::task_completion_source<int> first{ *promise };
            async::task_completion_source<int> second{ *promise };
            async::task<int> consumer{ value_co_await(promise->task()) };
            bool firstSet{};
            bool secondSet{};
            three.race({ [&] {
                            jitter(seed);
                            std::exception_ptr completionException{};
                            firstSet = first.try_set_value(1, completionException);
                        },
                [&] {
                    jitter(seed >> 3);
                    std::exception_ptr completionException{};
                    secondSet = second.try_set_value(2, completionException);
                },
                [&] {
                    jitter(seed >> 6);
                    promise.reset();
                } });
            REQUIRE(firstSet != secondSet);
            REQUIRE(async::awaitable_get(consumer) == (firstSet ? 1 : 2));
        }

        // The woken waiter destroys the source and its tasks while the setter may still be completing, and a third
        // thread drops another task.
        {
            std::optional<async::task_completion_source<int>> promise{ std::in_place };
            async::task_completion_source<int>* const setter{ &*promise };
            std::optional<async::task<int>> waited{ promise->task() };
            std::optional<async::task<int>> extra{ promise->task() };
            three.race({ [&] {
                            jitter(seed);
                            setter->set_value(iteration);
                        },
                [&] {
                    jitter(seed >> 3);
                    REQUIRE(async::awaitable_get(*waited) == iteration);
                    waited.reset();
                    promise.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    extra.reset();
                } });
        }
    }
}

namespace
{
    void throw_runtime_error_if(bool condition)
    {
        if (condition)
        {
            throw std::runtime_error{ "expected" };
        }
    }

    async::task<int> throw_after_suspend_into(std::coroutine_handle<>* handle)
    {
        co_await suspend_into{ handle };
        throw_runtime_error_if(true);
        co_return 0;
    }

    // Counts the coroutines posted to it, and holds the last one for the test to resume.
    struct counting_scheduler final
    {
        std::atomic<int> posts{ 0 };
        std::atomic<void*> posted{ nullptr };

        void post(std::coroutine_handle<> handle) noexcept
        {
            posted.store(handle.address(), std::memory_order_release);
            posts.fetch_add(1, std::memory_order_acq_rel);
        }
    };
}

TEST_CASE("task<T> reports an unobserved exception exactly once when it races dropping the last task (stress)")
{
    racing_threads three{ 3 };
    unobserved_exception_handler_spy spy{};

    for (int iteration{}; iteration < raceIterations; ++iteration)
    {
        const unsigned seed{ static_cast<unsigned>(iteration) * 2654435761u };

        // The coroutine throws on one thread while two threads drop the task's two copies.
        {
            std::coroutine_handle<> handle{};
            std::optional<async::task<int>> first{ throw_after_suspend_into(&handle) };
            std::optional<async::task<int>> second{ *first };
            const int callsBefore{ spy.calls() };
            three.race({ [&] {
                            jitter(seed);
                            handle.resume();
                        },
                [&] {
                    jitter(seed >> 3);
                    first.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    second.reset();
                } });
            REQUIRE(spy.calls() == callsBefore + 1);
        }

        // set_exception on one thread while two threads drop the last task and the last source.
        {
            std::optional<async::task_completion_source<int>> promise{ std::in_place };
            async::task_completion_source<int> setter{ *promise };
            std::optional<async::task<int>> task{ promise->task() };
            const int callsBefore{ spy.calls() };
            three.race({ [&] {
                            jitter(seed);
                            setter.set_exception(std::make_exception_ptr(std::runtime_error{ "expected" }));
                            async::task_completion_source<int> dropped{ std::move(setter) };
                        },
                [&] {
                    jitter(seed >> 3);
                    task.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    promise.reset();
                } });
            REQUIRE(spy.calls() == callsBefore + 1);
        }

        // set_exception races awaitable_get, which observes it, so nothing is reported.
        {
            async::task_completion_source<int> promise{};
            std::optional<async::task<int>> task{ promise.task() };
            std::optional<async::task<int>> extra{ *task };
            const int callsBefore{ spy.calls() };
            three.race({ [&] {
                            jitter(seed);
                            promise.set_exception(std::make_exception_ptr(std::runtime_error{ "expected" }));
                        },
                [&] {
                    jitter(seed >> 3);
                    REQUIRE_THROWS_AS(async::awaitable_get(*task), std::runtime_error);
                    task.reset();
                },
                [&] {
                    jitter(seed >> 6);
                    extra.reset();
                } });
            REQUIRE(spy.calls() == callsBefore);
        }
    }
}

TEST_CASE("task_completion_source<T> constructed with a scheduler posts at most once when completion races co_await "
          "(stress)")
{
    racing_threads three{ 3 };

    for (int iteration{}; iteration < raceIterations; ++iteration)
    {
        const unsigned seed{ static_cast<unsigned>(iteration) * 2654435761u };
        counting_scheduler scheduler{};
        std::optional<async::task_completion_source<int>> promise{ std::in_place, scheduler };
        async::task_completion_source<int> setter{ *promise };
        async::task<int> task{ promise->task() };
        std::optional<async::task<int>> consumer{};
        three.race({ [&] {
                        jitter(seed);
                        std::exception_ptr completionException{};
                        REQUIRE(setter.try_set_value(iteration, completionException));
                        REQUIRE(!completionException);
                    },
            [&] {
                jitter(seed >> 3);
                consumer.emplace(value_co_await(std::move(task)));
            },
            [&] {
                jitter(seed >> 6);
                promise.reset();
            } });

        const int posts{ scheduler.posts.load(std::memory_order_acquire) };
        REQUIRE(posts <= 1);

        if (posts == 1)
        {
            REQUIRE(!consumer->await_ready());
            void* const posted{ scheduler.posted.load(std::memory_order_acquire) };
            std::thread{ [posted] { std::coroutine_handle<>::from_address(posted).resume(); } }.join();
        }

        REQUIRE(async::awaitable_get(*consumer) == iteration);
    }
}
