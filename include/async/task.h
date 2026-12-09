// © Microsoft Corporation. All rights reserved.

#pragma once

#include <cassert>
#include <coroutine>
#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <version>
#include "atomic_acq_rel.h"
#include "awaitable_result.h"
#include "unobserved_exception_handler.h"

namespace async::details
{
    // A scheduler is any type with s.post(std::coroutine_handle<>), which arranges for the handle to be resumed later
    // (for example, on a particular thread or event loop).
    template <typename T, typename = void>
    struct is_scheduler : std::false_type
    {
    };

    template <typename T>
    struct is_scheduler<T, std::void_t<decltype(std::declval<T&>().post(std::declval<std::coroutine_handle<>>()))>>
        : std::true_type
    {
    };

    template <typename T>
    inline constexpr bool is_scheduler_v{ is_scheduler<std::remove_reference_t<T>>::value };

    // A type-erased reference to a scheduler, so posting a coroutine doesn't allocate.
    struct scheduler_ref final
    {
        constexpr scheduler_ref() noexcept = default;

        template <typename Scheduler, std::enable_if_t<is_scheduler_v<Scheduler>, int> = 0>
        explicit scheduler_ref(Scheduler& scheduler) noexcept :
            m_scheduler{ const_cast<void*>(static_cast<const volatile void*>(std::addressof(scheduler))) },
            m_post{ &scheduler_ref::post_to<Scheduler> }
        {
        }

        [[nodiscard]] explicit operator bool() const noexcept { return m_post != nullptr; }

        void post_or_terminate(std::coroutine_handle<> handle) const noexcept
        {
            try
            {
                m_post(m_scheduler, handle);
            }
            catch (...)
            {
                // Whether or not the scheduler kept the handle, nothing else knows to resume the awaiter, and resuming
                // it here could race with the scheduler, so there's no safe way to continue.
                std::terminate();
            }
        }

    private:
        template <typename Scheduler>
        static void post_to(void* scheduler, std::coroutine_handle<> handle)
        {
            static_cast<Scheduler*>(scheduler)->post(handle);
        }

        void* m_scheduler{};
        void (*m_post)(void*, std::coroutine_handle<>){};
    };

    template <typename T>
    struct task_promise_type;

    struct task_waiter;

    template <typename T>
    struct task_resume_on;

    template <typename T>
    struct task_resume_on_awaiter;

    // What task<T>::resume_on stores as the task's continuation: post handle through scheduler rather than resume it.
    // It's a member of the awaiter, which lives in the awaiting coroutine's frame, so storing it doesn't allocate.
    struct posted_continuation final
    {
        std::coroutine_handle<> handle;
        scheduler_ref scheduler;
    };

    template <typename T>
    struct task_state final
    {
        atomic_acq_rel<void*> stateOrCompletion;
        awaitable_result<T> result;

        // Set by task<T>::resume_on while the state word is posting_state, and read by mark_ready only after it sees
        // posted_state, so the state word's release and acquire order the accesses.
        posted_continuation* postedContinuation{};

        ~task_state() noexcept
        {
            // Only await_resume moves the state to done, so an exception still here was never observed.
            if (!is_done())
            {
                const std::exception_ptr exception{ result.exception() };

                if (exception)
                {
                    report_unobserved_exception(exception);
                }
            }
        }

        static std::shared_ptr<task_state> create_shared()
        {
            std::shared_ptr<task_state> result{ std::make_shared<task_state>() };
            result->stateOrCompletion = result->running_state();
            return result;
        }

        [[nodiscard]] void* running_state() const noexcept { return const_cast<task_state*>(this); };

        [[nodiscard]] void* ready_state() const noexcept
        {
            return const_cast<decltype(result)*>(std::addressof(result));
        }

        [[nodiscard]] constexpr void* done_state() const noexcept { return nullptr; };

        [[nodiscard]] void* marker(std::size_t offset) const noexcept
        {
            static_assert(sizeof(stateOrCompletion) > 3);
            return const_cast<char*>(reinterpret_cast<const char*>(std::addressof(stateOrCompletion))) + offset;
        }

        // The markers below are addresses inside stateOrCompletion itself (running_state is its first byte), so they
        // differ from each other, from ready_state and done_state, and from any coroutine frame's address, without
        // assuming anything about how frame addresses are aligned.

        // Set by awaitable_get while it blocks on this state (see task_waiter below).
        [[nodiscard]] void* waiting_state() const noexcept { return marker(1); }

        // Set by task<T>::resume_on while it writes postedContinuation.
        [[nodiscard]] void* posting_state() const noexcept { return marker(2); }

        // Set by task<T>::resume_on once postedContinuation is written: whoever completes the task posts it.
        [[nodiscard]] void* posted_state() const noexcept { return marker(3); }

        [[nodiscard]] bool is_running() const noexcept { return stateOrCompletion == running_state(); }

        [[nodiscard]] bool is_ready() const noexcept { return stateOrCompletion == ready_state(); }

        [[nodiscard]] bool is_done() const noexcept { return stateOrCompletion == done_state(); }

        [[nodiscard]] bool is_completion(void* value) const noexcept
        {
            return value != running_state() && value != ready_state() && value != done_state() &&
                   value != waiting_state() && value != posting_state() && value != posted_state();
        }

        [[nodiscard]] std::coroutine_handle<> mark_ready() noexcept
        {
            // mark_ready() must not be called if the task state has already moved to "done".
            assert(!is_done());

            void* previousStateOrCompletion{ stateOrCompletion.exchange(ready_state()) };

#if defined(__cpp_lib_atomic_wait)
            if (previousStateOrCompletion == waiting_state())
            {
                // This touches the state after the exchange, when the waiter may already have returned and released
                // its references. So every caller of mark_ready must hold its own strong reference to this state for
                // the whole call: get_completion locks the promise's weak_ptr, and task_completion_source copies its
                // shared_ptr.
                stateOrCompletion.notify_all();
                return std::coroutine_handle<>{};
            }
#endif

            if (previousStateOrCompletion == posting_state())
            {
                // resume_on hasn't finished publishing its continuation; it sees ready and posts the coroutine itself.
                return std::coroutine_handle<>{};
            }

            if (previousStateOrCompletion == posted_state())
            {
                // The awaiter is in the awaiting coroutine's frame, which the scheduler may resume and destroy as soon
                // as post is called, so copy what's needed first and don't touch the awaiter afterward. Returning an
                // empty handle keeps the caller from also resuming the coroutine.
                const posted_continuation& continuation{ *postedContinuation };
                const std::coroutine_handle<> handle{ continuation.handle };
                const scheduler_ref scheduler{ continuation.scheduler };
                scheduler.post_or_terminate(handle);
                return std::coroutine_handle<>{};
            }

            if (is_completion(previousStateOrCompletion))
            {
                // The completion is the awaiting coroutine, whose promise type is unknown here.
                return std::coroutine_handle<>::from_address(previousStateOrCompletion);
            }
            else
            {
                return std::coroutine_handle<>{};
            }
        }
    };

    template <typename T>
    struct task_promise_type;
}

namespace async
{
    template <typename T>
    struct task final
    {
        explicit task(const std::shared_ptr<details::task_state<T>>& state) noexcept : m_state{ state } {}

        using promise_type = details::task_promise_type<T>;

        [[nodiscard]] bool await_ready() const noexcept
        {
            void* currentStateOrCompletion{ m_state->stateOrCompletion };

            return currentStateOrCompletion == m_state->ready_state() ||
                   currentStateOrCompletion == m_state->done_state();
        }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle) const
        {
            void* handleAddress{ handle.address() };

            // In previous testing, it appeared that a non-empty continuation handle could have a nullptr .address(),
            // perhaps related to compiler or other optimizations, when it is known that no code actually needs to be
            // run when continuing. Attempts to reproduce that behavior have been unsuccessful, but still handle that
            // situation just in case. Always treat such empty continuations as "run now" so we preserve nullptr as a
            // sentinel value.
            if (handleAddress == nullptr)
            {
                return false;
            }

            return try_set_continuation(handleAddress);
        }

        [[nodiscard]] T await_resume() const
        {
            void* currentStateOrCompletion{ m_state->ready_state() };

            if (!m_state->stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, m_state->done_state()))
            {
                if (currentStateOrCompletion == m_state->done_state())
                {
                    throw std::runtime_error{ "task<T> may be co_awaited (or have await_resume() used) only once." };
                }
                else
                {
                    throw std::runtime_error{
                        "task<T>.await_resume() may not be called before await_ready() returns true."
                    };
                }
            }

            return m_state->result();
        }

        ///
        /// Returns an awaitable that gives the same result as co_await on this task, but always resumes the awaiting
        /// coroutine by calling scheduler.post, even if the task has already completed. The awaitable keeps a
        /// reference to the scheduler, which must outlive the co_await and any post call in progress (the resumed
        /// coroutine may finish, and destroy the scheduler, before post returns).
        ///
        template <typename Scheduler, std::enable_if_t<details::is_scheduler_v<Scheduler>, int> = 0>
        [[nodiscard]] details::task_resume_on<T> resume_on(Scheduler& scheduler) const noexcept
        {
            return details::task_resume_on<T>{ *this, details::scheduler_ref{ scheduler } };
        }

    private:
        friend struct details::task_waiter;

        template <typename>
        friend struct details::task_resume_on_awaiter;

        // Returns false if the task is already ready, and throws if it already has a continuation or is done.
        [[nodiscard]] bool try_set_continuation(void* continuation) const
        {
            void* currentStateOrCompletion{ m_state->running_state() };

            if (!m_state->stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, continuation))
            {
                if (currentStateOrCompletion != m_state->ready_state())
                {
                    throw std::runtime_error{ "task<T> may be co_awaited (or have await_suspend() used) only once." };
                }

                return false;
            }

            return true;
        }

        std::shared_ptr<details::task_state<T>> m_state;
    };
}

namespace async::details
{
    template <typename T>
    struct is_task : std::false_type
    {
    };

    template <typename T>
    struct is_task<::async::task<T>> : std::true_type
    {
    };

    template <typename T>
    inline constexpr bool is_task_v{ is_task<T>::value };

    // The awaitable that task<T>::resume_on returns. Each co_await on it gets its own awaiter, and so its own
    // posted_continuation: a co_await that throws because the task already has a continuation never touches the one
    // that another co_await published.
    template <typename T>
    struct task_resume_on final
    {
        task_resume_on(const ::async::task<T>& task, scheduler_ref scheduler) noexcept :
            m_task{ task }, m_scheduler{ scheduler }
        {
        }

        [[nodiscard]] task_resume_on_awaiter<T> operator co_await() const noexcept
        {
            return task_resume_on_awaiter<T>{ m_task, m_scheduler };
        }

    private:
        ::async::task<T> m_task;
        scheduler_ref m_scheduler;
    };

    // The awaiter for one co_await on a task_resume_on. It refers to the task_resume_on's task, which outlives the
    // co_await expression.
    template <typename T>
    struct task_resume_on_awaiter final
    {
        task_resume_on_awaiter(const ::async::task<T>& task, scheduler_ref scheduler) noexcept :
            m_task{ task }, m_continuation{ std::coroutine_handle<>{}, scheduler }
        {
        }

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle)
        {
            m_continuation.handle = handle;
            const scheduler_ref scheduler{ m_continuation.scheduler };
            task_state<T>& state{ *m_task.m_state };
            void* currentStateOrCompletion{ state.running_state() };

            // First claim the state, so a co_await that loses (and throws) never writes postedContinuation. Then write
            // it and publish it. Once the publishing exchange succeeds or post is called, another thread may resume
            // the coroutine and destroy its frame, including this awaiter and its reference to the task's state. So
            // each of them is the last thing this does: after them, it touches no member, no state and no frame.
            if (state.stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, state.posting_state()))
            {
                state.postedContinuation = &m_continuation;
                void* postingState{ state.posting_state() };

                if (state.stateOrCompletion.compare_exchange_strong(postingState, state.posted_state()))
                {
                    // Whoever completes the task posts the coroutine (see task_state::mark_ready).
                    return;
                }

                // The task completed while this was publishing, and mark_ready left posting the coroutine to this.
            }
            else if (currentStateOrCompletion != state.ready_state() && currentStateOrCompletion != state.done_state())
            {
                throw std::runtime_error{ "task<T> may be co_awaited (or have await_suspend() used) only once." };
            }

            // The task has already completed (or, if it's done, await_resume throws as it does for co_await).
            scheduler.post_or_terminate(handle);
        }

        T await_resume() const { return m_task.await_resume(); }

    private:
        const ::async::task<T>& m_task;
        posted_continuation m_continuation;
    };

#if defined(__cpp_lib_atomic_wait)
    // Used by awaitable_get for a task<T>, with the same results and exceptions as awaiting the task from a coroutine,
    // but it blocks on the task's state word instead, so it doesn't allocate.
    struct task_waiter final
    {
        template <typename T>
        static T get(const ::async::task<T>& awaitable)
        {
            if (!awaitable.await_ready())
            {
                const task_state<T>& state{ *awaitable.m_state };

                if (awaitable.try_set_continuation(state.waiting_state()))
                {
                    state.stateOrCompletion.wait(state.waiting_state());
                }
            }

            return awaitable.await_resume();
        }
    };
#endif
}

namespace async::details
{
    struct symmetric_transfer final
    {
        constexpr explicit symmetric_transfer(std::coroutine_handle<> continuation) noexcept :
            m_continuation{ continuation }
        {
        }

        [[nodiscard]] constexpr bool await_ready() const noexcept { return !m_continuation; }

        std::coroutine_handle<> await_suspend(std::coroutine_handle<> handle) const noexcept
        {
            std::coroutine_handle<> temp = m_continuation;
            handle.destroy();
            return temp;
        }

        constexpr void await_resume() const noexcept {}

    private:
        std::coroutine_handle<> m_continuation;
    };

    template <typename T>
    std::coroutine_handle<> get_completion(const std::weak_ptr<task_state<T>>& state) noexcept
    {
        std::shared_ptr<task_state<T>> sharedState{ state.lock() };

        if (sharedState)
        {
            const std::coroutine_handle<> possibleCompletion{ sharedState->mark_ready() };

            if (possibleCompletion)
            {
                return possibleCompletion;
            }
        }

        return std::coroutine_handle<>{};
    }

    template <typename T>
    struct task_promise_type final
    {
        task<T> get_return_object()
        {
            std::shared_ptr<task_state<T>> state{ task_state<T>::create_shared() };
            m_state = std::weak_ptr{ state };
            return task<T>{ std::move(state) };
        }

        constexpr std::suspend_never initial_suspend() const noexcept { return {}; }

        symmetric_transfer final_suspend() const noexcept { return symmetric_transfer{ get_completion(m_state) }; }

        void unhandled_exception() const noexcept
        {
            std::shared_ptr<task_state<T>> state{ m_state.lock() };

            if (state)
            {
                state->result.set_exception(std::current_exception());
            }
            else
            {
                report_unobserved_exception(std::current_exception());
            }
        }

        void return_value(T value) const noexcept
        {
            std::shared_ptr<task_state<T>> state{ m_state.lock() };

            if (state)
            {
                state->result.set_value(std::forward<T>(value));
            }
        }

    private:
        std::weak_ptr<task_state<T>> m_state;
    };

    template <>
    struct task_promise_type<void> final
    {
        task<void> get_return_object()
        {
            std::shared_ptr<task_state<void>> state{ task_state<void>::create_shared() };
            m_state = std::weak_ptr{ state };
            return task<void>{ std::move(state) };
        }

        constexpr std::suspend_never initial_suspend() const noexcept { return {}; }

        symmetric_transfer final_suspend() const noexcept { return symmetric_transfer{ get_completion(m_state) }; }

        void unhandled_exception() const noexcept
        {
            std::shared_ptr<task_state<void>> state{ m_state.lock() };

            if (state)
            {
                state->result = awaitable_result<void>{ std::current_exception() };
            }
            else
            {
                report_unobserved_exception(std::current_exception());
            }
        }

        constexpr void return_void() const noexcept {}

    private:
        std::weak_ptr<task_state<void>> m_state;
    };
}
