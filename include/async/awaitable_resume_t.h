// © Microsoft Corporation. All rights reserved.

#pragma once

#include <type_traits>
#include <utility>

namespace async::details
{
    template <typename T, typename = std::void_t<void, void>>
    struct co_await_operator_or_self final
    {
        using type = T;
    };

    // MSVC uses the std::void_t specializations below because the constrained versions failed to compile with MSVC's
    // C++20 mode (5b85f56); Clang, including clang-cl, needs the constrained versions in C++20 (293cce5).
#if defined(__cpp_concepts) && (!defined(_MSC_VER) || defined(__clang__))

    // co_await applies operator co_await to the awaitable as an rvalue (callers co_await std::move(awaitable)), so
    // check the rvalue form, which also accepts &&-qualified member and T&& non-member overloads.
    template <typename T>
        requires(requires { std::declval<T>().operator co_await(); })
    struct co_await_operator_or_self<T> final
    {
        using type = decltype(std::declval<T>().operator co_await());
    };

    template <typename T>
        requires(requires { operator co_await(std::declval<T>()); })
    struct co_await_operator_or_self<T> final
    {
        using type = decltype(operator co_await(std::declval<T>()));
    };

#else
    template <typename T>
    struct co_await_operator_or_self<T, std::void_t<decltype(std::declval<T>().operator co_await()), void>> final
    {
        using type = decltype(std::declval<T>().operator co_await());
    };

    template <typename T>
    struct co_await_operator_or_self<T, std::void_t<void, decltype(operator co_await(std::declval<T>()))>> final
    {
        using type = decltype(operator co_await(std::declval<T>()));
    };

#endif

    template <typename T>
    using co_await_t = typename co_await_operator_or_self<T>::type;

    template <typename T>
    struct awaitable_resume final
    {
        using type = decltype(std::declval<co_await_t<T>>().await_resume());
    };
}

namespace async
{
    template <typename T>
    using awaitable_resume_t = typename details::awaitable_resume<T>::type;
}
