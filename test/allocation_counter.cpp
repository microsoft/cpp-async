// © Microsoft Corporation. All rights reserved.

#include "allocation_counter.h"

#if defined(CPP_ASYNC_TEST_COUNT_ALLOCATIONS)
#include <cstdlib>
#include <new>

// Replace the global allocation functions to count each thread's heap allocations, so tests can check that an
// operation doesn't allocate.
namespace
{
    thread_local std::size_t t_allocationCount{};

    void* counted_allocate(std::size_t size) noexcept
    {
        ++t_allocationCount;
        return std::malloc(size == 0 ? 1 : size);
    }

    void* counted_allocate_or_throw(std::size_t size)
    {
        void* allocation{ counted_allocate(size) };

        if (allocation == nullptr)
        {
            throw std::bad_alloc{};
        }

        return allocation;
    }
}

std::size_t this_thread_allocation_count() noexcept { return t_allocationCount; }

void* operator new(std::size_t size) { return counted_allocate_or_throw(size); }

void* operator new[](std::size_t size) { return counted_allocate_or_throw(size); }

void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return counted_allocate(size); }

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return counted_allocate(size); }

void operator delete(void* allocation) noexcept { std::free(allocation); }

void operator delete[](void* allocation) noexcept { std::free(allocation); }

void operator delete(void* allocation, std::size_t) noexcept { std::free(allocation); }

void operator delete[](void* allocation, std::size_t) noexcept { std::free(allocation); }

void operator delete(void* allocation, const std::nothrow_t&) noexcept { std::free(allocation); }

void operator delete[](void* allocation, const std::nothrow_t&) noexcept { std::free(allocation); }
#endif
