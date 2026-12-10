// © Microsoft Corporation. All rights reserved.

#include <atomic>
#include <optional>
#include <catch2/catch.hpp>
#include "async/task_completion_source.h"
#include "async/event_signal.h"
#include "async/task.h"
#include "manual_scheduler.h"
#include "no_default_constructor_move_only.h"
#include "simplejthread.h"
#include "unobserved_exception_handler_spy.h"

TEST_CASE("task_completion_source<void>.task() starts as not ready")
{
    // Arrange
    async::task_completion_source<void> promise{};

    // Act
    async::task<void> task{ promise.task() };

    // Assert
    REQUIRE(!task.await_ready());
}

TEST_CASE("task_completion_source<void>.set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };

    // Act
    promise.set_value();

    // Assert
    REQUIRE(task.await_ready());
}

namespace
{
    async::task<void> co_await_void_finally_set_signal(async::task<void>&& awaitable, async::event_signal& done)
    {
        async::task<void> capturedAwaitable{ std::move(awaitable) };

        try
        {
            co_await std::move(capturedAwaitable);
        }
        catch (...)
        {
        }

        done.set();
    }
}

TEST_CASE("task_completion_source<void>.set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);

    // Act
    promise.set_value();

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.set_value() makes its task not throw on await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };

    // Act
    promise.set_value();

    // Assert
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task_completion_source<void>.set_value() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    promise.set_value();

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_value(), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<void>.try_set_value() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<void>.try_set_value() sets completionException to empty when no completion exists")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_value(completionException);

    // Assert
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<void>.try_set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<void>.try_set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.try_set_value() makes its task not throw on await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task_completion_source<void>.try_set_value() sets completionException to empty when completion succeeds")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_value(completionException);

    // Assert
    if (!done.is_set())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    REQUIRE(!completionException);
}

namespace
{
    // A coroutine type whose unhandled_exception() rethrows, so the exception reaches whatever resumed the coroutine
    // (here, the task_completion_source setter). The coroutine is then suspended at its final suspend point, so this
    // object owns the frame and destroys it.
    struct propagates_unhandled_exception_task final
    {
        struct promise_type final
        {
            propagates_unhandled_exception_task get_return_object() noexcept
            {
                return propagates_unhandled_exception_task{ std::coroutine_handle<promise_type>::from_promise(*this) };
            }

            constexpr std::suspend_never initial_suspend() const noexcept { return {}; }
            void unhandled_exception() const { std::rethrow_exception(std::current_exception()); }
            constexpr void return_void() const noexcept {}
            constexpr std::suspend_always final_suspend() const noexcept { return {}; }
        };

        propagates_unhandled_exception_task(propagates_unhandled_exception_task&& other) noexcept :
            m_handle{ std::exchange(other.m_handle, {}) }
        {
        }

        propagates_unhandled_exception_task& operator=(propagates_unhandled_exception_task&&) = delete;

        ~propagates_unhandled_exception_task()
        {
            if (m_handle)
            {
                m_handle.destroy();
            }
        }

    private:
        explicit propagates_unhandled_exception_task(std::coroutine_handle<promise_type> handle) noexcept :
            m_handle{ handle }
        {
        }

        std::coroutine_handle<promise_type> m_handle;
    };

    // Counts destructions of a local that the co_await_*_propagates_unhandled_exception coroutines below keep across
    // their co_await, to check that each is destroyed once.
    int g_awaitingLocalDestructions{};

    struct count_destruction final
    {
        count_destruction() noexcept = default;

        count_destruction(const count_destruction&) = delete;
        count_destruction& operator=(const count_destruction&) = delete;

        ~count_destruction() { ++g_awaitingLocalDestructions; }
    };

    // Read through a volatile, so the compiler can't see that suspend_and_resume never suspends.
    volatile bool g_suspendAndResumeSuspends{ false };

    // A suspend point that continues at once. Clang (LLVM issue 61900, seen with Clang 18 at -O2 and above) doesn't
    // record the final suspend point when unhandled_exception throws, so destroying the coroutine afterward runs the
    // cleanup for its last suspend point, destroying again every object that was live there. So the coroutines below
    // end the scope of their locals and then pass this suspend point, with nothing live, before they throw. (If the
    // compiler could see that it never suspends, it could drop the suspend point.)
    struct suspend_and_resume final
    {
        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<>) const noexcept { return g_suspendAndResumeSuspends; }

        constexpr void await_resume() const noexcept {}
    };

    propagates_unhandled_exception_task co_await_void_propagates_unhandled_exception(
        async::task<void>&& awaitable, std::exception_ptr exception)
    {
        {
            count_destruction counted{};
            async::task<void> capturedAwaitable{ std::move(awaitable) };

            try
            {
                co_await std::move(capturedAwaitable);
            }
            catch (...)
            {
            }
        }

        co_await suspend_and_resume{};
        std::rethrow_exception(exception);
    }
}

TEST_CASE("task_completion_source<void> awaiter whose unhandled_exception throws destroys its locals once")
{
    // Arrange
    async::task_completion_source<void> promise{};
    const int destructionsBefore{ g_awaitingLocalDestructions };

    // Act
    {
        propagates_unhandled_exception_task awaiter{ co_await_void_propagates_unhandled_exception(
            promise.task(), std::make_exception_ptr(std::runtime_error{ "" })) };
        std::exception_ptr ignore{};
        std::ignore = promise.try_set_value(ignore);
    }

    // Assert
    REQUIRE(g_awaitingLocalDestructions == destructionsBefore + 1);
}

TEST_CASE("task_completion_source<void>.try_set_value() returns false when completion unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr expectedCompletionException{ std::make_exception_ptr(std::runtime_error{ "" }) };
    propagates_unhandled_exception_task awaiter{ co_await_void_propagates_unhandled_exception(
        promise.task(), expectedCompletionException) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(ignore) };

    // Assert
    REQUIRE(!result);
}

namespace
{
    void rethrow(std::exception_ptr exception) { std::rethrow_exception(exception); }
}

TEST_CASE("task_completion_source<void>.try_set_value() sets completionException when completion unhandled_exception "
          "throws")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::runtime_error expected{ "expected" };
    propagates_unhandled_exception_task awaiter{ co_await_void_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(expected)) };
    std::exception_ptr actual{};

    // Act
    std::ignore = promise.try_set_value(actual);

    // Assert
    REQUIRE_THROWS_MATCHES(rethrow(actual), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<void>.try_set_value() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr ignore{};

    if (!promise.try_set_value(ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_value(ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.try_set_value() deprecated overload returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<void> promise{};

    // Act
    bool result{ promise.try_set_value() };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<void>.try_set_value() deprecated overload makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };

    // Act
    if (!promise.try_set_value())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<void>.try_set_value() deprecated overload resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);

    // Act
    if (!promise.try_set_value())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.try_set_value() deprecated overload makes its task not throw on "
          "await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };

    // Act
    if (!promise.try_set_value())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task_completion_source<void>.try_set_value() deprecated overload returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };

    if (!promise.try_set_value())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_value() };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.set_exception() throws if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr empty{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(empty), std::invalid_argument,
        Catch::Matchers::Message("The exception_ptr must not be empty."));
}

TEST_CASE("task_completion_source<void>.set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr unused{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(unused);

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<void>.set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<void>.set_exception() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    promise.set_exception(exception);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(exception), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<void>.try_set_exception() returns false if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr empty{};
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(empty, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() sets completionException to empty when no completion "
          "exists")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_exception(exception, completionException);

    // Assert
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<void>.try_set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<void>.try_set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.try_set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<void>.try_set_exception() sets completionException to empty when completion succeeds")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_exception(exception, completionException);

    // Assert
    if (!done.is_set())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<void>.try_set_exception() sets completionException when completion "
          "unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::runtime_error expected{ "expected" };
    propagates_unhandled_exception_task awaiter{ co_await_void_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(expected)) };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "bad" }) };
    std::exception_ptr actual{};

    // Act
    std::ignore = promise.try_set_exception(exception, actual);

    // Assert
    REQUIRE_THROWS_MATCHES(rethrow(actual), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<void>.try_set_exception() returns false when completion unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr expectedCompletionException{ std::make_exception_ptr(std::runtime_error{ "" }) };
    propagates_unhandled_exception_task awaiter{ co_await_void_propagates_unhandled_exception(
        promise.task(), expectedCompletionException) };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload returns false if the exception_ptr is "
          "empty")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr empty{};

    // Act
    bool result{ promise.try_set_exception(empty) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<void> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    bool result{ promise.try_set_exception(exception) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload makes its task ready")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload resumes a coroutine suspended on its "
          "task")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload makes its task throw on "
          "await_resume().")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<void>.try_set_exception() deprecated overload returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<void> promise{};
    async::task<void> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_exception(exception) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.task() starts as not ready")
{
    // Arrange
    async::task_completion_source<int> promise{};

    // Act
    async::task<int> task{ promise.task() };

    // Assert
    REQUIRE(!task.await_ready());
}

TEST_CASE("task_completion_source<T>.set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };

    // Act
    promise.set_value(value);

    // Assert
    REQUIRE(task.await_ready());
}

namespace
{
    template <typename T>
    async::task<void> co_await_value_finally_set_signal(async::task<T>&& awaitable, async::event_signal& done)
    {
        async::task<T> capturedAwaitable{ std::move(awaitable) };

        try
        {
            (void)(co_await std::move(capturedAwaitable));
        }
        catch (...)
        {
        }

        done.set();
    }
}

TEST_CASE("task_completion_source<T>.set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    constexpr int value{ 123 };

    // Act
    promise.set_value(value);

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.set_value() makes its task return that value on await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int expected{ 123 };

    // Act
    promise.set_value(expected);

    // Assert
    REQUIRE(task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T>.set_value() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };
    promise.set_value(value);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_value(value), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<T>.try_set_value() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    constexpr int value{ 123 };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(value, ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T>.try_set_value() sets completionException to empty when no completion exists")
{
    // Arrange
    async::task_completion_source<int> promise{};
    constexpr int value{ 123 };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_value(value, completionException);

    // Assert
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<T>.try_set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T>.try_set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    constexpr int value{ 123 };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.try_set_value() makes its task return that value on await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int expected{ 123 };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(expected, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T>.try_set_value() sets completionException to empty when completion succeeds")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    constexpr int value{ 123 };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_value(value, completionException);

    // Assert
    if (!done.is_set())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    REQUIRE(!completionException);
}

namespace
{
    propagates_unhandled_exception_task co_await_value_propagates_unhandled_exception(
        async::task<int>&& awaitable, std::exception_ptr exception)
    {
        {
            count_destruction counted{};
            async::task<int> capturedAwaitable{ std::move(awaitable) };

            try
            {
                std::ignore = co_await std::move(capturedAwaitable);
            }
            catch (...)
            {
            }
        }

        co_await suspend_and_resume{};
        std::rethrow_exception(exception);
    }
}

TEST_CASE("task_completion_source<T> awaiter whose unhandled_exception throws destroys its locals once")
{
    // Arrange
    async::task_completion_source<int> promise{};
    const int destructionsBefore{ g_awaitingLocalDestructions };

    // Act
    {
        propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
            promise.task(), std::make_exception_ptr(std::runtime_error{ "" })) };
        std::exception_ptr ignore{};
        std::ignore = promise.try_set_value(123, ignore);
    }

    // Assert
    REQUIRE(g_awaitingLocalDestructions == destructionsBefore + 1);
}

TEST_CASE("task_completion_source<T>.try_set_value() returns false when completion unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::exception_ptr expectedCompletionException{ std::make_exception_ptr(std::runtime_error{ "" }) };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), expectedCompletionException) };
    constexpr int value{ 123 };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(value, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_value() sets completionException when completion unhandled_exception "
          "throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::runtime_error expected{ "expected" };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(expected)) };
    constexpr int value{ 123 };
    std::exception_ptr actual{};

    // Act
    std::ignore = promise.try_set_value(value, actual);

    // Assert
    REQUIRE_THROWS_MATCHES(rethrow(actual), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.try_set_value() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };
    std::exception_ptr ignore{};

    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_value(value, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_value() deprecated overload returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    constexpr int value{ 123 };

    // Act
    bool result{ promise.try_set_value(value) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T>.try_set_value() deprecated overload makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };

    // Act
    if (!promise.try_set_value(value))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T>.try_set_value() deprecated overload resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    constexpr int value{ 123 };

    // Act
    if (!promise.try_set_value(value))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.try_set_value() deprecated overload makes its task return that value on "
          "await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int expected{ 123 };

    // Act
    if (!promise.try_set_value(expected))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T>.try_set_value() deprecated overload returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int value{ 123 };

    if (!promise.try_set_value(value))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_value(value) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.set_exception() throws if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr empty{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(empty), std::invalid_argument,
        Catch::Matchers::Message("The exception_ptr must not be empty."));
}

TEST_CASE("task_completion_source<T>.set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr unused{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(unused);

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T>.set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.set_exception() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    promise.set_exception(exception);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(exception), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<T>.set_exception() calls the unobserved exception handler when its task is never "
          "awaited")
{
    // Arrange
    unobserved_exception_handler_spy spy{};
    std::runtime_error expected{ "expected" };

    // Act
    {
        async::task_completion_source<int> promise{};
        async::task<int> task{ promise.task() };
        promise.set_exception(std::make_exception_ptr(expected));
    }

    // Assert
    REQUIRE(spy.calls() == 1);
    REQUIRE_THROWS_MATCHES(
        std::rethrow_exception(spy.exception()), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.try_set_exception() returns false if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr empty{};
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(empty, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() sets completionException to empty when no completion exists")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_exception(exception, completionException);

    // Assert
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<T>.try_set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T>.try_set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.try_set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.try_set_exception() sets completionException to empty when completion succeeds")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    std::ignore = promise.try_set_exception(exception, completionException);

    // Assert
    if (!done.is_set())
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<T>.try_set_exception() sets completionException when completion "
          "unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::runtime_error expected{ "expected" };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(expected)) };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "bad" }) };
    std::exception_ptr actual{};

    // Act
    std::ignore = promise.try_set_exception(exception, actual);

    // Assert
    REQUIRE_THROWS_MATCHES(rethrow(actual), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.try_set_exception() returns false when completion unhandled_exception throws")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::exception_ptr expectedCompletionException{ std::make_exception_ptr(std::runtime_error{ "" }) };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), expectedCompletionException) };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload returns false if the exception_ptr is "
          "empty")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr empty{};

    // Act
    bool result{ promise.try_set_exception(empty) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    bool result{ promise.try_set_exception(exception) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload makes its task ready")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };

    // Act
    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T>.try_set_exception() deprecated overload returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    if (!promise.try_set_exception(exception))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_exception(exception) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T&>.task() starts as not ready")
{
    // Arrange
    async::task_completion_source<int&> promise{};

    // Act
    async::task<int&> task{ promise.task() };

    // Assert
    REQUIRE(!task.await_ready());
}

TEST_CASE("task_completion_source<T&>.set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& value{ storage };

    // Act
    promise.set_value(value);

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T&>.set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    int storage{ 123 };
    int& value{ storage };

    // Act
    promise.set_value(value);

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T&>.set_value() makes its task return that value on await_resume().")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& expected{ storage };

    // Act
    promise.set_value(expected);

    // Assert
    int& actual{ task.await_resume() };
    expected = 456; // ensure not a distinct copy
    REQUIRE(expected == actual);
}

TEST_CASE("task_completion_source<T&>.set_value() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& value{ storage };
    promise.set_value(value);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_value(value), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<T&>.try_set_value() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    int storage{ 123 };
    int& value{ storage };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(value, ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T&>.try_set_value() makes its task ready")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& value{ storage };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T&>.try_set_value() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    int storage{ 123 };
    int& value{ storage };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T&>.try_set_value() makes its task return that value on await_resume().")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& expected{ storage };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_value(expected, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    int& actual{ task.await_resume() };
    expected = 456; // ensure not a distinct copy
    REQUIRE(expected == actual);
}

TEST_CASE("task_completion_source<T&>.try_set_value() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    int storage{ 123 };
    int& value{ storage };
    std::exception_ptr ignore{};

    if (!promise.try_set_value(value, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_value(value, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T&>.set_exception() throws if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr empty{};

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(empty), std::invalid_argument,
        Catch::Matchers::Message("The exception_ptr must not be empty."));
}

TEST_CASE("task_completion_source<T&>.set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr unused{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(unused);

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T&>.set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T&>.set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };

    // Act
    promise.set_exception(exception);

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T&>.set_exception() throws if called a second time.")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    promise.set_exception(exception);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(exception), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<T&>.try_set_exception() returns false if the exception_ptr is empty")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr empty{};
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(empty, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T&>.try_set_exception() returns true when not yet completed")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(result);
}

TEST_CASE("task_completion_source<T&>.try_set_exception() makes its task ready")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T&>.try_set_exception() resumes a coroutine suspended on its task")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::event_signal done{};
    co_await_value_finally_set_signal(promise.task(), done);
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE(done.wait_for(std::chrono::seconds{ 1 }));
}

TEST_CASE("task_completion_source<T&>.try_set_exception() makes its task throw on await_resume().")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::runtime_error expected{ "expected" };
    std::exception_ptr exception{ std::make_exception_ptr(expected) };
    std::exception_ptr ignore{};

    // Act
    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Assert
    REQUIRE_THROWS_MATCHES(task.await_resume(), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T&>.try_set_exception() returns false if called a second time.")
{
    // Arrange
    async::task_completion_source<int&> promise{};
    async::task<int&> task{ promise.task() };
    std::exception_ptr exception{ std::make_exception_ptr(std::runtime_error{ "" }) };
    std::exception_ptr ignore{};

    if (!promise.try_set_exception(exception, ignore))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    // Act
    bool result{ promise.try_set_exception(exception, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T!copyable>.set_value() makes its task return that value on await_resume().")
{
    // Arrange
    constexpr std::string_view expected{ "expected" };
    async::task_completion_source<std::unique_ptr<std::string_view>> promise{};
    async::task<std::unique_ptr<std::string_view>> task{ promise.task() };

    // Act
    promise.set_value(std::make_unique<std::string_view>(expected));

    // Assert
    REQUIRE(*task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T!has_default_ctor>.set_value() makes its task return that value on await_resume().")
{
    // Arrange
    constexpr int expected{ 123 };
    async::task_completion_source<no_default_constructor_move_only> promise{};
    async::task<no_default_constructor_move_only> task{ promise.task() };

    // Act
    promise.set_value(no_default_constructor_move_only{ expected });

    // Assert
    REQUIRE(task.await_resume().get() == expected);
}

namespace
{
    struct move_only_signal_and_block_on_move final
    {
        explicit move_only_signal_and_block_on_move(
            async::event_signal& moving, async::event_signal& resume, async::event_signal& done) :
            m_moving{ moving },
            m_resume{ resume }, m_done{ done }
        {
        }

        move_only_signal_and_block_on_move(const move_only_signal_and_block_on_move&) = delete;

        move_only_signal_and_block_on_move(move_only_signal_and_block_on_move&& other) noexcept :
            m_moving{ other.m_moving }, m_resume{ other.m_resume }, m_done{ other.m_done }
        {
            m_moving.set();
            m_resume.wait_for_or_throw(std::chrono::seconds{ 1 });
            m_done.set();
        }

        ~move_only_signal_and_block_on_move() noexcept = default;

        move_only_signal_and_block_on_move& operator=(const move_only_signal_and_block_on_move&) = delete;

        move_only_signal_and_block_on_move& operator=(move_only_signal_and_block_on_move&& other) noexcept = delete;

    private:
        async::event_signal& m_moving;
        const async::event_signal& m_resume;
        async::event_signal& m_done;
    };
}

TEST_CASE("task_completion_source<T>.try_set_value() returns false when another thread is partway through setting.")
{
    // Arrange
    async::task_completion_source<move_only_signal_and_block_on_move> promise{};
    async::task<move_only_signal_and_block_on_move> task{ promise.task() };
    async::event_signal startedMove{};
    async::event_signal resumeMove{};
    async::event_signal moveDone{};
    simplejthread setValueThread{ [&promise, &startedMove, &resumeMove, &moveDone]() {
        promise.set_value(move_only_signal_and_block_on_move{ startedMove, resumeMove, moveDone });
    } };

    async::event_signal ignore1{};
    async::event_signal doNotBlock{};
    async::event_signal ignore2{};
    doNotBlock.set();
    startedMove.wait_for_or_throw(std::chrono::seconds{ 1 });
    std::exception_ptr ignore3{};

    // Act
    bool result{ promise.try_set_value(move_only_signal_and_block_on_move{ ignore1, doNotBlock, ignore2 }, ignore3) };

    // Assert
    resumeMove.set();
    moveDone.wait_for_or_throw(std::chrono::seconds{ 1 });
    REQUIRE(!result);
}

namespace
{
    template <typename T>
    async::task<void> co_await_value_store_result(
        async::task<T>&& awaitable, std::optional<T>& value, std::exception_ptr& exception)
    {
        async::task<T> capturedAwaitable{ std::move(awaitable) };

        try
        {
            value = co_await std::move(capturedAwaitable);
        }
        catch (...)
        {
            exception = std::current_exception();
        }
    }
}

static_assert(async::details::is_scheduler_v<manual_scheduler>);
static_assert(!async::details::is_scheduler_v<int>);

TEST_CASE("task_completion_source<T> copy completes the same task")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    async::task_completion_source<int> copy{ promise };
    constexpr int expected{ 123 };

    // Act
    copy.set_value(expected);

    // Assert
    REQUIRE(task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T> copy try_set_value() returns false after the original completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    async::task_completion_source<int> copy{ promise };
    promise.set_value(1);
    std::exception_ptr ignore{};

    // Act
    bool result{ copy.try_set_value(2, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T> copy set_value() throws after the original completed")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    async::task_completion_source<int> copy{ promise };
    promise.set_value(1);

    // Act & Assert
    REQUIRE_THROWS_MATCHES(copy.set_value(2), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> has already been completed."));
}

TEST_CASE("task_completion_source<T> copy assignment rebinds to the other source's task")
{
    // Arrange
    async::task_completion_source<int> source{};
    async::task<int> sourceTask{ source.task() };
    async::task_completion_source<int> target{};
    async::task<int> originalTargetTask{ target.task() };
    constexpr int expected{ 123 };

    // Act
    target = source;

    // Assert
    target.set_value(expected);
    REQUIRE(!originalTargetTask.await_ready());
    REQUIRE(sourceTask.await_resume() == expected);
}

TEST_CASE("task_completion_source<T>.try_set_value() succeeds on exactly one of two copies racing on two threads")
{
    for (int iteration{ 0 }; iteration < 200; ++iteration)
    {
        // Arrange
        async::task_completion_source<int> promise{};
        async::task<int> task{ promise.task() };
        std::atomic<bool> start{ false };
        std::atomic<int> wins{ 0 };
        auto trySet = [&start, &wins](async::task_completion_source<int> source, int value) {
            while (!start.load())
            {
                std::this_thread::yield();
            }

            std::exception_ptr ignore{};

            if (source.try_set_value(value, ignore))
            {
                ++wins;
            }
        };

        // Act
        {
            simplejthread first{ trySet, promise, 1 };
            simplejthread second{ trySet, promise, 2 };
            start = true;
        }

        // Assert
        REQUIRE(wins.load() == 1);
        REQUIRE(task.await_ready());
    }
}

TEST_CASE("task_completion_source<T> move constructor moves the completion to the new source")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task<int> task{ promise.task() };
    constexpr int expected{ 123 };

    // Act
    async::task_completion_source<int> moved{ std::move(promise) };

    // Assert
    moved.set_value(expected);
    REQUIRE(task.await_resume() == expected);
}

TEST_CASE("task_completion_source<T>.set_value() throws on a moved-from source")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task_completion_source<int> moved{ std::move(promise) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_value(1), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> is empty (it was moved from)."));
}

TEST_CASE("task_completion_source<T>.set_exception() throws on a moved-from source")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task_completion_source<int> moved{ std::move(promise) };

    // Act & Assert
    REQUIRE_THROWS_MATCHES(promise.set_exception(std::make_exception_ptr(std::runtime_error{ "" })), std::runtime_error,
        Catch::Matchers::Message("The task_completion_source<T> is empty (it was moved from)."));
}

TEST_CASE("task_completion_source<T>.try_set_value() returns false on a moved-from source")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task_completion_source<int> moved{ std::move(promise) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_value(1, ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T>.try_set_exception() returns false on a moved-from source")
{
    // Arrange
    async::task_completion_source<int> promise{};
    async::task_completion_source<int> moved{ std::move(promise) };
    std::exception_ptr ignore{};

    // Act
    bool result{ promise.try_set_exception(std::make_exception_ptr(std::runtime_error{ "" }), ignore) };

    // Assert
    REQUIRE(!result);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler posts nothing when no coroutine is waiting")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    async::task<int> task{ promise.task() };

    // Act
    promise.set_value(123);

    // Assert
    REQUIRE(scheduler.pending() == 0);
    REQUIRE(task.await_ready());
}

TEST_CASE("task_completion_source<T> constructed with a scheduler posts from set_exception() and delivers the "
          "exception when the scheduler runs the coroutine")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    std::optional<int> value{};
    std::exception_ptr exception{};
    co_await_value_store_result(promise.task(), value, exception);
    std::runtime_error expected{ "expected" };

    // Act
    promise.set_exception(std::make_exception_ptr(expected));

    // Assert
    REQUIRE(!exception);
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE_THROWS_MATCHES(rethrow(exception), std::runtime_error, Catch::Matchers::Message(expected.what()));
}

TEST_CASE("task_completion_source<T> constructed with a scheduler posts from set_value() on any copy")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    std::optional<int> value{};
    std::exception_ptr exception{};
    co_await_value_store_result(promise.task(), value, exception);
    async::task_completion_source<int> copy{ promise };
    constexpr int expected{ 123 };

    // Act
    copy.set_value(expected);

    // Assert
    REQUIRE(!value.has_value());
    REQUIRE(scheduler.pending() == 1);
    scheduler.run_all();
    REQUIRE(value == expected);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler leaves completionException empty when the awaiter "
          "throws")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(std::runtime_error{ "" })) };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    bool result{ promise.try_set_value(123, completionException) };

    // Assert
    REQUIRE(result);
    REQUIRE(!completionException);
    REQUIRE_THROWS_AS(scheduler.run_all(), std::runtime_error);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler doesn't throw from set_value() when the awaiter "
          "throws")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    propagates_unhandled_exception_task awaiter{ co_await_value_propagates_unhandled_exception(
        promise.task(), std::make_exception_ptr(std::runtime_error{ "" })) };

    // Act & Assert
    REQUIRE_NOTHROW(promise.set_value(123));
    REQUIRE_THROWS_AS(scheduler.run_all(), std::runtime_error);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler leaves completionException empty when "
          "try_set_value() is called a second time")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    async::task<int> task{ promise.task() };
    std::exception_ptr completionException{};

    if (!promise.try_set_value(123, completionException))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    completionException = std::make_exception_ptr(std::runtime_error{ "" });

    // Act
    bool result{ promise.try_set_value(456, completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler leaves completionException empty when "
          "try_set_exception() is called a second time with completionException as its exception")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    async::task<int> task{ promise.task() };
    std::exception_ptr completionException{};

    if (!promise.try_set_value(123, completionException))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    completionException = std::make_exception_ptr(std::runtime_error{ "" });

    // Act
    bool result{ promise.try_set_exception(completionException, completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
    REQUIRE(task.await_resume() == 123);
}

TEST_CASE("task_completion_source<T> constructed with a scheduler leaves completionException empty when "
          "try_set_exception() is called with an empty exception_ptr")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<int> promise{ scheduler };
    async::task<int> task{ promise.task() };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    bool result{ promise.try_set_exception(std::exception_ptr{}, completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
    REQUIRE(!task.await_ready());
}

TEST_CASE("task_completion_source<T> copy set_exception() calls the unobserved exception handler once when every copy "
          "and task is dropped")
{
    // Arrange
    unobserved_exception_handler_spy spy{};

    // Act
    {
        async::task_completion_source<int> promise{};
        async::task_completion_source<int> copy{ promise };
        async::task<int> task{ promise.task() };
        copy.set_exception(std::make_exception_ptr(std::runtime_error{ "" }));
    }

    // Assert
    REQUIRE(spy.calls() == 1);
}

TEST_CASE("task_completion_source<void> constructed with a scheduler posts from set_value()")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<void> promise{ scheduler };
    async::event_signal done{};
    co_await_void_finally_set_signal(promise.task(), done);

    // Act
    promise.set_value();

    // Assert
    REQUIRE(!done.is_set());
    scheduler.run_all();
    REQUIRE(done.is_set());
}

TEST_CASE("task_completion_source<void> constructed with a scheduler leaves completionException empty when "
          "try_set_value() is called a second time")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<void> promise{ scheduler };
    async::task<void> task{ promise.task() };
    std::exception_ptr completionException{};

    if (!promise.try_set_value(completionException))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    completionException = std::make_exception_ptr(std::runtime_error{ "" });

    // Act
    bool result{ promise.try_set_value(completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
}

TEST_CASE("task_completion_source<void> constructed with a scheduler leaves completionException empty when "
          "try_set_exception() is called a second time with completionException as its exception")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<void> promise{ scheduler };
    async::task<void> task{ promise.task() };
    std::exception_ptr completionException{};

    if (!promise.try_set_value(completionException))
    {
        throw std::runtime_error{ "Precondition failed." };
    }

    completionException = std::make_exception_ptr(std::runtime_error{ "" });

    // Act
    bool result{ promise.try_set_exception(completionException, completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
    REQUIRE_NOTHROW(task.await_resume());
}

TEST_CASE("task_completion_source<void> constructed with a scheduler leaves completionException empty when "
          "try_set_exception() is called with an empty exception_ptr")
{
    // Arrange
    manual_scheduler scheduler{};
    async::task_completion_source<void> promise{ scheduler };
    async::task<void> task{ promise.task() };
    std::exception_ptr completionException{ std::make_exception_ptr(std::runtime_error{ "" }) };

    // Act
    bool result{ promise.try_set_exception(std::exception_ptr{}, completionException) };

    // Assert
    REQUIRE(!result);
    REQUIRE(!completionException);
    REQUIRE(!task.await_ready());
}