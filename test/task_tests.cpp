// © Microsoft Corporation. All rights reserved.

#include <condition_variable>
#include <coroutine>
#include <cstddef>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <catch2/catch.hpp>
#include "async/awaitable_get.h"
#include "async/awaitable_resume_t.h"
#include "async/awaitable_then.h"
#include "async/task.h"
#include "async/task_completion_source.h"
#include "async/to_future.h"
#include "async/event_signal.h"
#include "allocation_counter.h"
#include "awaitable_value_throws.h"
#include "awaitable_void_throws.h"
#include "callback_thread.h"
#include "manual_scheduler.h"
#include "no_default_constructor_move_only.h"
#include "simplejthread.h"
#include "unobserved_exception_handler_spy.h"

namespace
{
    async::task<void> task_void_co_return() { co_return; }
}

TEST_CASE("task<void>.await_ready() returns true when task does not suspend")
{
    // Arrange
    async::task<void> task{ task_void_co_return() };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(ready);
}

namespace
{
    // task<T> does not own its coroutine frame, so a test whose coroutine never resumes destroys the frame when this
    // goes out of scope.
    struct suspended_coroutine final
    {
        suspended_coroutine() = default;
        suspended_coroutine(const suspended_coroutine&) = delete;
        suspended_coroutine& operator=(const suspended_coroutine&) = delete;

        ~suspended_coroutine()
        {
            if (handle)
            {
                handle.destroy();
            }
        }

        std::coroutine_handle<> handle;
    };

    struct never_ready_awaitable_void final
    {
        suspended_coroutine& suspended;

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle) const noexcept { suspended.handle = handle; }

        void await_resume() const
        {
            assert(false);
            throw std::runtime_error{ "This awaitable never resumes." };
        }
    };

    template <typename Awaitable>
    async::task<void> task_void_co_await(Awaitable awaitable)
    {
        co_await awaitable;
    }
}

TEST_CASE("task<void>.await_ready() returns false when task suspends")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<void> task{ task_void_co_await(never_ready_awaitable_void{ frame }) };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(!ready);
}

TEST_CASE("task<void>.await_suspend() returns true when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<void> task{ task_void_co_await(never_ready_awaitable_void{ frame }) };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(suspended);
}

TEST_CASE("task<void>.await_suspend() returns false when task is not suspended")
{
    // Arrange
    async::task<void> task{ task_void_co_return() };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(!suspended);
}

namespace
{
    template <typename Awaitable, typename Continuation>
    async::task<void> task_void_co_await_then(Awaitable awaitable, Continuation continuation)
    {
        co_await awaitable;
        continuation();
    }
}

TEST_CASE("task<void>.await_suspend() does not run continuation when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::details::atomic_acq_rel<bool> run{ false };
    auto continuation = [&run]() { run = true; };

    // Act
    async::task<void> task{ task_void_co_await_then(never_ready_awaitable_void{ frame }, continuation) };

    // Assert
    REQUIRE(!run);
}

namespace
{
    struct suspend_to_paused_callback_thread_awaitable_void final
    {
        explicit suspend_to_paused_callback_thread_awaitable_void(callback_thread& thread) noexcept : m_thread{ thread }
        {
        }

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle) const noexcept { m_thread.callback(handle); }

        constexpr void await_resume() const noexcept {}

    private:
        callback_thread& m_thread;
    };
}

TEST_CASE("task<void>.await_suspend() runs continuation when task completes")
{
    // Arrange
    callback_thread callbackThread{};
    async::event_signal done{};
    auto continuation = [&done]() { done.set(); };
    async::task<void> task{ task_void_co_await_then(
        suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation) };

    // Act
    callbackThread.resume();

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

namespace
{
    struct capture_handle_awaitable_void final
    {
        constexpr explicit capture_handle_awaitable_void(std::coroutine_handle<>& handle) noexcept : m_handle{ handle }
        {
        }

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle) const noexcept { m_handle = handle; }

        constexpr void await_resume() const noexcept {}

    private:
        std::coroutine_handle<>& m_handle;
    };

    async::task<void> task_void_co_await_capture_handle(std::coroutine_handle<>& handle)
    {
        co_await capture_handle_awaitable_void{ handle };
    }

    async::task<void> task_void_co_await_suspending_task_twice(std::coroutine_handle<>& handle, bool& done)
    {
        co_await task_void_co_await_capture_handle(handle);
        co_await task_void_co_await_capture_handle(handle);
        done = true;
    }
}

TEST_CASE("task<void> co_await of a suspended task resumes awaiting coroutine when task completes")
{
    // Arrange
    std::coroutine_handle<> suspended{};
    bool done{ false };
    async::task<void> task{ task_void_co_await_suspending_task_twice(suspended, done) };

    // Act
    std::exchange(suspended, {}).resume();
    std::exchange(suspended, {}).resume();

    // Assert
    REQUIRE(done);
    REQUIRE(task.await_ready());
}

namespace
{
    struct scope_spy final
    {
        constexpr explicit scope_spy(bool& destroyed) noexcept : m_destroyed{ destroyed } {}

        ~scope_spy() noexcept { m_destroyed = true; }

    private:
        bool& m_destroyed;
    };

    template <typename Awaitable, typename Continuation>
    async::task<void> task_void_co_return_co_await_with_scope_then(
        bool& scopeDestroyed, Awaitable awaitable, Continuation continuation)
    {
        {
            scope_spy destroyBeforeContinue{ scopeDestroyed };
            co_await awaitable;
        }

        continuation();
        co_return;
    }
}

TEST_CASE("task<void>.await_suspend() does not run continuation before leaving coroutine scope")
{
    // Arrange
    bool scopeDestroyed{ false };
    bool scopeDestroyedDuringCompletion{};
    callback_thread callbackThread{};
    async::event_signal done{};
    auto continuation = [&scopeDestroyed, &scopeDestroyedDuringCompletion, &done]()
    {
        scopeDestroyedDuringCompletion = scopeDestroyed;
        done.set();
    };
    async::task<void> task{ task_void_co_return_co_await_with_scope_then(
        scopeDestroyed, suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation) };

    // Act
    callbackThread.resume();

    // Assert
    done.wait_for_or_throw(std::chrono::seconds{ 1 });
    REQUIRE(scopeDestroyedDuringCompletion);
}

TEST_CASE("task<void>.await_suspend() throws if another continuation is present")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<void> task{ task_void_co_await(never_ready_awaitable_void{ frame }) };
    std::noop_coroutine_handle firstHandle{ std::noop_coroutine() };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    if (!task.await_suspend(firstHandle))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_suspend(handle), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
}

TEST_CASE("task<void>.await_resume() does not throw when task does not throw")
{
    // Arrange
    async::task<void> task{ task_void_co_return() };

    // Act & Assert
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task<void>.await_resume() throws when task throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task<void> task{ task_void_co_await(awaitable_void_throws{ std::make_exception_ptr(expected) }) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<void>.await_resume() throws when called before completion")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<void> task{ task_void_co_await(never_ready_awaitable_void{ frame }) };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T>.await_resume() may not be called before await_ready() returns true."));
}

TEST_CASE("task<void>.await_resume() throws when called a second time")
{
    // Arrange
    async::task<void> task{ task_void_co_return() };

    if (!task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    task.await_resume();

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

namespace
{
    template <typename T>
    async::task<T> task_value_co_return(T value)
    {
        co_return value;
    }
}

TEST_CASE("task<T>.await_ready() returns true when task does not suspend")
{
    // Arrange
    constexpr int unusedValue{ 123 };
    async::task<int> task{ task_value_co_return(unusedValue) };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(ready);
}

namespace
{
    template <typename T>
    struct never_ready_awaitable_value final
    {
        suspended_coroutine& suspended;

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle) const noexcept { suspended.handle = handle; }

        [[nodiscard]] T await_resume() const
        {
            assert(false);
            throw std::runtime_error{ "This awaitable never resumes." };
        }
    };

    template <typename Awaitable>
    auto task_value_co_return_co_await(Awaitable awaitable) -> async::task<decltype(awaitable.await_resume())>
    {
        co_return co_await awaitable;
    }
}

TEST_CASE("task<T>.await_ready() returns false when task suspends")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int> task{ task_value_co_return_co_await(never_ready_awaitable_value<int>{ frame }) };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(!ready);
}

TEST_CASE("task<T>.await_suspend() returns true when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int> task{ task_value_co_return_co_await(never_ready_awaitable_value<int>{ frame }) };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(suspended);
}

TEST_CASE("task<T>.await_suspend() returns false when task is not suspended")
{
    // Arrange
    constexpr int unusedValue{ 123 };
    async::task<int> task{ task_value_co_return(unusedValue) };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(!suspended);
}

namespace
{
    template <typename Awaitable, typename Continuation, typename T>
    async::task<T> task_value_co_await_then(Awaitable awaitable, Continuation continuation, T result)
    {
        co_await awaitable;
        continuation();
        co_return result;
    }
}

TEST_CASE("task<T>.await_suspend() does not run continuation when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::details::atomic_acq_rel<bool> run{ false };
    auto continuation = [&run]() { run = true; };
    constexpr int unusedValue{ 123 };

    // Act
    async::task<int> task{ task_value_co_await_then(
        never_ready_awaitable_void{ frame }, continuation, unusedValue) };

    // Assert
    REQUIRE(!run);
}

TEST_CASE("task<T>.await_suspend() runs continuation when task completes")
{
    // Arrange
    callback_thread callbackThread{};
    async::event_signal done{};
    auto continuation = [&done]() { done.set(); };
    constexpr int unusedValue{ 123 };
    async::task<int> task{ task_value_co_await_then(
        suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation, unusedValue) };

    // Act
    callbackThread.resume();

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

namespace
{
    template <typename Awaitable, typename Continuation, typename T>
    async::task<T> task_value_co_await_with_scope_then(
        bool& scopeDestroyed, Awaitable awaitable, Continuation continuation, T result)
    {
        {
            scope_spy destroyBeforeContinue{ scopeDestroyed };
            co_await awaitable;
        }

        continuation();
        co_return result;
    }
}

TEST_CASE("task<T>.await_suspend() does not run continuation before leaving coroutine scope")
{
    // Arrange
    bool scopeDestroyed{ false };
    bool scopeDestroyedDuringCompletion{};
    callback_thread callbackThread{};
    constexpr int unusedValue{ 123 };
    async::event_signal done{};
    auto continuation = [&scopeDestroyed, &scopeDestroyedDuringCompletion, &done]()
    {
        scopeDestroyedDuringCompletion = scopeDestroyed;
        done.set();
    };
    async::task<int> task{ task_value_co_await_with_scope_then(scopeDestroyed,
        suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation, unusedValue) };

    // Act
    callbackThread.resume();

    // Assert
    done.wait_for_or_throw(std::chrono::seconds{ 1 });
    REQUIRE(scopeDestroyedDuringCompletion);
}

TEST_CASE("task<T>.await_suspend() throws if another continuation is present")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int> task{ task_value_co_return_co_await(never_ready_awaitable_value<int>{ frame }) };
    std::noop_coroutine_handle firstHandle{ std::noop_coroutine() };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    if (!task.await_suspend(firstHandle))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_suspend(handle), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
}

TEST_CASE("task<T>.await_resume() returns co_returned value")
{
    // Arrange
    constexpr std::string_view expected{ "expected" };
    std::unique_ptr<std::string_view> value{ std::make_unique<std::string_view>(expected) };
    async::task<std::unique_ptr<std::string_view>> task{ task_value_co_return(std::move(value)) };

    // Act & Assert
    std::unique_ptr<std::string_view> actual{ task.await_resume() };
    REQUIRE(expected == *actual);
}

TEST_CASE("task<T>.await_resume() throws when coroutine throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task<int> task{ task_value_co_return_co_await(
        awaitable_value_throws<int>{ std::make_exception_ptr(expected) }) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<T>.await_resume() throws when called before completion")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int> task{ task_value_co_return_co_await(never_ready_awaitable_value<int>{ frame }) };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T>.await_resume() may not be called before await_ready() returns true."));
}

TEST_CASE("task<T>.await_resume() throws when called a second time")
{
    // Arrange
    constexpr int value{ 123 };
    async::task<int> task{ task_value_co_return(value) };

    if (!task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    if (task.await_resume() != value)
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

TEST_CASE("task<T&>.await_ready() returns true when task does not suspend")
{
    // Arrange
    int unusedStorage{ 123 };
    int& unusedValue{ unusedStorage };
    async::task<int&> task{ task_value_co_return<int&>(unusedValue) };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(ready);
}

TEST_CASE("task<T&>.await_ready() returns false when task suspends")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int&> task{ task_value_co_return_co_await(never_ready_awaitable_value<int&>{ frame }) };

    // Act
    bool ready{ task.await_ready() };

    // Assert
    REQUIRE(!ready);
}

TEST_CASE("task<T&>.await_suspend() returns true when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int&> task{ task_value_co_return_co_await(never_ready_awaitable_value<int&>{ frame }) };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(suspended);
}

TEST_CASE("task<T&>.await_suspend() returns false when task is not suspended")
{
    // Arrange
    int unusedStorage{ 123 };
    int& unusedValue{ unusedStorage };
    async::task<int&> task{ task_value_co_return<int&>(unusedValue) };
    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act
    bool suspended{ task.await_suspend(handle) };

    // Assert
    REQUIRE(!suspended);
}

TEST_CASE("task<T&>.await_suspend() does not run continuation when task is suspended")
{
    // Arrange
    suspended_coroutine frame{};
    async::details::atomic_acq_rel<bool> run{ false };
    auto continuation = [&run]() { run = true; };
    int unusedStorage{ 123 };
    int& unusedValue{ unusedStorage };

    // Act
    async::task<int&> task{ task_value_co_await_then<never_ready_awaitable_void, decltype(continuation), int&>(
        never_ready_awaitable_void{ frame }, continuation, unusedValue) };

    // Assert
    REQUIRE(!run);
}

TEST_CASE("task<T&>.await_suspend() runs continuation when task completes")
{
    // Arrange
    callback_thread callbackThread{};
    int unusedStorage{ 123 };
    int& unusedValue{ unusedStorage };
    async::event_signal done{};
    auto continuation = [&done]() { done.set(); };
    async::task<int&> task{
        task_value_co_await_then<suspend_to_paused_callback_thread_awaitable_void, decltype(continuation), int&>(
            suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation, unusedValue)
    };

    // Act
    callbackThread.resume();

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task<T&>.await_suspend() does not run continuation before leaving coroutine scope")
{
    // Arrange
    bool scopeDestroyed{ false };
    bool scopeDestroyedDuringCompletion{};
    callback_thread callbackThread{};
    int unusedStorage{ 123 };
    int& unusedValue{ unusedStorage };
    async::event_signal done{};
    auto continuation = [&scopeDestroyed, &scopeDestroyedDuringCompletion, &done]()
    {
        scopeDestroyedDuringCompletion = scopeDestroyed;
        done.set();
    };
    async::task<int&> task{ task_value_co_await_with_scope_then<suspend_to_paused_callback_thread_awaitable_void,
        decltype(continuation), int&>(scopeDestroyed,
        suspend_to_paused_callback_thread_awaitable_void{ callbackThread }, continuation, unusedValue) };

    // Act
    callbackThread.resume();

    // Assert
    done.wait_for_or_throw(std::chrono::seconds{ 1 });
    REQUIRE(scopeDestroyedDuringCompletion);
}

TEST_CASE("task<T&>.await_suspend() throws if another continuation is present")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int&> task{ task_value_co_return_co_await(never_ready_awaitable_value<int&>{ frame }) };
    std::noop_coroutine_handle firstHandle{ std::noop_coroutine() };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    if (!task.await_suspend(firstHandle))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    std::noop_coroutine_handle handle{ std::noop_coroutine() };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_suspend(handle), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
}

TEST_CASE("task<T&>.await_resume() returns co_returned value")
{
    // Arrange
    int storage{ 123 };
    int& expected{ storage };
    async::task<int&> task{ task_value_co_return<int&>(expected) };

    // Act & Assert
    int& actual{ task.await_resume() };
    expected = 456; // ensure not a distinct copy
    REQUIRE(expected == actual);
}

TEST_CASE("task<T&>.await_resume() throws when coroutine throws")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    async::task<int&> task{ task_value_co_return_co_await(
        awaitable_value_throws<int&>{ std::make_exception_ptr(expected) }) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<T&>.await_resume() throws when called before completion")
{
    // Arrange
    suspended_coroutine frame{};
    async::task<int&> task{ task_value_co_return_co_await(never_ready_awaitable_value<int&>{ frame }) };

    if (task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T>.await_resume() may not be called before await_ready() returns true."));
}

TEST_CASE("task<T&>.await_resume() throws when called a second time")
{
    // Arrange
    int storage{ 123 };
    int& value{ storage };
    async::task<int&> task{ task_value_co_return<int&>(value) };

    if (!task.await_ready())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    if (task.await_resume() != value)
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act & Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

TEST_CASE("task<T!has_default_ctor>.await_resume() returns co_returned value")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task<no_default_constructor_move_only> task{ task_value_co_return(
        no_default_constructor_move_only{ expected }) };

    // Act
    no_default_constructor_move_only actual{ task.await_resume() };

    // Assert
    REQUIRE(expected == actual.get());
}

namespace
{
    void first_unobserved_exception_handler(std::exception_ptr) noexcept {}

    void second_unobserved_exception_handler(std::exception_ptr) noexcept {}
}

TEST_CASE("set_unobserved_exception_handler() returns the previous handler")
{
    // Arrange
    async::unobserved_exception_handler original{ async::set_unobserved_exception_handler(
        &first_unobserved_exception_handler) };

    // Act
    async::unobserved_exception_handler previous{ async::set_unobserved_exception_handler(
        &second_unobserved_exception_handler) };
    async::unobserved_exception_handler current{ async::get_unobserved_exception_handler() };
    async::set_unobserved_exception_handler(original);

    // Assert
    REQUIRE(previous == &first_unobserved_exception_handler);
    REQUIRE(current == &second_unobserved_exception_handler);
}

TEST_CASE("task<T> drops an unobserved exception when no unobserved exception handler is set")
{
    // Arrange
    if (async::get_unobserved_exception_handler() != nullptr)
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act & Assert
    REQUIRE_NOTHROW([&exception]()
        { async::task<int> task{ task_value_co_return_co_await(awaitable_value_throws<int>{ exception }) }; }());
}

TEST_CASE("task<T> calls the unobserved exception handler when destroyed with an exception that was never awaited")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    std::runtime_error expected{ "expected" };

    // Act
    {
        async::task<int> task{ task_value_co_return_co_await(
            awaitable_value_throws<int>{ std::make_exception_ptr(expected) }) };
    }

    // Assert
    REQUIRE(spy.calls() == 1);
    REQUIRE_THROWS_MATCHES(
        std::rethrow_exception(spy.exception()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<void> calls the unobserved exception handler when destroyed with an exception that was never awaited")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    std::runtime_error expected{ "expected" };

    // Act
    {
        async::task<void> task{ task_void_co_await(awaitable_void_throws{ std::make_exception_ptr(expected) }) };
    }

    // Assert
    REQUIRE(spy.calls() == 1);
    REQUIRE_THROWS_MATCHES(
        std::rethrow_exception(spy.exception()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

namespace
{
    template <typename T>
    async::task<T> task_value_co_await_capture_handle_then_throw(
        std::coroutine_handle<>& handle, std::exception_ptr exception)
    {
        co_await capture_handle_awaitable_void{ handle };
        co_return co_await awaitable_value_throws<T>{ exception };
    }

    async::task<void> task_void_co_await_capture_handle_then_throw(
        std::coroutine_handle<>& handle, std::exception_ptr exception)
    {
        co_await capture_handle_awaitable_void{ handle };
        co_await awaitable_void_throws{ exception };
    }
}

TEST_CASE("task<T> calls the unobserved exception handler when its coroutine throws after the task is destroyed")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    std::runtime_error expected{ "expected" };
    std::coroutine_handle<> suspended{};

    {
        async::task<int> task{ task_value_co_await_capture_handle_then_throw<int>(
            suspended, std::make_exception_ptr(expected)) };
    }

    // Act
    std::exchange(suspended, {}).resume();

    // Assert
    REQUIRE(spy.calls() == 1);
    REQUIRE_THROWS_MATCHES(
        std::rethrow_exception(spy.exception()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<void> calls the unobserved exception handler when its coroutine throws after the task is destroyed")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    std::runtime_error expected{ "expected" };
    std::coroutine_handle<> suspended{};

    {
        async::task<void> task{ task_void_co_await_capture_handle_then_throw(
            suspended, std::make_exception_ptr(expected)) };
    }

    // Act
    std::exchange(suspended, {}).resume();

    // Assert
    REQUIRE(spy.calls() == 1);
    REQUIRE_THROWS_MATCHES(
        std::rethrow_exception(spy.exception()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<T> does not call the unobserved exception handler when its exception is awaited")
{
    // Arrange
    unobserved_exception_handler_spy spy{};

    // Act
    {
        async::task<int> task{ task_value_co_return_co_await(
            awaitable_value_throws<int>{ std::make_exception_ptr(std::runtime_error{ "" }) }) };
        REQUIRE_THROWS_AS(task.await_resume(), std::runtime_error);
    }

    // Assert
    REQUIRE(spy.calls() == 0);
}

TEST_CASE("task<T> does not call the unobserved exception handler when awaitable_get() observes its exception")
{
    // Arrange
    unobserved_exception_handler_spy spy{};

    // Act
    {
        async::task<int> task{ task_value_co_return_co_await(
            awaitable_value_throws<int>{ std::make_exception_ptr(std::runtime_error{ "" }) }) };
        REQUIRE_THROWS_AS(async::awaitable_get(task), std::runtime_error);
    }

    // Assert
    REQUIRE(spy.calls() == 0);
}

TEST_CASE("task<T> does not call the unobserved exception handler when it completes successfully")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    constexpr int unusedValue{ 123 };

    // Act
    {
        async::task<int> task{ task_value_co_return(unusedValue) };
    }

    // Assert
    REQUIRE(spy.calls() == 0);
}

namespace
{
    template <typename T>
    async::task<T> co_await_resume_on(async::task<T> awaitable, manual_scheduler& scheduler)
    {
        co_return co_await awaitable.resume_on(scheduler);
    }

    async::task<void> co_await_void_resume_on(async::task<void> awaitable, manual_scheduler& scheduler)
    {
        co_await awaitable.resume_on(scheduler);
    }

    template <typename T>
    async::task<T> task_value_co_await_capture_handle_then_return(std::coroutine_handle<>& handle, T value)
    {
        co_await capture_handle_awaitable_void{ handle };
        co_return value;
    }
}

TEST_CASE("task<T>.resume_on() posts the awaiting coroutine when the task's coroutine completes")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    std::coroutine_handle<> suspended{};
    async::task<int> awaiting{ co_await_resume_on(
        task_value_co_await_capture_handle_then_return(suspended, expected), scheduler) };

    if (awaiting.await_ready() || scheduler.pending() != 0)
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    std::exchange(suspended, {}).resume();

    // Assert
    REQUIRE(!awaiting.await_ready());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(awaiting.await_ready());
    REQUIRE(awaiting.await_resume() == expected);
}

TEST_CASE("task<T>.resume_on() posts the awaiting coroutine when task_completion_source<T>.set_value() completes it")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    async::task<int> awaiting{ co_await_resume_on(promise.task(), scheduler) };

    // Act
    promise.set_value(expected);

    // Assert
    REQUIRE(!awaiting.await_ready());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(awaiting.await_resume() == expected);
}

TEST_CASE("task<T>.resume_on() posts only through its own scheduler when the task_completion_source has a scheduler")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    manual_scheduler completionScheduler{};
    async::task_completion_source<int> promise{ completionScheduler };
    async::task<int> awaiting{ co_await_resume_on(promise.task(), scheduler) };

    // Act
    promise.set_value(expected);

    // Assert
    REQUIRE(completionScheduler.pending() == 0);
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(awaiting.await_resume() == expected);
}

TEST_CASE("task<T>.resume_on() posts the awaiting coroutine even when the task has already completed")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    async::task<no_default_constructor_move_only> completed{ task_value_co_return(
        no_default_constructor_move_only{ expected }) };

    // Act
    async::task<no_default_constructor_move_only> awaiting{ co_await_resume_on(completed, scheduler) };

    // Assert
    REQUIRE(!awaiting.await_ready());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(awaiting.await_resume().get() == expected);
}

TEST_CASE("task<T>.resume_on() throws the task's exception after resuming through the scheduler")
{
    // Arrange
    std::runtime_error expected{ "expected" };
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    async::task<int> awaiting{ co_await_resume_on(promise.task(), scheduler) };

    // Act
    promise.set_exception(std::make_exception_ptr(expected));

    // Assert
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE_THROWS_MATCHES(awaiting.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task<void>.resume_on() posts the awaiting coroutine when the task completes")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<void> promise{};
    async::task<void> awaiting{ co_await_void_resume_on(promise.task(), scheduler) };

    // Act
    promise.set_value();

    // Assert
    REQUIRE(!awaiting.await_ready());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(awaiting.await_ready());
    REQUIRE_NOTHROW(awaiting.await_resume());
}

TEST_CASE("task<T>.resume_on() throws if another continuation is present")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    async::task<int> first{ co_await_resume_on(task, scheduler) };

    // Act
    async::task<int> second{ co_await_resume_on(task, scheduler) };

    // Assert
    REQUIRE(scheduler.pending() == 0);
    REQUIRE(second.await_ready());
    REQUIRE_THROWS_MATCHES(second.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
    promise.set_value(expected);
    scheduler.run_all();
    REQUIRE(first.await_resume() == expected);
}

TEST_CASE("task<T>.resume_on() posts and then throws when the task was already awaited")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    async::task<int> task{ task_value_co_return(expected) };
    async::task<int> first{ co_await_resume_on(task, scheduler) };
    scheduler.run_all();

    if (first.await_resume() != expected)
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    async::task<int> second{ co_await_resume_on(task, scheduler) };

    // Assert
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE_THROWS_MATCHES(second.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_resume() used) only once."));
}

namespace
{
    template <typename Awaitable>
    async::task<int> co_await_lvalue(Awaitable& awaitable)
    {
        co_return co_await awaitable;
    }

    // Resumes each posted coroutine immediately, on the posting thread.
    struct inline_scheduler final
    {
        void post(std::coroutine_handle<> handle) { handle.resume(); }
    };
}

TEST_CASE("task<T>.resume_on() awaitable throws when awaited a second time, and the first co_await still resumes "
          "through the scheduler")
{
    // Arrange
    constexpr int expected{ 123 };
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    auto awaitable{ promise.task().resume_on(scheduler) };
    async::task<int> first{ co_await_lvalue(awaitable) };

    // Act
    async::task<int> second{ co_await_lvalue(awaitable) };

    // Assert
    REQUIRE(second.await_ready());
    REQUIRE_THROWS_MATCHES(second.await_resume(), std::runtime_error,
        Catch::Matchers::Message("task<T> may be co_awaited (or have await_suspend() used) only once."));
    promise.set_value(expected);
    REQUIRE(!first.await_ready());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(first.await_ready());
    REQUIRE(first.await_resume() == expected);
}

TEST_CASE("task<T>.resume_on() awaitable works with awaitable_resume_t, awaitable_get and awaitable_then")
{
    // Arrange
    using awaitable_type = decltype(std::declval<async::task<int>&>().resume_on(std::declval<inline_scheduler&>()));
    static_assert(std::is_same_v<async::awaitable_resume_t<awaitable_type>, int>);
    static_assert(std::is_same_v<async::awaitable_resume_t<awaitable_type&>, int>);
    static_assert(std::is_same_v<async::awaitable_resume_t<const awaitable_type&>, int>);
    constexpr int expected{ 123 };
    inline_scheduler scheduler{};
    async::task_completion_source<int> getPromise{};
    getPromise.set_value(expected);
    const auto getAwaitable{ getPromise.task().resume_on(scheduler) };
    async::task_completion_source<int> thenPromise{};
    std::optional<int> thenValue{};

    // Act
    const int getValue{ async::awaitable_get(getAwaitable) };
    async::awaitable_then(thenPromise.task().resume_on(scheduler),
        [&thenValue](async::awaitable_result<int> result) { thenValue = result(); });
    thenPromise.set_value(expected);

    // Assert
    REQUIRE(getValue == expected);
    REQUIRE(thenValue == expected);
}

TEST_CASE("task<T> works with awaitable_resume_t, awaitable_then and to_future through its operator co_await")
{
    // Arrange
    static_assert(std::is_same_v<async::awaitable_resume_t<async::task<int>>, int>);
    static_assert(std::is_same_v<async::awaitable_resume_t<async::task<int>&>, int>);
    static_assert(std::is_same_v<async::awaitable_resume_t<const async::task<int>&>, int>);
    static_assert(std::is_same_v<async::awaitable_resume_t<async::task<int&>>, int&>);
    static_assert(std::is_same_v<async::awaitable_resume_t<async::task<void>>, void>);
    constexpr int expected{ 123 };
    async::task_completion_source<int> thenPromise{};
    std::optional<int> thenValue{};
    async::task_completion_source<int> futurePromise{};

    // Act
    async::awaitable_then(
        thenPromise.task(), [&thenValue](async::awaitable_result<int> result) { thenValue = result(); });
    std::future<int> future{ async::to_future(futurePromise.task()) };
    thenPromise.set_value(expected);
    futurePromise.set_value(expected);

    // Assert
    REQUIRE(thenValue == expected);
    REQUIRE(future.get() == expected);
}

#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS)
namespace
{
    // Holds one posted coroutine without allocating, and destroys it if the test never runs it.
    struct single_handle_scheduler final
    {
        single_handle_scheduler() noexcept = default;

        single_handle_scheduler(const single_handle_scheduler&) = delete;
        single_handle_scheduler& operator=(const single_handle_scheduler&) = delete;

        ~single_handle_scheduler() noexcept
        {
            if (m_handle)
            {
                m_handle.destroy();
            }
        }

        void post(std::coroutine_handle<> handle)
        {
            if (m_handle)
            {
                throw std::runtime_error{ "Only one coroutine may be posted." };
            }

            m_handle = handle;
        }

        void run() { std::exchange(m_handle, {}).resume(); }

    private:
        std::coroutine_handle<> m_handle;
    };

    async::task<int> co_await_resume_on_counting_allocations(
        async::task<int> awaitable, single_handle_scheduler& scheduler, std::size_t& allocationsBeforeSuspend)
    {
        allocationsBeforeSuspend = this_thread_allocation_count();
        co_return co_await awaitable.resume_on(scheduler);
    }
}

TEST_CASE("task<T>.resume_on() does not allocate when it suspends or when the task completes")
{
    // Arrange
    constexpr int expected{ 123 };
    single_handle_scheduler scheduler{};
    async::task_completion_source<int> promise{};
    std::size_t allocationsBeforeSuspend{};

    // Act
    async::task<int> awaiting{ co_await_resume_on_counting_allocations(
        promise.task(), scheduler, allocationsBeforeSuspend) };
    const std::size_t suspendAllocations{ this_thread_allocation_count() - allocationsBeforeSuspend };
    const std::size_t allocationsBeforeCompletion{ this_thread_allocation_count() };
    promise.set_value(expected);
    const std::size_t completionAllocations{ this_thread_allocation_count() - allocationsBeforeCompletion };

    // Assert
    REQUIRE(suspendAllocations == 0);
    REQUIRE(completionAllocations == 0);
    REQUIRE(!awaiting.await_ready());
    scheduler.run();
    REQUIRE(awaiting.await_resume() == expected);
}
#endif

namespace
{
    // A scheduler that resumes posted coroutines, in order, on its own thread, and runs any still queued when it's
    // destroyed.
    struct thread_scheduler final
    {
        thread_scheduler() : m_thread{ [this]() { run(); } } {}

        thread_scheduler(const thread_scheduler&) = delete;
        thread_scheduler& operator=(const thread_scheduler&) = delete;

        ~thread_scheduler() noexcept
        {
            {
                std::lock_guard<std::mutex> lock{ m_mutex };
                m_stopping = true;
            }

            m_changed.notify_one();
            // m_thread, declared last, joins first.
        }

        void post(std::coroutine_handle<> handle)
        {
            {
                std::lock_guard<std::mutex> lock{ m_mutex };
                m_handles.push_back(handle);
            }

            m_changed.notify_one();
        }

        [[nodiscard]] bool is_this_thread() const
        {
            std::lock_guard<std::mutex> lock{ m_mutex };
            return m_threadId == std::this_thread::get_id();
        }

    private:
        void run()
        {
            std::unique_lock<std::mutex> lock{ m_mutex };
            m_threadId = std::this_thread::get_id();

            while (true)
            {
                m_changed.wait(lock, [this]() { return m_stopping || !m_handles.empty(); });

                if (m_handles.empty())
                {
                    return;
                }

                std::coroutine_handle<> handle{ m_handles.front() };
                m_handles.pop_front();
                lock.unlock();
                handle.resume();
                lock.lock();
            }
        }

        mutable std::mutex m_mutex;
        std::condition_variable m_changed;
        std::deque<std::coroutine_handle<>> m_handles;
        bool m_stopping{ false };
        std::thread::id m_threadId;
        simplejthread m_thread;
    };

    async::task<int> co_await_resume_on_checking_thread(
        async::task<int> awaitable, thread_scheduler& scheduler, bool& resumedOnScheduler)
    {
        int value{ co_await awaitable.resume_on(scheduler) };
        resumedOnScheduler = scheduler.is_this_thread();
        co_return value;
    }
}

TEST_CASE("task<T>.resume_on() resumes on the scheduler when another thread completes the task during the co_await")
{
    // Arrange
    constexpr int iterations{ 200 };
    thread_scheduler scheduler{};

    for (int iteration{ 0 }; iteration < iterations; ++iteration)
    {
        async::task_completion_source<int> promise{};
        async::details::atomic_acq_rel<bool> start{ false };
        simplejthread completer{ [promise, &start, iteration]() mutable
            {
                while (!start)
                {
                    std::this_thread::yield();
                }

                promise.set_value(iteration);
            } };
        bool resumedOnScheduler{ false };

        // Act
        start = true;
        async::task<int> awaiting{ co_await_resume_on_checking_thread(promise.task(), scheduler, resumedOnScheduler) };
        const int actual{ async::awaitable_get(awaiting) };

        // Assert
        REQUIRE(actual == iteration);
        REQUIRE(resumedOnScheduler);
    }
}
