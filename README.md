# cpp-async

C++ 20 contains the core language support needed to make coroutines (async/await) possible, but it does not provide the
related types needed to write an actual coroutine or functions to consume coroutines in common ways. This repository
provides support types and functions to fill that gap, until such capabilities are made available as part of the C++
Standard Library.

# Status

cpp-async is maintained and available through vcpkg. It is a small, portable library for code that already has its own
threads, callbacks or event loop: a coroutine `task<T>` type, a .NET-style `task_completion_source<T>` for completing a
task from non-coroutine code, and helpers to block on, continue from or convert any awaitable. It doesn't provide a
thread pool, scheduler, timers or `when_all`/`when_any`.

Design choices to know before adopting it:
* `task<T>` is eager, like .NET's `Task`: calling a coroutine that returns a `task<T>` runs it immediately, up to its
  first suspension, rather than when the task is first co_awaited.
* `task<T>` is copyable; copies share one result, which may be co_awaited only once.
* Cancellation is up to the caller; see Cancellation below for patterns built on std::stop_token.

Roadmap: [#33](https://github.com/microsoft/cpp-async/issues/33). Why the library is designed this way: [DESIGN.md](DESIGN.md).

# awaitable_get()

This function allows blocking the calling thread until an awaitable completes and returns the awaitable's value (or
void, as appropriate). It works with any awaitable type.

Example usage:
```c++
inline /*<some_awaitable_type>*/ run_async() { co_return; }

int main()
{
    async::awaitable_get(run_async());
}
```

```c++
inline /*<some_awaitable_type>*/ read_file_async()
{
    co_await /* some awaitable object */;
    co_return std::string{ "file contents" };
}

int main()
{
    std::string text{ async::awaitable_get(read_file_async()) };
    printf("%s\n", text.c_str());
}
```

# awaitable_then()

This function allows scheduling a single continuation to run when an awaitable completes. It provides a single argument
to the continuation, which, when invoked, returns the awaitable's value (or void, as appropriate) if the awaitable
succeeded or throws if the awaitable failed. It works with any awaitable type.

If the provided continuation throws, awaitable_then terminates the process, whether the awaitable completed before
awaitable_then returned or later. (To avoid this behavior, catch exceptions inside the continuation, as the second
example below does.) Before version 1.3.0, the exception instead propagated to whatever code completed the awaitable:
the caller of awaitable_then, or the code that resumed the awaitable, such as task_completion_source<T>::set_value.

Example usage:
```c++
inline /*<some_awaitable_type>*/ read_file_async()
{
    co_await /* some awaitable object */;
    co_return std::string{ "file contents" };
}

int main()
{
    async::event_signal done{};
    async::awaitable_then(read_file_async(), [&done](async::awaitable_result<std::string> result)
        {
            printf("%s\n", result().c_str());
            done.set();
        });
    done.wait();
}
```

```c++
inline /*<some_awaitable_type>*/ read_file_async()
{
    co_await /* some awaitable object */;
    co_return std::string{ "file contents" };
}

std::future<std::string> read_file_future()
{
    std::shared_ptr<std::promise<std::string>> promise{ std::make_shared<std::promise<std::string>>() };
    async::awaitable_then(read_file_async(), [promise](async::awaitable_result<std::string> result)
        {
            try
            {
                promise->set_value(result());
            }
            catch (...)
            {
                promise->set_exception(std::current_exception());
            }
        });
    return promise->get_future();
}

int main()
{
    printf("%s\n", read_file_future().get().c_str());
}
```

# task<T>

This type is a coroutine return type; it allows writing a function as a coroutine (calling co_await/co_return).

task<T> supports the following return types:
* T is void
* T is a move-only type
* T is a type that does not have a default constructor
* T is a reference type

T must not throw when moved. Where the library moves a task's result inside a noexcept function (storing it from
co_return, for example), a move that throws calls std::terminate. This isn't checked at compile time, since some types
that don't throw in practice, such as std::deque in libstdc++, don't declare a noexcept move constructor.

A caller may only co_await a task<T> once, and the result of the task is moved out when returning from co_await.

Destroying a task<T>, or every copy of it, doesn't stop the task's coroutine, and doesn't cancel a coroutine already
suspended in co_await on it: that co_await holds its own reference to the task's result and resumes when the task
completes. To cancel work, pass it a std::stop_token; see Cancellation below.

If every copy of a task is destroyed before anything consumes its result, an exception thrown from the task is ignored.
(A caller can avoid this by consuming the task's result and handling the exception differently; for example by
co_awaiting the task from another coroutine and calling std::terminate when it throws.) To log or crash on such
exceptions instead, set a handler; see set_unobserved_exception_handler() below.

Internally, task<T> destroys the coroutine frame as soon as the coroutine completes; it does not wait until the task has
destructed (which would only be after executing any code that will run next). Both options here involve tradeoffs; the
alternative would avoid the need for an internal heap allocation when creating the task at the expense of keeping
(potentially large) coroutine frame memory in use longer.

A task's result is destroyed when the last copy of the task is destroyed, or, if that happens while the task's coroutine
is still finishing (after co_return, while it destroys its locals), when the coroutine completes.

By default, a coroutine awaiting a task<T> resumes inline, on whichever thread completes the task. To choose where it
resumes instead, co_await task.resume_on(scheduler), where a scheduler is any type with a post(std::coroutine_handle<>)
member function that arranges for the handle to be resumed later. It gives the same result, and throws the same
exceptions, as co_await task, but always resumes the awaiting coroutine by calling scheduler.post, even if the task has
already completed; it posts exactly once, and nothing else resumes it inline. It doesn't allocate. The awaitable keeps a
reference to the scheduler, which must outlive the co_await and any post call in progress (the resumed coroutine may
finish, and destroy the scheduler, before post returns). If post throws, resume_on calls std::terminate.

```c++
inline async::task<void> update_ui_async(ui_thread_scheduler& uiThread)
{
    std::string text{ co_await read_async().resume_on(uiThread) };
    /* runs on the UI thread, wherever read_async completed */
}
```

A coroutine suspended in co_await on a task<T> may be destroyed while it's suspended (for example, through its
coroutine_handle, by a coroutine type that owns its frame), as long as nothing completes the task at the same time.
Completing the task afterward doesn't resume the destroyed coroutine, and the task isn't consumed, so another copy of it
can still be awaited. The same holds for co_await task.resume_on(scheduler) until the task completes. It doesn't hold:
* once the coroutine has been posted to a scheduler (by resume_on, or by a task_completion_source constructed with a
  scheduler), since nothing can take a posted coroutine back; the scheduler may still destroy it instead of resuming it;
* for code that calls the task's await_suspend directly rather than using co_await; or
* when the coroutine is destroyed on one thread while the task completes on another.

While a coroutine is suspended in co_await on a task (or on task.resume_on(scheduler)), the task object it awaits may be
reassigned, moved from or destroyed: the coroutine still gets that task's result, and destroying the coroutine is still
safe as above.

Example usage:
```c++
inline async::task<void> do_async()
{
    /* do some work */
    co_await /* some awaitable object */;
    /* do some more work */
    co_return;
}
```

```c++
inline async::task<std::string> read_async()
{
    co_await /* some awaitable object */;
    co_return std::string{ "contents" };
}
```

```c++
inline async::task<std::unique_ptr<std::string>> return_move_only_async()
{
    co_return std::make_unique<std::string>("contents");
}

inline async::task<void> use_move_only_async()
{
    std::unique_ptr<std::string> text{ co_await return_move_only_async() };
    printf("%s\n", text->c_str());
}
```

```c++
inline async::task<int&> return_reference_type_async(int& a, int& b)
{
    int& larger{ a > b ? a : b };
    co_return larger;
}

inline async::task<void> use_reference_type_async()
{
    int first{ 3 };
    int second{ 6 };
    const int& larger{ co_await return_reference_type_async(first, second) };
    ++second;
    printf("%i\n", larger); // 7
}
```

```c++
inline async::task<void> fire_and_forget()
{
    /* do some work */

    co_await /* some awaitable object */;

    if (/* something bad happens*/)
    {
        throw std::runtime_error{ "fire_and_forget failed" };
    }

    co_return;
}

inline async::task<void> fire_and_forget_except_crash_on_failure()
{
    try
    {
        co_await fire_and_forget();
    }
    catch (...)
    {
        std::terminate();
    }
}

int main()
{
    {
        // uncomment one of the next lines (to ignore or crash on exception):
        //fire_and_forget();
        fire_and_forget_except_crash_on_failure();
    }

    std::this_thread::sleep_for(std::chrono::seconds{ 1 });
}
```

# task_canceled

For implementations that wish to treat cancellation as exceptional, this exception type can be thrown to indicate that
a task responded to a cancellation request rather than completing successfully.

Alternatives to exceptions include returning a sentinel value or using std::expected (C++23). For details, see
the Cancellation section below.

Example usage:
```c++
async::task<int> simulate_send_recv_async(int data, std::stop_token stopToken)
{
    // Simulate asynchronous networking calls and canceling them when stopToken is signaled.
    // (For example, a POSIX-based implementation might use APIs such as aio_write and aio_cancel.)
    async::event_signal stop{};
    std::stop_callback stopCallback{ stopToken, [&stop]() { stop.set(); } };

    if (stop.wait_for(std::chrono::seconds{ 5 }))
    {
        throw async::task_canceled{};
    }

    co_return data + 1;
}
```

# task_completion_source<T>

This type controls a task and allows it to be returned and completed separately. It is designed for producing an
awaitable type from a function that is not itself a coroutine.

The design of this type is intentionally similar to TaskCompletionSource<TResult> in .NET.

As for task<T>, T must not throw when moved: if moving the value passed to set_value or try_set_value into the task
throws, std::terminate is called.

A task_completion_source is copyable: copies share one completion (the same task, completed at most once, by whichever
copy completes it first), so a callback can capture it by value. Like shared_ptr, different copies may be used on
different threads at once. A moved-from source is empty: its set_* overloads throw std::runtime_error, its try_set_*
overloads return false, and task() calls std::terminate.

By design, completing the task (set_value, set_exception, try_set_value or try_set_exception) resumes a coroutine
awaiting it inline, on the completing thread, before the call returns; the coroutine runs until it next suspends. That
includes running under any lock the completing code holds. To resume the coroutine elsewhere, the awaiting coroutine can
co_await task.resume_on(scheduler) (see task<T> above), which then posts it however the task is completed, even when
the source was constructed with a scheduler (only resume_on's scheduler posts it then). Otherwise, the completing code
can either copy the source out while holding the lock, unlock, and then complete the copy; or construct the source
with a scheduler (task_completion_source<int> promise{ scheduler };), where a scheduler is any type with a
post(std::coroutine_handle<>) member function that arranges for the handle to be resumed later. Then set_value,
set_exception, try_set_value and try_set_exception on it and all its copies complete the task as usual, but if a
coroutine is awaiting it, they call scheduler.post with it instead of resuming it. If no coroutine is awaiting yet, they
post nothing, and a later co_await doesn't suspend. The source keeps a reference to the scheduler, which must outlive
the completion and any post call in progress. (The coroutine may run, finish, and destroy the scheduler before post
returns.) If post throws, they call std::terminate.

When the awaiting coroutine is posted, set_value and set_exception never rethrow an exception from it, and the
completionException parameter of the try_set_* overloads is left empty. A source constructed with a scheduler (and each
of its copies) always leaves completionException empty, even when try_set_value or try_set_exception returns false
because the task was already completed or the exception_ptr was empty. Otherwise, resuming the awaiting coroutine
inline throws only if its promise type rethrows from unhandled_exception (the coroutine types in this library never
do). If resuming the awaiting coroutine throws:
- set_value and set_exception rethrow the exception.
- The try_set_value and try_set_exception overloads that take a completionException parameter return false and set
  completionException to the exception. The task has still been completed, so false with a non-empty
  completionException doesn't mean the task was already completed.
- The other try_set_value and try_set_exception overloads, which are deprecated, call std::terminate.

A coroutine whose unhandled_exception exits by throwing stays suspended at its final suspend point. Its frame is freed
only if something holding its coroutine handle destroys the frame, so a coroutine type that rethrows should own its
frame (for example, destroy the frame in the destructor of the object the coroutine returns).

Clang gets this case wrong (LLVM issue 61900, seen with Clang 18 at -O2 and above): destroying the frame then destroys
again the objects that were alive at the coroutine's last suspend point. So with Clang, a coroutine that may throw out
of unhandled_exception shouldn't keep objects with destructors alive across its last suspend point before it throws.

Example usage:
```c++
async::task<int> compute_async(std::thread& callbackThread)
{
    async::task_completion_source<int> promise{};
    // Capture a copy of the task_completion_source; copies share the same completion.
    callbackThread = std::thread{ [promise]() mutable
        {
            promise.set_value(123);
        }
    };
    printf("Returning the task now; will complete it later... ");
    return promise.task();
}

int main()
{
    std::thread callbackThread{};
    printf("[completed]\nThe task returned %i\n", async::awaitable_get(compute_async(callbackThread)));
    callbackThread.join();
}
```

# to_future()

This function produces a std::future<T> for an awaitable; it downgrades a C++ 20 awaitable/coroutine to a C++ 11
std::future<T> (for use with legacy code).

This function works with any awaitable type whose return value type can be used with std::promise<T>. Note that types
without default constructors are not supported for std::promise<T>

Example usage:
```c++
inline /*<some_awaitable_type>*/ read_file_async()
{
    co_await /* some awaitable object */;
    co_return std::string{ "file contents" };
}

// Convert to legacy C++ 11 async; for example, if needed to defer refactoring the caller.
inline std::future<std::string> read_file_future()
{
    return async::to_future(read_file_async());
}

int main()
{
    std::string text{ read_file_future().get() };
    printf("%s\n", text.c_str());
}
```

# set_unobserved_exception_handler()

By default, an exception from a task that nothing awaits is dropped. This function, declared in
async/unobserved_exception_handler.h (included by async/task.h), sets a global handler for such exceptions, in the style
of std::set_terminate; it returns the previous handler, and get_unobserved_exception_handler() returns the current one.
The default handler is nullptr, which keeps the default behavior.

The handler is called with the exception:
* when the last reference to a task's result (the last copy of the task, and of its task_completion_source if any) is
  destroyed while the result holds an exception that was never retrieved (by co_await, await_resume, awaitable_get,
  awaitable_then or to_future), or, if the task's coroutine is still finishing then, when the coroutine completes; or
* when a task's coroutine throws after every copy of its task has been destroyed.

It runs on whichever thread drops the last reference or runs the coroutine, and is called at most once per exception.
It must not throw (it's noexcept); it can log, or call std::terminate. The handler is stored in an inline variable, so
on Windows each DLL or EXE that includes the header has its own handler.

Example usage:
```c++
void crash_on_unobserved_exception(std::exception_ptr) noexcept
{
    std::terminate();
}

int main()
{
    async::set_unobserved_exception_handler(crash_on_unobserved_exception);
    /* start tasks */
}
```

# Cancellation

A task can support cancellation requests using std::stop_token. Multiple options exist for communicating that a task has
been canceled, including returning a sentinel value, using std::expected and std::unexpected, or throwing an exception.

The following example code provides a harness for running a coroutine that cancels on SIGINT:

```c++
#include <atomic>
#include <csignal>
#include <iostream>
#include <stop_token>
#include <thread>
#include "async/awaitable_get.h"
#include "async/task.h"

namespace
{
    std::atomic_flag g_stop = ATOMIC_FLAG_INIT;

    void handle_interrupt(int signal) noexcept
    {
        if (signal != SIGINT)
        {
            return;
        }

        g_stop.test_and_set();
        g_stop.notify_all();
    }

    void monitor_interrupt(std::stop_source& stopSource)
    {
        g_stop.wait(false);
        stopSource.request_stop();
    }
}

// Add run_async from one of the specific cancellation options below.

int main(int argc, char* argv[])
{
    std::ignore = argc;
    std::ignore = argv;

    // stop_source for CTRL+C
    std::ignore = std::signal(SIGINT, handle_interrupt);
    std::stop_source interruptStopSource{};
    std::thread monitorInterrupt{ monitor_interrupt, std::ref(interruptStopSource) };

    try
    {
        async::awaitable_get(run_async(interruptStopSource.get_token()));

        g_stop.test_and_set();
        g_stop.notify_all();
        monitorInterrupt.join();
    }
    catch (...)
    {
        g_stop.test_and_set();
        g_stop.notify_all();
        monitorInterrupt.join();
    }
}
```

## Cancellation: Returning a Sentinel Value

A task can communicate cancellation by returning a sentinel value.

Example code (see the harness above to make a complete program):
```c++
async::task<int> simulate_send_recv_async(int data, std::stop_token stopToken)
{
    // Simulate calls to networking APIs, canceling them when stopToken is signaled.
    // (For example, a POSIX-based implementation might use APIs such as aio_write and aio_cancel.)
    async::event_signal stop{};
    std::stop_callback stopCallback{ stopToken, [&stop]() { stop.set(); } };

    if (stop.wait_for(std::chrono::seconds{ 5 }))
    {
        co_return -1;
    }

    co_return data + 1;
}

async::task<void> run_async(std::stop_token stopToken)
{
    std::cout << "simulating cancelable async network call (CTRL+C to cancel) . . .\n";
    std::cout.flush();

    int response{ co_await simulate_send_recv_async(123, stopToken) };

    if (response == -1)
    {
        std::cout << "canceled\n";
    }
    else
    {
        std::cout << "done\n";
    }

    co_return;
}
```

## Cancellation: std::expected and std::unexpected (C++23)

A task can communicate cancellation by returning std::unexpected.

Example code (see the harness above to make a complete program):
```c++
#include <expected>

enum class send_receive_error
{
    canceled
};

async::task<std::expected<int, send_receive_error>> simulate_send_recv_async(int data, std::stop_token stopToken)
{
    // Simulate asynchronous networking calls and canceling them when stopToken is signaled.
    // (For example, a POSIX-based implementation might use APIs such as aio_write and aio_cancel.)
    async::event_signal stop{};
    std::stop_callback stopCallback{ stopToken, [&stop]() { stop.set(); } };

    if (stop.wait_for(std::chrono::seconds{ 5 }))
    {
        co_return std::unexpected(send_receive_error::canceled);
    }

    co_return data + 1;
}

async::task<void> run_async(std::stop_token stopToken)
{
    std::cout << "simulating cancelable async network call (CTRL+C to cancel) . . .\n";
    std::cout.flush();

    std::expected<int, send_receive_error> result{ co_await simulate_send_recv_async(123, stopToken) };

    if (result)
    {
        std::cout << "done\n";
    }
    else
    {
        std::cout << "canceled\n";
    }

    co_return;
}
```

## Cancellation: Throwing an Exception

A task can communicate cancellation by throwing a task_canceled exception.

Example code (see the harness above to make a complete program):
```c++
#include "async/task_canceled.h"

async::task<int> simulate_send_recv_async(int data, std::stop_token stopToken)
{
    // Simulate asynchronous networking calls and canceling them when stopToken is signaled.
    // (For example, a POSIX-based implementation might use APIs such as aio_write and aio_cancel.)
    async::event_signal stop{};
    std::stop_callback stopCallback{ stopToken, [&stop]() { stop.set(); } };

    if (stop.wait_for(std::chrono::seconds{ 5 }))
    {
        throw async::task_canceled{};
    }

    co_return data + 1;
}

async::task<void> run_async(std::stop_token stopToken)
{
    std::cout << "simulating cancelable async network call (CTRL+C to cancel) . . .\n";
    std::cout.flush();

    try
    {
        std::ignore = co_await simulate_send_recv_async(123, stopToken);
        std::cout << "done\n";
    }
    catch (const async::task_canceled&)
    {
        std::cout << "canceled\n";
    }

    co_return;
}
```

## Trademarks

This project may contain trademarks or logos for projects, products, or services. Authorized use of Microsoft
trademarks or logos is subject to and must follow
[Microsoft's Trademark & Brand Guidelines](https://www.microsoft.com/en-us/legal/intellectualproperty/trademarks/usage/general).
Use of Microsoft trademarks or logos in modified versions of this project must not cause confusion or imply Microsoft sponsorship.
Any use of third-party trademarks or logos are subject to those third-party's policies.
