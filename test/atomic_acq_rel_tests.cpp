// © Microsoft Corporation. All rights reserved.

#include <catch2/catch.hpp>
#include "async/atomic_acq_rel.h"

TEST_CASE("atomic_acq_rel<T> volatile store sets the value")
{
    // Arrange
    constexpr int expected{ 123 };
    volatile async::details::atomic_acq_rel<int> value{ 0 };

    // Act
    value.store(expected);

    // Assert
    REQUIRE(expected == value.load());
}
