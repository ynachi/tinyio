# Reading the tinyio core: fibers, the event loop and its invariants

Status: LIVING DOCUMENT. Started 2026-10-24, after the fiber-core review and
the kio-style shutdown fix (quiesce = nothing ready, nothing in flight;
parked fibers at quiesce abort).

Code references name functions, not line numbers: `runtime.cc` moves fast.

## The mental model

One OS thread owns one io_uring ring and many fibers. A fiber is a stack
plus a saved stack pointer. It runs until it submits an I/O operation, then
switches back to the scheduler. The scheduler reaps completions, marks fibers
ready and switches back into them. Everything else is bookkeeping around
that cycle.

The core is about 1,480 lines of implementation, split by concern into four
files, plus the headers they lean on:

| File | Lines | What lives there |
|------|-------|------------------|
| `runtime/runtime.cc` | 419 | construction, activation, the run loop, shutdown |
| `runtime/scheduler.cc` | 224 | fibers: spawn, resume, suspend, destroy, yield |
| `runtime/event_loop.cc` | 405 | the tick, submit/wait, reap, timers, the eventfd wakeup |
| `runtime/io_ops.cc` | 432 | the thin `Read`/`Write`/`Open`/`Accept`/… wrappers |

The class is still one `IO`: these are translation units, not layers, and a
single operation crosses several of them.

The four sit in `src/tinyio/runtime/`, next to `runtime.hpp` (the class
itself), `fiber_sync.hpp` (the sync primitives) and `buffer_pool.{hpp,cc}`.
The socket layer is in `src/tinyio/net/`; the mechanism — the context switch,
stacks, fibers, queues, the timer wheel — is in `src/tinyio/detail/`.

## Reading order

Follow one I/O call from top to bottom, one layer at a time. Check each layer
against the invariants below before moving on.

File names below are relative to `src/tinyio/`.

### 1. The context switch

`detail/context.hpp`, `detail/context.cc` (~281 lines).

- Draw the stack `Make()` builds, byte by byte, and check it against what
  `TinyioSwitchContext` pops (`InitialFrame`: 64 bytes on x86_64, 176 on
  aarch64).
- Step through the first switch into a new fiber in gdb with `si` and
  `info registers`: switch → `ret` → `TinyioContextTrampoline` →
  `IO::FiberEntry`. Once you have watched that, nothing in the fiber layer is
  mysterious.

### 2. The data structures

`detail/fiber.hpp`, `detail/stack.{hpp,cc}`.

- `Operation` is embedded in the 64-byte-aligned `Fiber`, and the `Fiber*`
  itself is passed directly as the `user_data` the kernel hands back. That
  only works because of invariant 1.
- Fiber stacks come from `StackArena`: large `MAP_NORESERVE | MADV_NOHUGEPAGE`
  slabs (one VMA per slab), with hardware `SIGSEGV` guard pages installed
  lazily in 128-slot batches via `process_madvise(-10001, ..., MADV_GUARD_INSTALL)`
  (Linux 6.18+, zero VMA splitting). The `Fiber` control block is
  placement-new'd directly above `stack.high` inside the same slot, on top of
  the requested usable stack. Returned slots receive `MADV_FREE`, and extra
  empty slabs are unmapped (keeping at most one warm empty slab).

### 3. A fiber's lifecycle

`scheduler.cc`: `Spawn` / `SpawnWithStack` → `AllocateFiber` → `EnqueueFiber`
→ `ResumeFiber` → `FiberEntry` → `SuspendFiber` → `FinishCurrentFiber` →
`DestroyFiber` → `ReleaseOrRecycleFiber`.

- Track `state` and `live_fibers_` through each step. `ready` means exactly
  "in the ready queue".
- `ReleaseOrRecycleFiber` keeps default-sized finished fibers (with their
  stacks) in `idle_fibers_` for reuse, up to `IoOptions::max_idle_fibers`
  (still in `all_fibers_`); excess or custom-sized fibers are destroyed and
  their slot returned to their owning `StackArena`.

### 4. One I/O call (the heart)

- `IO::Syscall()` (`runtime.hpp`): get an SQE, `user_data = current_fiber_`,
  mark the fiber `waiting`, `++inflight_ops_`, suspend.
- `IO::DrainCompletions()` (`event_loop.cc`): CQE → cast `user_data` directly
  to `Fiber*` → `fiber->operation.cqe_res = cqe->res` → `PushReady(fiber)`.
- Back in `Syscall()` after `SuspendFiber` returns: map `cqe_res` to a
  `Result`.
- The buffers, iovecs, paths and addresses handed to the kernel live on the
  suspended fiber's stack. Stackful fibers keep the I/O API this simple.

### 5. The event loop

`IO::Tick()`, `IO::SubmitOrWait()` (`event_loop.cc`),
`IO::DriveToQuiescence()` (`runtime.cc`).

- One ordering: resume, then submit/wait, then reap. Decide exactly when
  the loop may block in the kernel.
- The quiesce check in `Tick()` is the most subtle line in the file. Be able
  to explain it from memory (invariant 9).

### 6. Cross-thread posting

`IO::Post()`, `detail/mpsc_queue.hpp`, `IO::EnqueuePost()`, `IO::Wake()`,
`IO::ArmWakeRead()`, `IO::DrainRemote()` (the last four in `event_loop.cc`).

- The only code another thread ever touches.
- Coordinated lock-free through `post_state_` (`k_post_closed_bit`,
  `k_sleeping_bit`, and pending count). `EnqueuePost()` raises the count and
  takes the sleeping bit in one CAS, wakes the loop via `wake_fd_` (whose
  read is tagged `k_wakeup_sentinel`) if the bit was set, and only then
  publishes the task, so the publishing store is the last thing it touches.
- Shutdown: `Run()` sets `k_post_closed_bit` and keeps ticking until the
  pending count reaches zero, so a `Post()` already past its CAS lands before
  `Run()` returns. `~IO()` does **not** wait: it closes the queue, discards
  what is left and resets the count. No `Post()` may start once `~IO()` has
  begun, and with `RunUntilDone()` (which never closes the queue) every
  `Post()` must return before `~IO()` begins.

### 7. Timeouts

`IO::Timeout()` / `IO::Deadline()` → `Timed` (`runtime.hpp`), `IO::Syscall()`'s
`deadline_ns` argument, `detail/timer_wheel.hpp`, `IO::ProcessExpiredTimers()`
(`event_loop.cc`).

- Arming/disarming a timeout is an O(1) intrusive list operation on the 1 ms
  4-level × 64-slot `TimerWheel`: no SQE, no heap allocation, no kernel timer.
  The kernel is only involved when one fires: a fire-and-forget `ASYNC_CANCEL`
  (`IOSQE_CQE_SKIP_SUCCESS`, untracked in `inflight_ops_`) matching `Fiber*`,
  whose `-ECANCELED` becomes `ETIMEDOUT` through `Operation::timed_out`.
- `Timed` is a copyable `{IO*, deadline_ns}` handle so multi-step flows share
  one cumulative deadline; disk-only ops (`ReadFixed`, `WriteFixed`, `Fsync`)
  are omitted from `Timed`.
- The loop's sleep is bounded by `TimerWheel::NsUntilNext()`.
- Note why the cancel is submitted immediately (invariant 7).

### 8. Sync primitives

`runtime/fiber_sync.hpp`: `Baton`, `Latch`, `Semaphore`, `Mutex`, `TaskGroup`.

- Built on `detail::SchedulerAccess` (`ParkOn()`, `ParkRunning()`, `Unpark()`)
  with intrusive stack-allocated `WaitNode`s (zero heap allocation on
  contention).
- `Mutex::Unlock` and `Semaphore::Release` hand ownership straight to the
  woken fiber (`held_` stays true), and `IO::Unpark()` asserts the target is
  not parked on in-flight kernel I/O (`WaitKind::io`).

### 9. Shutdown

`IO::Run()`, `IO::CancelAndDrain()`, `IO::~IO()`, `IO::AbortIfParkedFibers()`
(all in `runtime.cc`).

- Read this last: it is where every invariant is tested at once.
- `Run()` sets `stopping_`, cancels every in-flight fiber op, then drives
  `Tick()` until quiesced.

Peripheral, after you own the core: the fixed buffer pool.

## Invariants

Each one names where it is enforced and what breaks without it.

1. **A fiber has at most one operation in flight.**
   `Syscall()` asserts `state == running`, and the fiber stays
   `waiting` until its CQE arrives. Without it, a second op would overwrite
   the embedded `Operation`, and a CQE would land in the wrong op.

2. **A `Fiber` (and its embedded `Operation`) outlives every kernel reference to it.**
   `user_data` is `Fiber*` (`current_fiber_`), and the op's buffers live on the
   fiber's stack. `DestroyFiber` only runs on `done` fibers, and `~IO` runs
   `CancelAndDrain()` before `io_uring_queue_exit()`. Without it, the kernel
   writes into freed or recycled memory.

3. **`inflight_ops_` counts I/O submissions that still owe a terminal CQE.**
   Incremented once per submission in `Syscall()`; decremented once on its CQE
   in `DrainCompletions()`. The eventfd read and fire-and-forget cancel SQEs
   (which set `IOSQE_CQE_SKIP_SUCCESS` and `k_fiber_cancel_sentinel`) are
   deliberately not counted. Without it, the loop quiesces with work
   outstanding, or never quiesces.

4. **`user_data` has three meanings.**
   `k_wakeup_sentinel`: the eventfd read. `k_fiber_cancel_sentinel`: a
   fire-and-forget cancel SQE (or NOP filler). Anything else: the `Fiber*` whose
   embedded `Operation` is in flight.

5. **A fiber is in the ready queue at most once, and never once done.**
   `PushReady()` skips a fiber already `ready` (ready means queued) and
   asserts it is not `done`; `DestroyFiber()` asserts. Without it, a fiber is resumed twice or after
   its stack is recycled.

6. **Only the owner thread touches the ring, fibers and queues**, except
   `Post()` (`EnqueuePost()`) and `Wake()`.
   `IORING_SETUP_SINGLE_ISSUER`; the ring is created `R_DISABLED` and enabled
   in `Activate()` on the thread that calls `Run()`, which also resets
   `owner_tid_`. `Syscall()` CHECK-fails off-thread or outside a fiber
   (`CheckCanSubmit()`): both are programming errors, so they abort rather
   than return an error a caller could ignore.

7. **A cancel is submitted before its target `Fiber*` can be reused.**
   `ProcessExpiredTimers()` and `CancelAndDrain()` call `SubmitSqes()`
   right after preparing cancels. Cancels match by `user_data` (`Fiber*`),
   so a cancel left in the SQ could match the fiber's next op.

8. **The loop blocks in the kernel only when something can still wake it**:
   a CQE, the eventfd, or the nearest timer deadline. `SubmitOrWait()` enters
   `io_uring_submit_and_wait_timeout()` only when nothing is runnable and
   no remote posts are pending, bounded by `TimerWheel::NsUntilNext()`.

9. **Quiesced means nothing ready, nothing in flight, nothing posted.**
   Live fibers do not count: a fiber parked on a sync primitive waits for no
   completion either. `Tick()` returns instead of sleeping when quiesced in
   drain mode; `RunUntilDone()` and `CancelAndDrain()` stop there. (Counting
   live fibers here was the shutdown hang.)

10. **The runtime never wakes a sync-parked fiber; only its primitive does.**
    `SchedulerAccess::ParkOn()` / `ParkRunning()` park without a cancellation
    path, and neither does `AcquireFixedBuffer()`: the runtime never closes its
    buffer pools. A fiber still live at quiesce is a deadlock, and
    `AbortIfParkedFibers()` aborts. (Force-waking at shutdown leaked mutex
    ownership and woke parents before children.)

11. **During a drain, `inflight_ops_` only goes down.**
    `stopping_` is set before `CancelAndDrain()`; `Syscall()` and `Yield()`
    then fail fast with ECANCELED without submitting. That makes the drain
    terminate. A fiber that ignores ECANCELED and retries forever spins in
    phase 1; nothing can save it.

## Predict, then run

Write down the outcome first, then run it in the container. A wrong
prediction marks the part you don't own yet. Turn each one into a test.

- A fiber calls `Yield()` in a loop and ignores the error. What happens at
  shutdown?
- Two fibers each `Read` the same socket with a 1 s timeout; data arrives at
  0.99 s. Who gets what?
- The listening fd is closed while a fiber is parked in `Accept()`.
- `Post()` is called from 8 threads while the owner is blocked in
  `submit_and_wait`.
- Remove the immediate `SubmitSqes()` from `ProcessExpiredTimers()`.
  Write the test that catches it.
- Set `guard_size` to 0 and recurse deeply inside a fiber.

## Habits

- Tests are the specification. Read `shutdown_cancellation_test.cc` and
  `fiber_sync_test.cc` next to the code, and add a test for every question
  you answer.
- Write a short design note for each of: the event loop, one I/O op's
  lifecycle, shutdown. kio's `design-notes/shutdown.md` is the template. If
  you can write them without looking at the code, you own it.

## Open findings from the review

1. **Fiber VMA count at scale (Resolved)**: replaced per-stack `mmap`/`mprotect`
   with `StackArena` (`MAP_NORESERVE | MADV_NOHUGEPAGE` slabs + batched
   `process_madvise(..., MADV_GUARD_INSTALL)` on Linux 6.18+), keeping one VMA
   per slab instead of two per fiber.
2. **Idle stack RSS (Resolved)**: returned slots in `StackArena` receive
   `MADV_FREE`, excess empty slabs are unmapped (at most one warm empty slab is
   kept), and `Fiber` control blocks live embedded above `stack.high`.
3. **Deterministic Simulation Testing**: a draft proposal for event-loop
   interception (virtual time, staged CQE min-heap over real `io_uring`,
   chaos ready-queue scheduling, and power-cut / torn-write crash simulation
   on real files) exists alongside the tree; it is not implemented.
