// © Microsoft Corporation. All rights reserved.

// This file never sees incomplete_result's definition, so it checks that copying, assigning and destroying a task<T>
// doesn't require a complete T, as with 1.x's shared_ptr-based state.

#include <utility>
#include "async/task.h"
#include "incomplete_result.h"

void copy_assign_and_destroy(const async::task<incomplete_result>& original)
{
    async::task<incomplete_result> copy{ original };
    async::task<incomplete_result> moved{ std::move(copy) };
    copy = moved;
    moved = std::move(copy);
}
