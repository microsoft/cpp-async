// © Microsoft Corporation. All rights reserved.

#pragma once

#include <cassert>
#include <coroutine>
#include <exception>
#include <new>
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

    // A task_completion_source's state: the task's state and the claim, in one allocation. Only the setter that moves
    // the claim from unset to setting may publish the result. Coroutine-created tasks use a plain task_state, so they
    // don't pay for the claim.
    template <typename T>
    struct task_completion_source_state final : task_state<T>
    {
        task_completion_source_state() noexcept : task_state<T>{ 1, &destroy_state<task_completion_source_state> } {}

        static task_completion_source_state* create()
        {
            return ::new (allocate_state<task_completion_source_state>()) task_completion_source_state{};
        }

        atomic_acq_rel<task_completion_state> claim{ task_completion_state::unset };
    };

    // A task_completion_source and its copies share one task_completion_source_state. Each copy also holds the
    // constructor's scheduler, if any, which never changes, so coroutine-created tasks don't pay for it.
    template <typename T>
    struct task_completion_source_core final
    {
        task_completion_source_core() : task_completion_source_core{ scheduler_ref{} } {}

        explicit task_completion_source_core(scheduler_ref scheduler) :
            m_state{ task_completion_source_state<T>::create() }, m_scheduler{ scheduler }
        {
        }

        task_completion_source_core(const task_completion_source_core& other) noexcept :
            m_state{ other.m_state }, m_scheduler{ other.m_scheduler }
        {
            if (m_state)
            {
                m_state->add_strong();
            }
        }

        task_completion_source_core(task_completion_source_core&& other) noexcept :
            m_state{ std::exchange(other.m_state, nullptr) }, m_scheduler{ other.m_scheduler }
        {
        }

        ~task_completion_source_core() noexcept
        {
            if (m_state)
            {
                m_state->release_strong();
            }
        }

        task_completion_source_core& operator=(const task_completion_source_core& other) noexcept
        {
            task_completion_source_core copy{ other };
            swap(copy);
            return *this;
        }

        task_completion_source_core& operator=(task_completion_source_core&& other) noexcept
        {
            task_completion_source_core moved{ std::move(other) };
            swap(moved);
            return *this;
        }

        ::async::task<T> task() const noexcept
        {
            if (!m_state)
            {
                std::terminate();
            }

            m_state->add_strong();
            return ::async::task<T>{ m_state };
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

            m_state->result.set_value(std::forward<T>(args)...);
            m_state->claim = task_completion_state::set;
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

            m_state->result.set_exception(exception);
            m_state->claim = task_completion_state::set;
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
        void swap(task_completion_source_core& other) noexcept
        {
            std::swap(m_state, other.m_state);
            std::swap(m_scheduler, other.m_scheduler);
        }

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
            return m_state->claim.compare_exchange_strong(expected, task_completion_state::setting);
        }

        // A source constructed with a scheduler never resumes the awaiter inline, so its completionException is always
        // left empty, even when it doesn't complete the task. Other sources leave it unchanged then, as in 1.3.0.
        void clear_if_constructed_with_scheduler(std::exception_ptr& completionException) const noexcept
        {
            if (m_state && m_scheduler)
            {
                completionException = {};
            }
        }

        // Resumes or posts the awaiter, if any. Posts through the constructor's scheduler if any; otherwise resumes
        // inline and returns false with any exception that resuming throws.
        bool try_complete(std::exception_ptr& exception) noexcept
        {
            assert(m_state->claim.load() == task_completion_state::set);
            exception = {};

            // Once the task is ready, its awaiter may destroy this source and every task, so read what's needed now,
            // and keep the state's memory alive through mark_ready. After it, touch only locals.
            task_state<T>* const state{ m_state };
            const scheduler_ref scheduler{ m_scheduler };
            state->add_weak();
            const std::coroutine_handle<> possibleCompletion{ state->mark_ready() };
            state->release_weak();

            if (!possibleCompletion)
            {
                return true;
            }

            if (scheduler)
            {
                scheduler.post_or_terminate(possibleCompletion);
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

        task_completion_source_state<T>* m_state;
        scheduler_ref m_scheduler;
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
