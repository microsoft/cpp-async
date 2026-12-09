// © Microsoft Corporation. All rights reserved.

#include <atomic>
#include <cassert>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <version>
#include <catch2/catch.hpp>
#include "async/awaitable_get.h"
#include "async/atomic_acq_rel.h"
#include "async/task.h"
#include "async/task_completion_source.h"
#include "awaitable_reference_value.h"
#include "awaitable_value.h"
#include "awaitable_value_member_operator_co_await.h"
#include "awaitable_value_non_member_operator_co_await.h"
#include "awaitable_value_resume_spy.h"
#include "awaitable_value_rvalue_member_operator_co_await.h"
#include "awaitable_value_throws.h"
#include "awaitable_void_resume_spy.h"
#include "awaitable_void_throws.h"
#include "callback_thread.h"
#include "no_default_constructor_move_only.h"
#include "simplejthread.h"

// The build defines CPP_ASYNC_TEST_COUNT_ALLOCATIONS only without sanitizers, whose runtimes replace these functions.
#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS) && defined(__cpp_lib_atomic_wait)
// Replace the global allocation functions to count this thread's heap allocations, so the tests can check that
// awaitable_get of a task<T> waits on the task itself rather than allocating a coroutine frame.
namespace
{
    thread_local std::size_t t_allocationCount{};

    void* counted_allocate(std::size_t size) noexcept
    {
        ++t_allocationCount;
        return std::malloc(size == 0 ? 1 : size);
    }

    void* counted_allocate_or_throw(std::size_t size)
    {
        void* allocation{ counted_allocate(size) };

        if (allocation == nullptr)
        {
            throw std::bad_alloc{};
        }

        return allocation;
    }
}

void* operator new(std::size_t size) { return counted_allocate_or_throw(size); }

void* operator new[](std::size_t size) { return counted_allocate_or_throw(size); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return counted_allocate(size); }

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return counted_allocate(size); }

void operator delete(void* allocation) noexcept { std::free(allocation); }

void operator delete[](void* allocation) noexcept { std::free(allocation); }

void operator delete(void* allocation, std::size_t) noexcept { std::free(allocation); }

void operator delete[](void* allocation, std::size_t) noexcept { std::free(allocation); }

void operator delete(void* allocation, const std::nothrow_t&) noexcept { std::free(allocation); }

void operator delete[](void* allocation, const std::nothrow_t&) noexcept { std::free(allocation); }
#endif

TEST_CASE("awaitable_get<void> waits until resume from suspension")
{
    // Arrange
    callback_thread callbackThread{};
    async::details::atomic_acq_rel<bool> waited{ false };
    auto awaitable = awaitable_void_resume_spy(callbackThread, waited);

    // Act
    async::awaitable_get(std::move(awaitable));

    // Assert
    REQUIRE(waited.load());
}

TEST_CASE("awaitable_get<void> throws if awaitable throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    std::exception_ptr thrown{ std::make_exception_ptr(expected) };
    std::exception_ptr actual{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(awaitable_void_throws{ thrown }), std::runtime_error,
        Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<T> waits until resume from suspension")
{
    // Arrange
    callback_thread callbackThread{};
    async::details::atomic_acq_rel<bool> waited{ false };
    constexpr bool unusedValue{ true };
    auto awaitable = awaitable_value_resume_spy(callbackThread, waited, unusedValue);

    // Act
    async::awaitable_get(std::move(awaitable));

    // Assert
    REQUIRE(waited.load());
}

TEST_CASE("awaitable_get<T> throws if awaitable throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    std::exception_ptr thrown{ std::make_exception_ptr(expected) };
    std::exception_ptr actual{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(awaitable_value_throws<bool>{ thrown }), std::runtime_error,
        Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<T> returns awaitable value")
{
    // Arrange
    constexpr std::string_view expected{ "expected" };
    std::unique_ptr<std::string_view> verifyMoveOnlyTypeWorksAtCompileTime{ std::make_unique<std::string_view>(
        expected) };
    auto awaitable = awaitable_value(std::move(verifyMoveOnlyTypeWorksAtCompileTime));

    // Act
    std::unique_ptr<std::string_view> actual{ async::awaitable_get(std::move(awaitable)) };

    // Assert
    REQUIRE(expected == *actual);
}

TEST_CASE("awaitable_get<T&> waits until resume from suspension")
{
    // Arrange
    callback_thread callbackThread{};
    async::details::atomic_acq_rel<bool> waited{ false };
    bool unusedValueStorage{ true };
    bool& unusedValue{ unusedValueStorage };
    auto awaitable = awaitable_value_resume_spy<bool&>(callbackThread, waited, unusedValue);

    // Act
    async::awaitable_get(std::move(awaitable));

    // Assert
    REQUIRE(waited.load());
}

TEST_CASE("awaitable_get<T&> throws if awaitable throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    std::exception_ptr thrown{ std::make_exception_ptr(expected) };
    std::exception_ptr actual{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(awaitable_value_throws<bool&>{ thrown }), std::runtime_error,
        Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<T&> returns awaitable value")
{
    // Arrange
    int storage{ 123 };
    int& expected{ storage };
    auto awaitable = awaitable_reference_value(expected);

    // Act
    int& actual{ async::awaitable_get(std::move(awaitable)) };

    // Assert
    expected = 456; // ensure not a distinct copy
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<T!has_default_ctor> returns awaitable value")
{
    // Arrange
    constexpr int expected{ 123 };
    auto awaitable = awaitable_value(no_default_constructor_move_only{ expected });

    // Act
    no_default_constructor_move_only actual{ async::awaitable_get(std::move(awaitable)) };

    // Assert
    REQUIRE(expected == actual.get());
}

TEST_CASE("awaitable_get<T w/member operator co_await> returns awaitable value")
{
    // Arrange
    constexpr int expected{ 123 };

    // Act
    int actual{ async::awaitable_get(awaitable_value_member_operator_co_await{ expected }) };

    // Assert
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<T w/non-member operator co_await> returns awaitable value")
{
    // Arrange
    constexpr int expected{ 123 };

    // Act
    int actual{ async::awaitable_get(awaitable_value_non_member_operator_co_await{ expected }) };

    // Assert
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<T w/rvalue-qualified member operator co_await> returns awaitable value")
{
    // Arrange
    constexpr int expected{ 123 };
    static_assert(std::is_same_v<async::awaitable_resume_t<awaitable_value_rvalue_member_operator_co_await<int>>, int>);

    // Act
    int actual{ async::awaitable_get(awaitable_value_rvalue_member_operator_co_await{ expected }) };

    // Assert
    REQUIRE(expected == actual);
}

namespace
{
    constexpr std::chrono::milliseconds completeLaterDelay{ 20 };

    template <typename T>
    async::task<T> task_value_co_await_resume_spy(callback_thread& callbackThread,
        async::details::atomic_acq_rel<bool>& waited, T value)
    {
        co_return co_await awaitable_value_resume_spy<T>(callbackThread, waited, std::forward<T>(value));
    }

    async::task<void> task_void_co_await_throws(std::exception_ptr exception)
    {
        co_await awaitable_void_throws{ exception };
    }

    template <typename T>
    async::task<T> task_value_after_signal(async::task<void> signal, T value)
    {
        co_await signal;
        co_return value;
    }
}

#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS) && defined(__cpp_lib_atomic_wait)
TEST_CASE("awaitable_get<T> of a completed task<T> does not allocate")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    promise.set_value(expected);
    const std::size_t allocationsBefore{ t_allocationCount };

    // Act
    int actual{ async::awaitable_get(task) };

    // Assert
    const std::size_t allocations{ t_allocationCount - allocationsBefore };
    REQUIRE(allocations == 0);
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<void> of a task<void> completed later does not allocate on the waiting thread")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    simplejthread setValueThread{ [&promise]() {
        std::this_thread::sleep_for(completeLaterDelay);
        promise.set_value();
    } };
    const std::size_t allocationsBefore{ t_allocationCount };

    // Act
    async::awaitable_get(task);

    // Assert
    const std::size_t allocations{ t_allocationCount - allocationsBefore };
    REQUIRE(allocations == 0);
}
#endif

TEST_CASE("awaitable_get<T> of a completed task<T> returns its value")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<int> promise{};
    promise.set_value(expected);

    // Act
    int actual{ async::awaitable_get(promise.task()) };

    // Assert
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<void> of a completed task<void> returns")
{
    // Arrange
    async::task_completion_source<void> promise{};
    promise.set_value();

    // Act & Assert
    REQUIRE_NOTHROW(async::awaitable_get(promise.task()));
}

TEST_CASE("awaitable_get<T> of a task<T> waits until it completes on another thread")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    simplejthread setValueThread{ [&promise]() {
        std::this_thread::sleep_for(completeLaterDelay);
        promise.set_value(expected);
    } };

    // Act
    int actual{ async::awaitable_get(std::move(task)) };

    // Assert
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<void> of a task<void> waits until it completes on another thread")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::details::atomic_acq_rel<bool> set{ false };
    simplejthread setValueThread{ [&promise, &set]() {
        std::this_thread::sleep_for(completeLaterDelay);
        set = true;
        promise.set_value();
    } };

    // Act
    async::awaitable_get(promise.task());

    // Assert
    REQUIRE(set.load());
}

TEST_CASE("awaitable_get<T> of a task<T> waits until its coroutine resumes from suspension")
{
    // Arrange
    constexpr int expected{ 123 };
    callback_thread callbackThread{};
    async::details::atomic_acq_rel<bool> waited{ false };
    async::task<int> task{ task_value_co_await_resume_spy(callbackThread, waited, expected) };

    // Act
    int actual{ async::awaitable_get(std::move(task)) };

    // Assert
    REQUIRE(waited.load());
    REQUIRE(expected == actual);
}

TEST_CASE("awaitable_get<T> of a task<T> throws if the task completed with an exception")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task_completion_source<int> promise{};
    promise.set_exception(std::make_exception_ptr(expected));

    // Act & Assert
    REQUIRE_THROWS_MATCHES(
        async::awaitable_get(promise.task()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<void> of a task<void> throws if its coroutine throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task<void> task{ task_void_co_await_throws(std::make_exception_ptr(expected)) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(task), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<T> of a task<T> throws if the task completes with an exception on another thread")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task_completion_source<int> promise{};
    simplejthread setExceptionThread{ [&promise, &expected]() {
        std::this_thread::sleep_for(completeLaterDelay);
        promise.set_exception(std::make_exception_ptr(expected));
    } };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(
        async::awaitable_get(promise.task()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("awaitable_get<T!has_default_ctor> of a task waits until it completes on another thread")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<no_default_constructor_move_only> promise{};
    simplejthread setValueThread{ [&promise]() {
        std::this_thread::sleep_for(completeLaterDelay);
        promise.set_value(no_default_constructor_move_only{ expected });
    } };

    // Act
    no_default_constructor_move_only actual{ async::awaitable_get(promise.task()) };

    // Assert
    REQUIRE(expected == actual.get());
}

TEST_CASE("awaitable_get<T> of a task<T> already consumed by await_resume() throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    promise.set_value(123);

    if (!task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    static_cast<void>(task.await_resume());

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(task), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

TEST_CASE("awaitable_get<void> of a task<void> already consumed by awaitable_get throws")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    promise.set_value();
    async::awaitable_get(task);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(task), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

TEST_CASE("awaitable_get<T> of a task<T> that already has a continuation throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };

    if (!task.await_suspend(std::noop_coroutine()))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(async::awaitable_get(task), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
}

TEST_CASE("awaitable_get<T> of a task<T> and a concurrent await_suspend() fail as two awaiters do")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    int getValue{};
    std::exception_ptr getException{};
    std::exception_ptr suspendException{};
    std::thread getThread{ [task, &getValue, &getException]() {
        try
        {
            getValue = async::awaitable_get(task);
        }
        catch (...)
        {
            getException = std::current_exception();
        }
    } };
    std::this_thread::sleep_for(completeLaterDelay);

    // Act
    try
    {
        static_cast<void>(task.await_suspend(std::noop_coroutine()));
    }
    catch (...)
    {
        suspendException = std::current_exception();
    }

    if (suspendException)
    {
        // awaitable_get came first and is waiting.
        promise.set_value(expected);
        getThread.join();
    }
    else
    {
        // await_suspend() came first; awaitable_get fails without waiting.
        getThread.join();
        promise.set_value(expected);
    }

    // Assert
    REQUIRE((getException == nullptr) != (suspendException == nullptr));
    REQUIRE_THROWS_MATCHES(std::rethrow_exception(getException ? getException : suspendException),
        std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));

    if (!getException)
    {
        REQUIRE(expected == getValue);
    }
}

TEST_CASE("awaitable_get<T> of a task<T> completed concurrently returns its value (stress)")
{
    // Arrange
    constexpr int iterations{ 300 };
    int mismatches{};

    // Act
    for (int iteration{}; iteration < iterations; ++iteration)
    {
        // The completer is a task_completion_source.
        {
            async::task_completion_source<int> promise{};
            async::task<int> task{ promise.task() };
            simplejthread setValueThread{ [&promise, iteration]() { promise.set_value(iteration); } };

            if (async::awaitable_get(std::move(task)) != iteration)
            {
                ++mismatches;
            }
        }

        // The completer is a coroutine, which holds the last reference to the task state once awaitable_get returns.
        {
            async::task_completion_source<void> signal{};
            async::task<int> task{ task_value_after_signal(signal.task(), iteration) };
            simplejthread setValueThread{ [&signal]() { signal.set_value(); } };

            if (async::awaitable_get(std::move(task)) != iteration)
            {
                ++mismatches;
            }
        }
    }

    // Assert
    REQUIRE(mismatches == 0);
}

TEST_CASE("awaitable_get<T> of a task<T> allows destroying its task_completion_source while set_value returns (stress)")
{
    // Arrange
    constexpr int iterations{ 300 };
    int mismatches{};

    // Act
    for (int iteration{}; iteration < iterations; ++iteration)
    {
        auto promise{ std::make_unique<async::task_completion_source<int>>() };
        async::task_completion_source<int>& producer{ *promise };
        simplejthread setValueThread{ [&producer, iteration]() { producer.set_value(iteration); } };

        // Once awaitable_get returns, the task and the source hold the only references to the task state, and both
        // are gone while the producer thread may still be inside set_value.
        int actual{ async::awaitable_get(promise->task()) };
        promise.reset();

        if (actual != iteration)
        {
            ++mismatches;
        }
    }

    // Assert
    REQUIRE(mismatches == 0);
}

TEST_CASE("awaitable_get<task<T>> names a single function")
{
    // Act
    auto function = &async::awaitable_get<async::task<int>>;

    // Assert
    static_assert(std::is_same_v<decltype(function), int (*)(async::task<int>)>);
    REQUIRE(function != nullptr);
}
