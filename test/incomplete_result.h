// © Microsoft Corporation. All rights reserved.

#pragma once

#include "async/task.h"

// Defined only in task_state_tests.cpp; incomplete_result_task.cpp handles tasks of it without its definition.
struct incomplete_result;

void copy_assign_and_destroy(const async::task<incomplete_result>& original);
