// © Microsoft Corporation. All rights reserved.

#pragma once

#include <cstddef>

// The build defines CPP_ASYNC_TEST_COUNT_ALLOCATIONS only without sanitizers, whose runtimes replace the global
// allocation functions that allocation_counter.cpp replaces.
#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS)
// Returns the number of heap allocations made so far on the calling thread.
[[nodiscard]] std::size_t this_thread_allocation_count() noexcept;
#endif
