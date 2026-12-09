// © Microsoft Corporation. All rights reserved.

#pragma once

#include <cassert>
#include <coroutine>
#include <exception>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "atomic_acq_rel.h"
#include "task.h"

namespace async::details
{
    enum class task_completion_state
    {
        unset,
        setting,
        set
    };

    // The state shared by a task_completion_source and its copies. Its tasks point at the taskState member (sharing
    // ownership of this whole object), so coroutine-created tasks don't pay for the members only a source needs.
    template <typename T>
    struct completion_source_state final
    {
        explicit completion_source_state(scheduler_ref completionScheduler) noexcept : scheduler{ completionScheduler }
        {
            taskState.stateOrCompletion = taskState.running_state();
        }

        task_state<T> taskState;

        // The claim: only the setter that moves this from unset to setting may publish the result.
        atomic_acq_rel<task_completion_state> completionState{ task_completion_state::unset };

        // The scheduler from the constructor option, if any; never changes.
        const scheduler_ref scheduler;
    };

    template <typename T>
    struct task_completion_source_core final
    {
        task_completion_source_core() : task_completion_source_core{ scheduler_ref{} } {}

        explicit task_completion_source_core(scheduler_ref scheduler) :
            m_state{ std::make_shared<completion_source_state<T>>(scheduler) }
        {
        }

        ::async::task<T> task() const noexcept
        {
            if (!m_state)
            {
                std::terminate();
            }

            return ::async::task<T>{ std::shared_ptr<task_state<T>>{ m_state, std::addressof(m_state->taskState) } };
        }

        template <typename... Args>
        void set_value(Args&&... args)
        {
            throw_if_empty();
            std::exception_ptr completionException{};

            if (!try_set_value(completionException, args...))
            {
                if (completionException)
                {
                    std::rethrow_exception(completionException);
                }

                throw_already_completed();
            }
        }

        template <typename... Args>
        [[nodiscard]] bool try_set_value(std::exception_ptr& completionException, Args&&... args) noexcept
        {
            if (!try_claim())
            {
                clear_if_constructed_with_scheduler(completionException);
                return false;
            }

            m_state->taskState.result.set_value(std::forward<T>(args)...);
            m_state->completionState = task_completion_state::set;
            return try_complete(completionException);
        }

        template <typename... Args>
        [[nodiscard]] bool try_set_value_terminate_on_completion_exception(Args&&... args) noexcept
        {
            std::exception_ptr completionException{};

            if (!try_set_value(completionException, args...))
            {
                if (completionException)
                {
                    std::terminate();
                }

                return false;
            }

            return true;
        }

        void set_exception(const std::exception_ptr& exception)
        {
            throw_if_invalid(exception);
            throw_if_empty();
            std::exception_ptr completionException{};

            if (!try_set_exception(exception, completionException))
            {
                if (completionException)
                {
                    std::rethrow_exception(completionException);
                }

                throw_already_completed();
            }
        }

        [[nodiscard]] bool try_set_exception(
            const std::exception_ptr& exception, std::exception_ptr& completionException) noexcept
        {
            // exception and completionException may be the same object, so read exception before clearing it.
            if (!exception || !try_claim())
            {
                clear_if_constructed_with_scheduler(completionException);
                return false;
            }

            m_state->taskState.result.set_exception(exception);
            m_state->completionState = task_completion_state::set;
            return try_complete(completionException);
        }

        [[nodiscard]] bool try_set_exception_terminate_on_completion_exception(
            const std::exception_ptr& exception) noexcept
        {
            std::exception_ptr completionException{};

            if (!try_set_exception(exception, completionException))
            {
                if (completionException)
                {
                    std::terminate();
                }

                return false;
            }

            return true;
        }

    private:
        void throw_if_empty() const
        {
            if (!m_state)
            {
                throw std::runtime_error{ "The task_completion_source<T> is empty (it was moved from)." };
            }
        }

        static void throw_if_invalid(const std::exception_ptr& exception)
        {
            if (!exception)
            {
                throw std::invalid_argument{ "The exception_ptr must not be empty." };
            }
        }

        [[noreturn]] static void throw_already_completed()
        {
            throw std::runtime_error{ "The task_completion_source<T> has already been completed." };
        }

        [[nodiscard]] bool try_claim() noexcept
        {
            if (!m_state)
            {
                return false;
            }

            task_completion_state expected{ task_completion_state::unset };
            return m_state->completionState.compare_exchange_strong(expected, task_completion_state::setting);
        }

        // A source constructed with a scheduler never resumes the awaiter inline, so its completionException is always
        // left empty, even when it doesn't complete the task. Other sources leave it unchanged then, as in 1.3.0.
        void clear_if_constructed_with_scheduler(std::exception_ptr& completionException) const noexcept
        {
            if (m_state && m_state->scheduler)
            {
                completionException = {};
            }
        }

        // Resumes or posts the awaiter, if any. Posts through the constructor's scheduler if any; otherwise resumes
        // inline and returns false with any exception that resuming throws.
        bool try_complete(std::exception_ptr& exception) noexcept
        {
            assert(m_state->completionState.load() == task_completion_state::set);
            exception = {};

            // Once the task is ready, its awaiter may destroy this source, so hold a reference for mark_ready and for
            // the rest of this call.
            const std::shared_ptr<completion_source_state<T>> state{ m_state };
            const std::coroutine_handle<> possibleCompletion{ state->taskState.mark_ready() };

            if (!possibleCompletion)
            {
                return true;
            }

            if (state->scheduler)
            {
                state->scheduler.post_or_terminate(possibleCompletion);
                return true;
            }

            try
            {
                possibleCompletion();
            }
            catch (...)
            {
                exception = std::current_exception();
                return false;
            }

            return true;
        }

        std::shared_ptr<completion_source_state<T>> m_state;
    };
}

namespace async
{
    // Copies share one completion: the same task, completed at most once by whichever copy completes it first.
    // Different copies may be used on different threads; a moved-from source is empty.
    template <typename T>
    struct task_completion_source final
    {
        task_completion_source() = default;

        ///
        /// Makes set_value, set_exception and the try_ overloads (from this source and its copies) post the awaiting
        /// coroutine to scheduler instead of resuming it inline. The scheduler must outlive the completion and any post
        /// call in progress: the resumed coroutine may finish, and destroy the scheduler, before post returns.
        ///
        template <typename Scheduler, std::enable_if_t<details::is_scheduler_v<Scheduler>, int> = 0>
        explicit task_completion_source(Scheduler& scheduler) : m_core{ details::scheduler_ref{ scheduler } }
        {
        }

        ::async::task<T> task() const noexcept { return m_core.task(); }

        void set_value(T value) { m_core.set_value(value); }

        ///
        /// @deprecated Use try_set_value(T, std::exception_ptr&) instead.
        ///
        [[nodiscard]] bool try_set_value(T value) noexcept
        {
            return m_core.try_set_value_terminate_on_completion_exception(std::forward<T>(value));
        }

        [[nodiscard]] bool try_set_value(T value, std::exception_ptr& completionException) noexcept
        {
            return m_core.try_set_value(completionException, std::forward<T>(value));
        }

        void set_exception(const std::exception_ptr& exception) { m_core.set_exception(exception); }

        ///
        /// @deprecated Use try_set_exception(const std::exception_ptr&, std::exception_ptr&) instead.
        ///
        [[nodiscard]] bool try_set_exception(const std::exception_ptr& exception) noexcept
        {
            return m_core.try_set_exception_terminate_on_completion_exception(exception);
        }

        [[nodiscard]] bool try_set_exception(
            const std::exception_ptr& exception, std::exception_ptr& completionException) noexcept
        {
            return m_core.try_set_exception(exception, completionException);
        }

    private:
        details::task_completion_source_core<T> m_core;
    };

    template <>
    struct task_completion_source<void> final
    {
        task_completion_source() = default;

        ///
        /// Makes set_value, set_exception and the try_ overloads (from this source and its copies) post the awaiting
        /// coroutine to scheduler instead of resuming it inline. The scheduler must outlive the completion and any post
        /// call in progress: the resumed coroutine may finish, and destroy the scheduler, before post returns.
        ///
        template <typename Scheduler, std::enable_if_t<details::is_scheduler_v<Scheduler>, int> = 0>
        explicit task_completion_source(Scheduler& scheduler) : m_core{ details::scheduler_ref{ scheduler } }
        {
        }

        ::async::task<void> task() const noexcept { return m_core.task(); }

        void set_value() { m_core.set_value(); }

        ///
        /// @deprecated Use try_set_value(std::exception_ptr&) instead.
        ///
        [[nodiscard]] bool try_set_value() noexcept { return m_core.try_set_value_terminate_on_completion_exception(); }

        [[nodiscard]] bool try_set_value(std::exception_ptr& completionException) noexcept
        {
            return m_core.try_set_value(completionException);
        }

        void set_exception(const std::exception_ptr& exception) { m_core.set_exception(exception); }

        ///
        /// @deprecated Use try_set_exception(const std::exception_ptr&, std::exception_ptr&) instead.
        ///
        [[nodiscard]] bool try_set_exception(const std::exception_ptr& exception) noexcept
        {
            return m_core.try_set_exception_terminate_on_completion_exception(exception);
        }

        [[nodiscard]] bool try_set_exception(
            const std::exception_ptr& exception, std::exception_ptr& completionException) noexcept
        {
            return m_core.try_set_exception(exception, completionException);
        }

    private:
        details::task_completion_source_core<void> m_core;
    };
}
