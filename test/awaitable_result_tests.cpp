// © Microsoft Corporation. All rights reserved.

#include <utility>
#include <catch2/catch.hpp>
#include "async/awaitable_result.h"

namespace
{
    // Counts live objects. It has no move constructor, so moving it copies, and the moved-from object still owns its
    // resources until it's destroyed.
    struct live_counted final
    {
        live_counted() noexcept { ++live; }

        live_counted(const live_counted&) noexcept { ++live; }

        live_counted& operator=(const live_counted&) = delete;

        ~live_counted() noexcept { --live; }

        static inline int live{};
    };
}

TEST_CASE("awaitable_result<T> move constructor leaves the moved-from value to be destroyed")
{
    // Arrange
    live_counted::live = 0;

    {
        async::awaitable_result<live_counted> source{};
        source.set_value(live_counted{});

        // Act
        async::awaitable_result<live_counted> moved{ std::move(source) };
    }

    // Assert
    REQUIRE(live_counted::live == 0);
}

#if defined(__cpp_constinit)
namespace
{
    constinit async::awaitable_result<int> g_constantInitializedResult{};
}

TEST_CASE("awaitable_result<T> default constructor supports constant initialization")
{
    // Arrange
    constexpr int expected{ 123 };

    // Act
    g_constantInitializedResult.set_value(expected);

    // Assert
    REQUIRE(expected == g_constantInitializedResult());
}
#endif
