# Design

This document explains why cpp-async is shaped the way it is: what each key design choice is for, the evidence for
and against it, what it costs, and how it relates to C++26's `std::execution`. The plan for upcoming releases lives
in the roadmap, [#33](https://github.com/microsoft/cpp-async/issues/33); this document records the reasoning that the
roadmap follows. When a choice changes, update both.

Last reviewed: December 2026, for 1.4.0.

## What cpp-async is for

cpp-async is a small, portable, header-only library for code that already has its own threads, callbacks or event
loop. It adds what C++20 coroutines leave out: a coroutine return type (`task<T>`), a way to complete a task from
non-coroutine code (`task_completion_source<T>`), and helpers to block on, continue from or convert any awaitable.

C++26 adds `std::execution` and a lazy `std::execution::task`. cpp-async isn't trying to replace them. It offers what
the standard doesn't: an eager, copyable task, and a completion source that callback code can complete. It aims to
interoperate with the standard (every cpp-async awaitable can be awaited from a C++26 task, and later, senders will
be awaitable from cpp-async coroutines) and to line up with it where that costs users nothing.

## Key decisions

Each decision below was re-examined in December 2026 against its original purpose (from the history:
f9f85d6 "Add task&lt;T&gt;" and 97aada7 "Add task_completion_source&lt;T&gt;"), C++26, public users, and
measurements. The evidence these refer to is in the last section.

### 1. A task is a handle to a completion state that a coroutine or a completion source can complete

**Decision:** keep. `task<T>` points to a separate, type-erased state, not into a coroutine's promise, so the same
type represents a coroutine's result or a result that callback code supplies through `task_completion_source<T>`, as
.NET's `Task<T>` does.

**Why:** APIs can return `task<T>` whatever produces the result. Public users rely on this: one declares interfaces
that return `task<T>` and implements them both with coroutines and with completion sources; others build async locks
on completion sources. C++26 has no completion source; the nearest analogue, `spawn_future`, likewise keeps a started
operation's result in a heap-allocated shared state.

**Cost:** a separate allocation for the state (about 5 ns, measured), and every state transition has two kinds of
producer to reason about. A task that points into its promise (as WIL's does) can only represent a coroutine.

**Direction:** treat `task<T>` as the *future* type: a started operation's result. Coroutines, completion sources,
`lazy_task::start()` (planned) and, later, spawning any sender all produce the same `task<T>`.

### 2. `task<T>` is eager

**Decision:** keep, in 1.x and in a 2.0. Calling a coroutine that returns `task<T>` runs it immediately, up to its
first suspension, like .NET's `Task`.

**Why:** `task<T>` is the future type (decision 1), and a completion source's task is always already started.
Changing `task` to lazy would also compile cleanly and silently stop fire-and-forget calls from running. Users start
several tasks and then await each one, so they run concurrently, which relies on calling a coroutine starting it.

**Cost:** eagerness is what makes completion race with awaiting, so `task` needs a state word that both sides update
atomically. C++26's task is lazy, and so is every design measured under 20 ns per `co_await`, although laziness alone
doesn't explain the gap. A lazy task lets the consumer own the result slot before the work starts, which is how it
gets one allocation and still frees the frame at completion.

**Direction:** lazy is the C++26-shaped path for new code, as a separate type: `lazy_task<T>` (planned), which starts
only when awaited, with `start()` to get a `task<T>`.

### 3. `task<T>` is copyable; copies share one result, which may be awaited once

**Decision:** keep, in 1.x and in a 2.0.

**Why:** making `task` move-only breaks ordinary code. With its copy operations deleted, this repository's own tests
fail on 32 lines. Most are `awaitable_get(t)` on a named task, which would need `std::move`, since `awaitable_get`,
`awaitable_then` and `to_future` take the awaitable by value. Others pass a task to a helper by value, hand copies to
other threads, or capture a task in a lambda; a lambda that captures a task couldn't be stored in a `std::function`.
Copies also cost nothing measurable: a move-only version of the same task state measured within 1.6 ns of the
copyable one.

**Cost:** copies can't share the result: only one may await it, and a second `co_await` throws at run time rather
than failing to compile. Copies also need an atomic count.

**Direction:** for many awaiters, a `shared_task<T>` (planned) gives each a `const T&`. `move_only_task<T>` (planned)
is for code that wants move-only semantics. Only `lazy_task<T>` requires an rvalue to `co_await`, to match C++26.

### 4. The coroutine frame is destroyed, and freed, when the coroutine completes

**Decision:** keep, as a rule for every task type. A coroutine's parameters and locals are destroyed when it
completes, not when the last handle to its task goes, and its frame memory is freed then too.

**Why:** f9f85d6 lists it first: "This type allocates rather than keep longer-lived coroutine frames." A stored task
then doesn't keep a large frame, or the parameters' resources, alive. C++26's task also destroys its frame at
completion, before the consumer resumes ([task.promise]/3).

**Cost:** an eager task needs its result outside the frame, which is the second allocation (about 5 ns). WIL,
cppcoro and libcoro keep the frame until the handle goes and get one allocation for it.

**Direction:** planned task types follow the same rule. `lazy_task<T>` keeps its result with its awaiter, as C++26
does, so it needs only the frame's allocation. Eager types use a separate state, as `task` does, and convert to
`task<T>` without keeping their frame alive, so a `task<T>`'s parameter lifetimes don't depend on which type the
callee returned.

**Known gap:** cpp-async publishes the result before destroying the frame. A stored continuation is resumed after the
frame is destroyed, but a coroutine posted through a scheduler, a blocked `awaitable_get`, or an awaiter that finds
the task already complete can run while the producer's frame still exists.

### 5. Destroying a suspended awaiting coroutine is safe

**Decision:** keep, and close the gap (fixed in 1.4.0). If code destroys a coroutine that is
suspended in `co_await` on a task (for example, an owner of its frame, or a scheduler discarding queued work at
shutdown), completing that task later must not resume or touch the destroyed frame.

**Why:** owners of coroutine frames, and schedulers shutting down, do destroy suspended coroutines, and a
use-after-free there is hard to diagnose.

**Evidence:** through 1.3.0, this held only when the destroyed frame held the last copy of the task. If another copy
existed, or the task came from a `task_completion_source`, completing the task resumed the destroyed frame
(heap-use-after-free under AddressSanitizer).

**Design:** the awaiter that `co_await` uses on a task marks itself registered before publishing its coroutine, and
its destructor, if it's still registered, takes its coroutine back out of the task's state. The guarantee covers a
continuation still registered with the task. It can't recall a coroutine already handed to a scheduler (by
`resume_on`, or a completion source constructed with a scheduler), and it doesn't cover code that calls
`await_suspend` directly, or a destroy that races with completion.

**Cost:** while its coroutine is suspended, the awaiter holds a strong reference to the task's state, so the task can
be reassigned or destroyed meanwhile. That costs about 11 ns on the suspend path (124 to 136 ns for a `co_await` that a
completion source resumes, GCC 14 `-O2`); a `co_await` of a task that has already completed is unchanged.

**C++26:** no such guarantee; an operation state must outlive its operation. Planned operation types (`lazy_task`)
follow the sender rules instead.

### 6. Awaiting coroutines resume inline by default; the awaiting side chooses where to resume

**Decision:** keep. When a task completes, the coroutine awaiting it resumes on the completing thread, before the
completing call returns. `co_await t.resume_on(scheduler)` resumes it through a scheduler instead.

**Why:** f9f85d6: "Continuing on a different thread is treated as a separate concern." Inline resumption needs no
scheduler, has the lowest latency and works with any threading model. A public user relies on it to resume on its
Windows UI thread. In C++26, resuming on a particular scheduler is a property of the *awaiting* coroutine type,
applied as it awaits (`affine`, [task.promise]/6), so a C++26 task awaiting a cpp-async task gets its own affinity
regardless. That makes inline the right primitive for cpp-async.

**Cost:** completing a task runs the awaiter's code on the completing thread, including under any lock the completing
code holds. The README documents this and the remedies. Users who want every await to return to its own context have
had to add that themselves (one public user maintains a fork for it).

**Direction:**
- `resume_on` is the per-await choice. It always posts, even if the task has already completed, and allocates
  nothing. Its scheduler requirement (`post(std::coroutine_handle<>)`) is documented rather than a named concept, so
  nothing clashes with `std::execution::scheduler`; standard schedulers will be accepted too.
- On the producer side, a completion source constructed with a scheduler posts the awaiter instead of resuming it,
  like .NET's `RunContinuationsAsynchronously` creation option. Per-call forms (`set_value_on(value, scheduler)` and
  friends) were considered and held back: no user needs per-call scheduling, the lock problem has two documented
  answers already (copy the source, unlock, then complete it; or `resume_on` on the awaiting side), and they'd add
  precedence rules. They can be added later without breaking anything.
- Implicit affinity for every await should come, if at all, as a policy of a coroutine type (like C++26's task
  environment), not as global hooks.

### 7. Small, portable and header-only, with no runtime

**Decision:** keep small, portable and header-only, with no thread pool, timers or I/O. Composition is in scope:
`when_all` and `when_any` (planned) and async primitives such as an async mutex (planned).

**Why:** f9f85d6: "This type uses the C++ Standard Library only." Every public user brings its own threads: a Win32
message loop, Grand Central Dispatch, a game server's executors, Boost.Asio. But public users have also hand-written
fan-outs, async locks and shared mutexes on top of cpp-async, and one project that started on cpp-async moved to its
own library with `when_all` and `when_any`. `when_all` should also accept a range, since fan-outs often have a
run-time count, which C++26's variadic `when_all` can't express.

### 8. Rely only on behavior the C++ standard specifies

**Decision:** keep as a rule. Prefer a slower or larger design over one that depends on how particular compilers lay
out coroutine frames or encode handles.

**Example (1.4.0):** a design that put the task state and the coroutine frame in one allocation measured about 6 ns
faster per `co_await` than two allocations. It needed a thread-local handoff from the promise's `operator new` to its
constructor, because on MSVC `coroutine_handle::address()` isn't the allocation's address for frames with
over-aligned parameters, plus a fallback for compilers that elide the allocation. It was dropped.

**Known gap:** the task's state word holds a coroutine's `coroutine_handle::address()` value or one of several marker
addresses. The standard only says that equal non-null `address()` values refer to the same coroutine, not that the
value is an address inside the frame, so "a handle never equals a marker" holds on GCC, Clang and MSVC but isn't
specified. Planned: keep the handle in its own field and put only a "continuation registered" marker in the word, as
`resume_on` already does.

### 9. Task state ownership

**Decision (1.4.0):** two intrusive reference counts on a type-independent state, replacing `shared_ptr` and
`weak_ptr`. Task and completion-source copies own the result; the coroutine's promise owns only the memory. Copying
and destroying a task still works where `T` is incomplete, as with `shared_ptr`.

**Why:** about 2.5 times faster per `co_await` than 1.3.0 (49 ns against 120 ns, measured with a thread started), with
the same allocations and frame lifetime.

**Result timing:** if the last task copy is destroyed while the coroutine is still finishing (destroying its locals
after `co_return`), the result is destroyed when the coroutine completes rather than immediately. Every other library
measured behaves this way, and avoiding it cost a compare-and-swap in every `co_return` (37 to 60 ns in a prototype).

**Planned:** a state where only task handles are counted, and the coroutine owns the state until it publishes the
result, then coordinates with the last handle through the state word. A prototype measured about 6 ns faster on every
probe (44 ns against 50 ns), passed AddressSanitizer and ThreadSanitizer stress tests, and needed about 12% more
ownership code. It isn't in 1.4.0 because it rewrites the code that decision 5's fix changes, and it still needs
completion-source support.

### 10. Exceptions

**Decision:** errors travel as exceptions, rethrown by `co_await`. An exception from a task that nothing awaits is
dropped by default, with an opt-in global handler (1.4.0), like .NET's `UnobservedTaskException`, that can log or
terminate.

**Result types:** moving a task's result must not throw. Where the library moves a result inside a `noexcept` function
(storing it from `co_return` or `set_value`, for example), a throwing move calls `std::terminate`. 1.x doesn't check
this at compile time, which would reject types such as libstdc++'s `std::deque`, whose move constructor isn't
`noexcept` although it doesn't throw in practice.

**Direction:** C++26's `spawn` requires a sender's errors to be handled before it's started fire-and-forget, so an
unhandled error is a compile error there. A future fire-and-forget API could follow that model.

## Long-term direction

C++26 separates two kinds of object, and cpp-async's planned types follow the same split:

- **Operations** are lazy, move-only and awaited once, and their consumer owns the result: `lazy_task<T>` (planned),
  and `std::execution::task` once standard libraries ship it.
- **Futures** are started operations whose result lives in a shared state that anything can complete: `task<T>`, from
  an eager coroutine, a completion source, `lazy_task::start()` or later a spawned sender; and `shared_task<T>`
  (planned) for many awaiters. In C++26 terms, that's what `spawn_future` returns, plus the producer side the standard
  lacks.

```mermaid
flowchart LR
  L["lazy_task&lt;T&gt;<br/>lazy, move-only<br/>result with its awaiter"] -- "start()" --> T
  C["eager coroutine"] --> T
  S["task_completion_source&lt;T&gt;"] --> T
  T["task&lt;T&gt;<br/>eager, copyable<br/>shared state"] -- "share()" --> SH["shared_task&lt;T&gt;<br/>many awaiters"]
  L -. "sender, when available" .-> X["std::execution"]
  T -. "sender" .-> X
```

Rules each release should move toward:

1. Every type frees its frame when its coroutine completes (decision 4).
2. A result lives with its consumer for operations, and in a shared state for futures.
3. The awaiting side chooses where to resume; inline is the default (decision 6).
4. Copies are cheap handles; sharing a result between awaiters is explicit (decision 3).
5. Everything is awaitable, and a sender once senders are available; senders are awaitable from cpp-async coroutines.
6. Destroying a suspended awaiter of a future is safe while its continuation is still registered (decision 5).
7. Only standard-specified behavior (decision 8); no runtime (decision 7).

## Evidence

### Public users (GitHub, December 2026)

| User | Uses | Relevant to |
|---|---|---|
| [Charmy](https://github.com/yourordinarycat/Charmy) | `task`; a completion source completed from a Windows window procedure | Relies on inline resumption on its UI thread (6) |
| [Wonderlust.macos](https://github.com/ioklo/Wonderlust.macos) | Interfaces returning `task<T>`, implemented by coroutines and by completion sources completed from Grand Central Dispatch | Relies on one task type for both producers (1) |
| [dab](https://github.com/bodand/dab) | `task<std::size_t>`, `task<std::unique_ptr<...>>`, `awaitable_get` | Result types (9) |
| [fb](https://github.com/boyism80/fb) | `task` throughout a game server, on a fork of 1.1.5 ([boyism80/cpp-async](https://github.com/boyism80/cpp-async)); run-time fan-outs; fire-and-forget through `awaitable_then`; async lock and shared mutex built on completion sources | Eager invocation (2); `when_all` over ranges and async primitives (7); its fork adds awaiter-side context propagation (6) |

Every user awaits named tasks or moves them; none was found copying a task to await it twice. Every user of
`task_completion_source` wrapped it in a `shared_ptr` before it became copyable in 1.4.0.

### C++26 `std::execution` (working draft)

- `std::execution::task<T, Environment>` is lazy, move-only and a sender; `co_await` takes it as an rvalue.
- Its result lives in the operation state, which the consumer owns, and its frame is destroyed before the consumer
  resumes ([task.promise]/3).
- Awaiting a sender from a task wraps it in `affine` unless the task's scheduler is the inline scheduler, so the
  coroutine returns to the scheduler it started on ([task.promise]/6).
- `spawn` starts a sender fire-and-forget in an async scope; its receiver accepts only value and stopped completions
  ([exec.spawn]/4). `spawn_future` returns a started operation's result as a sender, from a shared state.
- There's no completion source, no eager copyable task, no `when_any`, and no `when_all` over a range.

### Measurements

`co_await` of a callee that completes synchronously, GCC 14 `-O2`, Xeon Platinum 8573C, best of 7 runs. Each process
starts and joins a thread first: libstdc++'s `shared_ptr` skips atomic instructions in a process that has never
started one, which flatters single-threaded measurements of 1.3.0 and earlier.

| Design | ns | Allocations | Kind |
|---|---|---|---|
| cpp-async 1.3.0 | 120 | 2 | eager, copyable |
| cpp-async 1.4.0 | 49 | 2 | eager, copyable |
| Prototype: only handles counted (9), copyable | 44 | 2 | eager, copyable |
| Same prototype, move-only | 44 | 2 | eager, move-only |
| Prototype: state and frame in one allocation (8) | 44 | 1 | eager, copyable |
| WIL `wil::task` | 31 | 1 | eager, move-only |
| cppcoro `task` | 28 | 1 | lazy, move-only |
| libcoro `coro::task` | 16 | 1 | lazy, move-only |
| C++26 `std::execution::task` (Beman reference implementation), inline scheduler | 18 | 1 | lazy, move-only |
| Same, default scheduler affinity | 205 | 1 | lazy, move-only, affine |
| stdexec `exec::task`, default scheduler affinity | 4,700 | 1 | lazy, move-only, affine |

Only the allocation count was varied in isolation (about 5 ns). The other rows compare whole designs from different
code bases, so they don't attribute cost to laziness or copyability on their own.
