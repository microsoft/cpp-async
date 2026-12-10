// © Microsoft Corporation. All rights reserved.

#pragma once

#include <atomic>
#include <cassert>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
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
    struct task_awaiter;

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

    // The part of a task's state that doesn't depend on T.
    //
    // Two counts own the state, like a shared_ptr control block, but without its type erasure and weak_ptr::lock:
    // - strong: the task and task_completion_source copies, which own the result, and the awaiter of a co_await on
    //   the task while its coroutine is suspended. With none left, nothing can observe the result, so the coroutine
    //   doesn't store it and doesn't resume a stored continuation.
    // - weak: the coroutine's promise (until the coroutine frame is destroyed), one unit for all strong owners
    //   together, and a completing task_completion_source while it completes. The state is freed, with the result, when
    //   it reaches 0.
    struct task_state_base
    {
        // Destroys the state (including its result) and frees it. Set where T is complete, so tasks can be copied and
        // destroyed where it isn't, as with a shared_ptr.
        using destroy_function = void (*)(task_state_base*) noexcept;

        task_state_base(std::uint32_t initialStrong, destroy_function destroy) noexcept :
            stateOrCompletion{}, strong{ initialStrong }, weak{ 1 }, m_destroy{ destroy }
        {
        }

        task_state_base(const task_state_base&) = delete;
        task_state_base& operator=(const task_state_base&) = delete;

        void add_strong() noexcept { strong.fetch_add(1, std::memory_order_relaxed); }

        // For a caller that holds a strong reference: keeps the memory alive after that reference goes.
        void add_weak() noexcept { weak.fetch_add(1, std::memory_order_relaxed); }

        void release_strong() noexcept
        {
            // As libstdc++'s shared_ptr does, free without atomic read-modify-writes when the caller owns everything.
            // Read strong first: strong == 1 means this is the last task or task_completion_source copy, and the
            // acquire synchronizes with every earlier release. Only the holder of a strong reference takes another (by
            // copying a task or a source, by calling task(), or in a co_await that suspends on the task it holds), so
            // no other can be taken after this read. The coroutine's promise never takes one; it holds a weak reference
            // until its frame is destroyed, which the read of weak below sees. A task_completion_source's weak
            // reference while it completes is taken while that source still holds a strong reference, so it happens
            // before this read and the read of weak below sees it, unless it's already released. (Reading weak first
            // would miss a weak reference that a completing source takes between the two reads, before it releases its
            // strong reference.)
            if (strong.load(std::memory_order_acquire) == 1 && weak.load(std::memory_order_acquire) == 1)
            {
                m_destroy(this);
                return;
            }

            if (strong.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                release_weak();
            }
        }

        void release_weak() noexcept
        {
            // weak == 1 means the caller holds the only weak reference, so no strong owner (whose unit would count)
            // and no promise is left to take another.
            if (weak.load(std::memory_order_acquire) == 1 || weak.fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                m_destroy(this);
            }
        }

        [[nodiscard]] bool has_strong_owner() const noexcept { return strong.load(std::memory_order_acquire) != 0; }

        // See task_state.
        atomic_acq_rel<void*> stateOrCompletion;
        std::atomic<std::uint32_t> strong;
        std::atomic<std::uint32_t> weak;

    private:
        destroy_function m_destroy;
    };

    // Allocates memory for a State (a task_state, or a type derived from it), aligned as it needs.
    template <typename State>
    void* allocate_state()
    {
        if constexpr (alignof(State) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        {
            return ::operator new(sizeof(State), std::align_val_t{ alignof(State) });
        }
        else
        {
            return ::operator new(sizeof(State));
        }
    }

    // The destroy function for a State constructed in memory from allocate_state<State>: destroys it (including its
    // result) and frees it.
    template <typename State>
    void destroy_state(task_state_base* base) noexcept
    {
        State* const state{ static_cast<State*>(base) };
        state->~State();

        // Unsized, so it also builds without sized deallocation (for example, Clang's -fno-sized-deallocation).
        if constexpr (alignof(State) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
        {
            ::operator delete(state, std::align_val_t{ alignof(State) });
        }
        else
        {
            ::operator delete(state);
        }
    }

    // Not final: task_completion_source derives its state from this, to keep its claim in the same allocation.
    template <typename T>
    struct task_state : task_state_base
    {
        explicit task_state(std::uint32_t initialStrong) noexcept :
            task_state{ initialStrong, &destroy_state<task_state> }
        {
        }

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

        // Creates a state in its own allocation.
        static task_state* create(std::uint32_t initialStrong)
        {
            return ::new (allocate_state<task_state>()) task_state{ initialStrong };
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

        // The markers below are addresses inside stateOrCompletion itself, so they differ from each other, from
        // running_state (this object's address, not inside stateOrCompletion's later bytes), ready_state and
        // done_state, and from any coroutine frame's address, without assuming anything about how frame addresses are
        // aligned.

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

        // Publishes the result and returns the coroutine to resume, if any.
        //
        // This touches the state after the exchange, when an awaiter may already have consumed the result and
        // released its references. So every caller must keep the memory alive for the whole call: the coroutine frame
        // holds its weak reference until it's destroyed, and task_completion_source takes one while it completes.
        [[nodiscard]] std::coroutine_handle<> mark_ready() noexcept
        {
            // mark_ready() must not be called if the task state has already moved to "done".
            assert(!is_done());

            // With no task or task_completion_source left, nothing can observe the result, and a stored continuation
            // may belong to a coroutine that was destroyed while it held the last task, so don't resume it.
            if (!has_strong_owner())
            {
                return std::coroutine_handle<>{};
            }

            void* previousStateOrCompletion{ stateOrCompletion.exchange(ready_state()) };

#if defined(__cpp_lib_atomic_wait)
            if (previousStateOrCompletion == waiting_state())
            {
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

    protected:
        task_state(std::uint32_t initialStrong, destroy_function destroy) noexcept :
            task_state_base{ initialStrong, destroy }, result{}
        {
            stateOrCompletion = running_state();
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
        // Takes ownership of one strong reference to state.
        explicit task(details::task_state<T>* state) noexcept : m_state{ state } {}

        task(const task& other) noexcept : m_state{ other.m_state }
        {
            if (m_state)
            {
                m_state->add_strong();
            }
        }

        task(task&& other) noexcept : m_state{ std::exchange(other.m_state, nullptr) } {}

        ~task() noexcept
        {
            if (m_state)
            {
                m_state->release_strong();
            }
        }

        task& operator=(const task& other) noexcept
        {
            task copy{ other };
            std::swap(m_state, copy.m_state);
            return *this;
        }

        task& operator=(task&& other) noexcept
        {
            task moved{ std::move(other) };
            std::swap(m_state, moved.m_state);
            return *this;
        }

        using promise_type = details::task_promise_type<T>;

        [[nodiscard]] bool await_ready() const noexcept { return ready(state()); }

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

        [[nodiscard]] T await_resume() const { return resume(state()); }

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
        friend struct details::task_awaiter;

        template <typename>
        friend struct details::task_resume_on_awaiter;

        // Returns false if the task is already ready, and throws if it already has a continuation or is done.
        [[nodiscard]] bool try_set_continuation(void* continuation) const
        {
            void* currentStateOrCompletion{ state().running_state() };

            if (!state().stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, continuation))
            {
                if (currentStateOrCompletion != state().ready_state())
                {
                    throw_already_awaited();
                }

                return false;
            }

            return true;
        }

        [[noreturn]] static void throw_already_awaited()
        {
            throw std::runtime_error{ "task<T> may be co_awaited (or have await_suspend() used) only once." };
        }

        [[nodiscard]] static bool ready(const details::task_state<T>& state) noexcept
        {
            void* currentStateOrCompletion{ state.stateOrCompletion };

            return currentStateOrCompletion == state.ready_state() || currentStateOrCompletion == state.done_state();
        }

        [[nodiscard]] static T resume(details::task_state<T>& state)
        {
            void* currentStateOrCompletion{ state.ready_state() };

            if (!state.stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, state.done_state()))
            {
                if (currentStateOrCompletion == state.done_state())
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

            return state.result();
        }

        [[nodiscard]] details::task_state<T>& state() const noexcept
        {
            return *static_cast<details::task_state<T>*>(m_state);
        }

        // Only the part of the state that doesn't depend on T, so copying and destroying a task doesn't need a
        // complete T (as with 1.x's shared_ptr).
        details::task_state_base* m_state;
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

    // Releases a strong reference to a task's state, if any, when it goes out of scope.
    struct strong_reference_release final
    {
        explicit strong_reference_release(task_state_base* state) noexcept : m_state{ state } {}

        strong_reference_release(const strong_reference_release&) = delete;
        strong_reference_release& operator=(const strong_reference_release&) = delete;

        ~strong_reference_release() noexcept
        {
            if (m_state)
            {
                m_state->release_strong();
            }
        }

    private:
        task_state_base* m_state;
    };

    // The awaiter for co_await on a task<T>, in the awaiting coroutine's frame. It refers to the task's state, not to
    // the task object, which the awaiting code may reassign or destroy while the coroutine is suspended. Before it
    // publishes the coroutine as the task's continuation, it takes a strong reference to the state, which it releases
    // in await_resume or its destructor. A co_await that doesn't suspend uses the state while the task object is still
    // unchanged, so it takes no reference.
    //
    // If the awaiting coroutine is destroyed while it's suspended here (by a coroutine type that owns its frame, say),
    // this awaiter is destroyed with the frame while the coroutine may still be the task's continuation. Then its
    // destructor puts the state word back to running, so completion doesn't resume the destroyed frame, and another
    // copy of the task can still be awaited. If completion has already taken the coroutine out of the state word (the
    // destruction raced completion, or a task_completion_source constructed with a scheduler has posted it), the
    // exchange fails and nothing can be done here: the caller must not destroy a coroutine that something else is about
    // to resume, and a scheduler that destroys a posted coroutine instead of resuming it is fine.
    template <typename T>
    struct task_awaiter final
    {
        explicit task_awaiter(const ::async::task<T>& task) noexcept : m_state{ &task.state() } {}

        task_awaiter(task_awaiter&& other) noexcept :
            m_state{ other.m_state },
            m_continuation{ std::exchange(other.m_continuation, nullptr) },
            m_reference{ std::exchange(other.m_reference, nullptr) }
        {
        }

        task_awaiter(const task_awaiter&) = delete;
        task_awaiter& operator=(const task_awaiter&) = delete;
        task_awaiter& operator=(task_awaiter&&) = delete;

        ~task_awaiter() noexcept
        {
            if (m_continuation != nullptr)
            {
                void* expected{ m_continuation };
                static_cast<void>(
                    m_state->stateOrCompletion.compare_exchange_strong(expected, m_state->running_state()));
            }

            const strong_reference_release release{ m_reference };
        }

        [[nodiscard]] bool await_ready() const noexcept { return ::async::task<T>::ready(*m_state); }

        [[nodiscard]] bool await_suspend(std::coroutine_handle<> handle)
        {
            void* const handleAddress{ handle.address() };

            // See task<T>::await_suspend.
            if (handleAddress == nullptr)
            {
                return false;
            }

            // Hold the state and record the continuation before publishing it: once the exchange succeeds, another
            // thread may resume the coroutine, which destroys this awaiter, so after that this touches nothing.
            task_state<T>& state{ *m_state };
            state.add_strong();
            m_reference = m_state;
            m_continuation = handleAddress;
            void* currentStateOrCompletion{ state.running_state() };

            if (state.stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, handleAddress))
            {
                return true;
            }

            m_continuation = nullptr;
            const strong_reference_release release{ std::exchange(m_reference, nullptr) };

            if (currentStateOrCompletion != state.ready_state())
            {
                ::async::task<T>::throw_already_awaited();
            }

            return false;
        }

        T await_resume()
        {
            m_continuation = nullptr;
            const strong_reference_release release{ std::exchange(m_reference, nullptr) };
            return ::async::task<T>::resume(*m_state);
        }

    private:
        task_state<T>* m_state;

        // The awaiting coroutine's address while it may be the task's continuation, or nullptr.
        void* m_continuation{};

        // m_state while this holds a strong reference to it, or nullptr.
        task_state_base* m_reference{};
    };
}

namespace async
{
    ///
    /// Returns the awaiter that co_await uses for a task, with the same results and exceptions as the task's
    /// await_ready, await_suspend and await_resume members. If the awaiting coroutine is destroyed while it's
    /// suspended on the task, and completion hasn't started resuming it, the awaiter takes the coroutine back out of
    /// the task, so completing the task doesn't resume it. It's a function template, found through the task's
    /// namespace, so a non-template operator co_await that a user declares for a particular task type is preferred
    /// over it, as it was before task<T> had one.
    ///
    template <typename T>
    [[nodiscard]] details::task_awaiter<T> operator co_await(const task<T>& awaitable) noexcept
    {
        return details::task_awaiter<T>{ awaitable };
    }
}

namespace async::details
{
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

    // The awaiter for one co_await on a task_resume_on. Like task_awaiter, it refers to the task's state rather than to
    // the task_resume_on's task, which the awaiting code may reassign or destroy while the coroutine is suspended, and
    // it holds a strong reference to the state from await_suspend until await_resume or its destructor. (It always
    // suspends.)
    //
    // Like task_awaiter, if the awaiting coroutine is destroyed while its continuation is published (the state word is
    // posted_state), the destructor puts the state word back to running, so completion doesn't post the destroyed
    // coroutine. Once the coroutine has been posted, nothing can take it back from the scheduler.
    template <typename T>
    struct task_resume_on_awaiter final
    {
        task_resume_on_awaiter(const ::async::task<T>& task, scheduler_ref scheduler) noexcept :
            m_state{ &task.state() }, m_continuation{ std::coroutine_handle<>{}, scheduler }
        {
        }

        task_resume_on_awaiter(task_resume_on_awaiter&& other) noexcept :
            m_state{ other.m_state },
            m_continuation{ other.m_continuation },
            m_reference{ std::exchange(other.m_reference, nullptr) },
            m_published{ std::exchange(other.m_published, false) }
        {
        }

        task_resume_on_awaiter(const task_resume_on_awaiter&) = delete;
        task_resume_on_awaiter& operator=(const task_resume_on_awaiter&) = delete;
        task_resume_on_awaiter& operator=(task_resume_on_awaiter&&) = delete;

        ~task_resume_on_awaiter() noexcept
        {
            if (m_published)
            {
                // posted_state can only be this awaiter's: no other continuation can be published until the state
                // word goes back to running, which only this does.
                void* expected{ m_state->posted_state() };
                static_cast<void>(
                    m_state->stateOrCompletion.compare_exchange_strong(expected, m_state->running_state()));
            }

            const strong_reference_release release{ m_reference };
        }

        [[nodiscard]] constexpr bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> handle)
        {
            m_continuation.handle = handle;
            const scheduler_ref scheduler{ m_continuation.scheduler };
            task_state<T>& state{ *m_state };
            state.add_strong();
            m_reference = m_state;
            void* currentStateOrCompletion{ state.running_state() };

            // First claim the state, so a co_await that loses (and throws) never writes postedContinuation. Then write
            // it and publish it. Once the publishing exchange succeeds or post is called, another thread may resume
            // the coroutine and destroy its frame, including this awaiter and its reference to the task's state. So
            // each of them is the last thing this does: after them, it touches no member, no state and no frame.
            if (state.stateOrCompletion.compare_exchange_strong(currentStateOrCompletion, state.posting_state()))
            {
                state.postedContinuation = &m_continuation;
                void* postingState{ state.posting_state() };
                m_published = true;

                if (state.stateOrCompletion.compare_exchange_strong(postingState, state.posted_state()))
                {
                    // Whoever completes the task posts the coroutine (see task_state::mark_ready).
                    return;
                }

                // The task completed while this was publishing, and mark_ready left posting the coroutine to this.
                m_published = false;
            }
            else if (currentStateOrCompletion != state.ready_state() && currentStateOrCompletion != state.done_state())
            {
                const strong_reference_release release{ std::exchange(m_reference, nullptr) };
                ::async::task<T>::throw_already_awaited();
            }

            // The task has already completed (or, if it's done, await_resume throws as it does for co_await).
            scheduler.post_or_terminate(handle);
        }

        T await_resume()
        {
            m_published = false;
            const strong_reference_release release{ std::exchange(m_reference, nullptr) };
            return ::async::task<T>::resume(*m_state);
        }

    private:
        task_state<T>* m_state;
        posted_continuation m_continuation;

        // m_state while this holds a strong reference to it, or nullptr.
        task_state_base* m_reference{};

        // Whether this awaiter's continuation is, or may be, published in the state word (as posted_state).
        bool m_published{};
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
                const task_state<T>& state{ awaitable.state() };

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
            // This awaiter is in the frame, so copy the continuation before destroying the frame (#26).
            std::coroutine_handle<> temp = m_continuation;
            handle.destroy();
            return temp;
        }

        constexpr void await_resume() const noexcept {}

    private:
        std::coroutine_handle<> m_continuation;
    };

    template <typename T>
    struct task_promise_base
    {
        task_promise_base() noexcept = default;

        task_promise_base(const task_promise_base&) = delete;
        task_promise_base& operator=(const task_promise_base&) = delete;

        // Runs when the coroutine frame is destroyed: at completion (see final_suspend), or when it's destroyed
        // externally while suspended. Either way, any task copies keep the state.
        ~task_promise_base() noexcept
        {
            if (m_state)
            {
                m_state->release_weak();
            }
        }

        ::async::task<T> get_return_object()
        {
            // One strong reference for the task, and weak references for this promise and for the strong owners.
            m_state = task_state<T>::create(1);
            m_state->weak.store(2, std::memory_order_relaxed);
            return ::async::task<T>{ m_state };
        }

        constexpr std::suspend_never initial_suspend() const noexcept { return {}; }

        // The order matters (2cf711b, #26): mark_ready publishes the result while this promise still holds its weak
        // reference; symmetric_transfer then copies the continuation out, destroys the frame (which releases that
        // reference and may free the state), and resumes the copy. Nothing touches the promise or the state after
        // the frame is destroyed.
        symmetric_transfer final_suspend() const noexcept { return symmetric_transfer{ m_state->mark_ready() }; }

        void unhandled_exception() const noexcept
        {
            if (m_state->has_strong_owner())
            {
                m_state->result.set_exception(std::current_exception());
            }
            else
            {
                report_unobserved_exception(std::current_exception());
            }
        }

    protected:
        // With no task left, the result isn't stored. If the last task goes after this check, while the coroutine
        // still runs (destroying its locals, say), the result is destroyed with the state, once the coroutine
        // completes.
        [[nodiscard]] task_state<T>& state_for_result() const noexcept { return *m_state; }

    private:
        task_state<T>* m_state{};
    };

    template <typename T>
    struct task_promise_type final : task_promise_base<T>
    {
        void return_value(T value) const noexcept
        {
            task_state<T>& state{ this->state_for_result() };

            if (state.has_strong_owner())
            {
                state.result.set_value(std::forward<T>(value));
            }
        }
    };

    template <>
    struct task_promise_type<void> final : task_promise_base<void>
    {
        constexpr void return_void() const noexcept {}
    };
}
