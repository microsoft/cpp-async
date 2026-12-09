// © Microsoft Corporation. All rights reserved.

#include <catch2/catch.hpp>
#include "async/awaitable_result.h"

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
