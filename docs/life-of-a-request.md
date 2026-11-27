# The life of a request

Status: verified against `bc88f4d`. Code references name functions and
files, not line numbers, as in `core-reading-guide.md`. If a name here no
longer matches the code, the code has moved and this page is stale.

This page follows one call, `io.Read(client, buf)`, from the moment a fiber
makes it to the moment the fiber has its `Result` back. Nothing is skipped:
every function the request passes through is named, in the order it runs.
When you are done you should be able to answer, for any instant, "where is
my request right now, and who holds it?"

File names are relative to `src/tinyio/`.

## The call we follow

`handle_client` in `examples/tinyio/01_hello_echo.cc`:

```cpp
Result<void> handle_client(IO& io, UniqueFd client) {
    std::byte buf[4096];
    while (true) {
        TRY_LOG_ERR(n, io.Read(client, buf), "failed to read from client");
        if (n == 0) {
            break;
        }
        // ... write it back ...
    }
    ...
}
```

`handle_client` runs inside a fiber: `server_loop` spawned it with
`io.Spawn(...)` after an `Accept`. Two facts carry the whole design, so keep
them in mind:

- `buf` is a local array. It lives on **the fiber's own stack**, not on the
  heap.
- The call looks blocking. It is: for this fiber. The OS thread keeps
  running other fibers while this one waits.

## The whole trip at a glance

```
 fiber (handle_client)        scheduler (IO::Tick)               kernel (io_uring)
 ─────────────────────        ────────────────────               ─────────────────
 io.Read(client, buf)
  IO::Read
   IO::Syscall
    GetSqe, prep read
    user_data = &op
    ++inflight_ops_
    SuspendFiber ──switch──▶  ResumeFiber returns
                              (phase 1: other ready fibers run)
                              phase 2: SubmitOrWait
                                io_uring_enter ─────────────────▶ READ queued on socket
                                (sleeps if nothing runnable)        ... data arrives ...
                                                         ◀───────── CQE {user_data=&op, res=n}
                              phase 3: DrainCompletions
                                op->cqe_res = n
                                PushReady(fiber)
                              ── next tick, phase 1 ──
                              ResumeFiber ──switch──┐
    SuspendFiber returns ◀────────────────────────┘
   cqe_res → Result<uint32_t>
  return n
```

Two context switches, one SQE, one CQE. The rest of this page goes through
the diagram one box at a time.

## 1. `IO::Read`: build the request (`runtime/io_ops.cc`)

`IO::Read` is a thin wrapper and stays one:

1. It rejects an `offset < -1` with `EINVAL`. `-1` (the default) means "the
   file's current position"; for a socket it is ignored.
2. It clamps the length to `k_max_rw_len` (`0x7ffff000`, the largest length
   io_uring accepts in one read). A bigger span would wrap through the
   SQE's unsigned length field; clamped, the caller gets a short read
   instead of a wrong one.
3. It calls `Syscall("read", prep, timeout)`. `prep` is a lambda that runs
   `io_uring_prep_read(sqe, fd.Get(), buf.data(), len, offset)`.

The lambda captures `fd`, `buf`, `len` and `offset` by reference. That is
safe because the lambda runs inside `Syscall`, before the fiber suspends,
and the referenced objects are on the fiber's stack, which is frozen (not
freed) while the fiber waits.

Every other operation (`Write`, `Accept`, `Connect`, `Poll`, `Fsync`, …) has
the same shape: validate, then `Syscall` with a different `io_uring_prep_*`.
Learn one and you know them all.

## 2. `IO::Syscall`: hand it to the ring (`runtime/runtime.hpp`)

`Syscall` is the one function every I/O call goes through. It is a template
in the header, so the prep lambda inlines.

1. **`CheckCanSubmit`.** Aborts if called from a thread that does not own
   this `IO`, or outside a fiber. Both are programming errors, so they
   abort instead of returning an error you could ignore. (The SQ ring is
   plain shared memory: a foreign thread would corrupt it before
   `SINGLE_ISSUER` could object.)
2. **`stopping_`?** If the runtime is shutting down, fail now with
   `ECANCELED` and submit nothing. This is what makes the shutdown drain
   terminate (invariant 11).
3. **`GetSqe`** (`runtime/event_loop.cc`). Takes a free submission queue
   entry. If the SQ is full, it first submits what is queued
   (`SubmitSqes(false)`) to free slots, then tries again; if that still
   fails, the call returns `ENOSPC`.
4. **Reset the `Operation`.** The request's state is not allocated: it is
   `current_fiber_->operation`, a struct embedded in the `Fiber`
   (`detail/fiber.hpp`). It holds the fiber pointer, the kernel's result
   (`cqe_res`), a deadline and a `timed_out` flag. `Syscall` resets it and
   points `op.fiber` back at the running fiber.
5. **Prepare the SQE.** It runs the prep lambda from step 1, then
   `io_uring_sqe_set_data64(sqe, &op)`. The address of the embedded
   `Operation` *is* the request's identity: the kernel hands it back
   untouched in the completion.
6. **Arm the timeout, if any.** With a non-zero `timeout`,
   `timer_wheel_.Arm(fiber, now + timeout)`. That is a vector push into a
   wheel slot: no SQE, no kernel timer. The read in our example has no
   timeout; see "When the timeout fires" below.
7. **Mark the fiber.** `state = waiting`, `wait_kind = io`, and
   `++inflight_ops_`. That counter means "submissions that still owe a
   CQE"; shutdown relies on it being exact (invariant 3).
8. **`SuspendFiber(current_fiber_)`.** The fiber stops here, in the middle
   of `Syscall`, with the request ready in the SQ.

The SQE is now *prepared* but not *submitted*: it sits in the ring's
shared-memory submission queue and the kernel has not seen it yet. That
happens in a moment, batched with every other fiber's requests.

## 3. The context switch (`runtime/scheduler.cc`, `detail/context.cc`)

`SuspendFiber` calls `detail::context::Switch(fiber->context,
scheduler_context_)`, wrapped in sanitizer hooks (`ToolsBeforeSwitch` /
`ToolsAfterSwitch`, no-ops in a normal build). `Switch` is one call to
`TinyioSwitchContext(&from.sp, to.sp)`, a couple of dozen instructions of assembly in
`detail/context.cc`. On x86-64 it:

1. pushes the callee-saved registers (`rbp`, `rbx`, `r12`–`r15`) plus the
   MXCSR and the x87 control word onto the **fiber's** stack;
2. stores `rsp` into `fiber->context.sp`;
3. loads the scheduler's saved `rsp`;
4. pops the scheduler's registers;
5. `ret`s, which lands right after the `Switch` call in `ResumeFiber`, the
   scheduler's side of the previous switch.

Only callee-saved registers are saved because the switch is an ordinary
function call: the compiler already assumes a call clobbers everything else.
aarch64 is the same idea with `x19`–`x30`, `d8`–`d15` and FPCR in a 176-byte
frame.

A suspended fiber is therefore nothing but a stack pointer. Everything else
(the registers, the return address, `handle_client`'s locals, `buf`, the
lambda `Read` built) is frozen on its stack.

`ResumeFiber` continues: `current_fiber_ = nullptr`, and control returns to
`IO::ResumeReadyFibers`, which moves on to the next ready fiber.

### The first switch into a fiber

The first time a fiber runs, there is no earlier `Switch` to return into.
`IO::EnqueueFiber` (called by `Spawn`) uses `detail::context::Make` to build
a fake frame at the top of the new stack (`InitialFrame`, 64 bytes on
x86-64), laid out exactly as if the fiber had already switched away once.
The entry function and its argument sit in two callee-saved slots (`r13` and
`r12`), and the return address is `TinyioContextTrampoline`.

The first `Switch` into the fiber pops that frame and `ret`s into the
trampoline, which calls `IO::FiberEntry<Task>(fiber)`. `FiberEntry` calls
`EnterFiber` (finish the sanitizer switch), runs the task (the lambda
`server_loop` passed to `Spawn`, which calls `handle_client`), then
`FinishCurrentFiber`, which switches away for the last time. The callable
itself was constructed in place at the top of the fiber's stack by `Spawn`,
so spawning allocates nothing either once a stack is recycled from
`idle_fibers_`.

## 4. The event loop: one tick (`runtime/event_loop.cc`)

The scheduler is `IO::Tick`, called in a loop by `Run` (or by
`DriveToQuiescence` for `RunUntilDone` and shutdown). One tick has three
phases, always in this order: **resume, then submit/wait, then reap.**

### Phase 1: resume

`DrainRemote` first turns tasks posted from other threads into fibers (see
"Cross-thread posting"). Then `ResumeReadyFibers` pops up to
`batch_max_size` (128) fibers from `ready_queue_` and resumes each one in
turn.

**This is where our request was born.** Section 2 ran *inside* phase 1: the
scheduler resumed `handle_client`'s fiber, the fiber called `Read`, prepared
its SQE and switched back. Then the scheduler resumed the next ready fiber,
which may have prepared its own SQE, and so on. After phase 1, the SQ holds
one entry per fiber that asked for I/O.

A fiber that finished during phase 1 (`state == done`) is handed to
`DestroyFiber`, which keeps its stack in `idle_fibers_` for the next
`Spawn` (up to `max_idle_fibers`).

### Quiesce check

If the loop is draining (`drain_to_completion_`) and nothing is ready, in
flight or posted, `Tick` returns instead of sleeping: a sleep now would wait
for a completion that can never arrive (invariant 9). In normal `Run`, this
check is off.

### Phase 2: submit, and maybe wait

`SubmitOrWait` decides whether the thread may sleep:

- **Something is runnable** (a CQE is already waiting, a fiber is ready, or
  a post is pending): submit without waiting. With `DEFER_TASKRUN` (on by
  default) it uses `io_uring_submit_and_get_events`, so the same syscall
  also runs the kernel work that produces completions; otherwise plain
  `io_uring_submit`. Both go through `SubmitSqes`, which retries `EINTR` and
  reaps once (`ReapOverflow`) on `EBUSY`/`EAGAIN`.
- **Nothing is runnable:** `io_uring_submit_and_wait_timeout(&ring_, &cqe,
  1, tsp, nullptr)`. One syscall submits every prepared SQE *and* sleeps
  until at least one completion arrives. The sleep is bounded by
  `TimerWheel::NsUntilNext` when a timeout is armed, passed as a syscall
  argument. There is no timeout SQE anywhere. With nothing armed, `tsp` is
  null and the thread sleeps until a CQE or the eventfd wakes it.

Either way, the kernel sees our read for the first time here. For a socket
with no data yet, the kernel parks the request internally (it arms a poll
and retries the read when data arrives). That costs the fiber nothing: it
has been suspended since section 2.

### Phase 3: reap

`DrainCompletions` walks every CQE in the ring with `io_uring_for_each_cqe`.
The CQE's `user_data` has exactly three meanings (invariant 4):

| `user_data` | Meaning | What happens |
|---|---|---|
| `k_wakeup_sentinel` | The eventfd read used by `Wake()` | Note that it must be re-armed; not counted in `inflight_ops_` |
| `k_fiber_cancel_sentinel` | A cancel SQE's own completion | `--inflight_ops_`, nothing else |
| anything else | An `Operation*`: **our request** | see below |

For our read, `DrainCompletions`:

1. `--inflight_ops_`;
2. casts `user_data` back to `Operation*` (it is `&fiber->operation`);
3. copies `cqe->res` into `op->cqe_res` (byte count, `0` for EOF, or a
   negative errno);
4. calls `timer_wheel_.Disarm(op->fiber)` (O(1), a no-op when no timeout
   was armed);
5. calls `PushReady(op->fiber)`: `state = ready`, pushed on `ready_queue_`.

It does **not** resume the fiber. Reaping only marks fibers ready; the next
tick's phase 1 resumes them, so one batch of completions is resumed together.
After the loop, one `io_uring_cq_advance` releases all the CQEs at once, and
the eventfd read is re-armed if it fired. (It is re-armed after the advance
on purpose: no new SQE is prepared while the CQ is being walked.)

Finally `ProcessExpiredTimers` cancels any timed op whose deadline has
passed. It runs after the reap on purpose: an op that completed in this
batch is already disarmed, so the wheel never cancels an op whose result the
fiber is about to read.

## 5. Back in the fiber

Next tick, phase 1: `ResumeReadyFibers` pops our fiber and calls
`ResumeFiber`. `TinyioSwitchContext` saves the scheduler, loads the fiber's
stack pointer, pops its registers and `ret`s, which lands right after the
`Switch` call in `SuspendFiber`, inside `Syscall`, in the middle of
`handle_client`'s `Read`. From the fiber's point of view, the call simply
returned.

`Syscall` turns `op.cqe_res` into a `Result`:

- `cqe_res < 0`: an error. `-ECANCELED` with `op.timed_out` set becomes
  `ETIMEDOUT`; anything else is `-cqe_res` as is.
- otherwise: `static_cast<uint32_t>(cqe_res)`, the byte count.

`TRY_LOG_ERR` unwraps it into `n`, and `handle_client` carries on with data
the kernel wrote straight into `buf` on the fiber's stack.

## What a request costs

```
┌───────────────────────────────────────────────────────────────────────────┐
│  One Read() on the common path (no timeout, warm runtime)                 │
│                                                                           │
│  heap allocations   0  state is the Operation embedded in the Fiber;      │
│                        buf, the prep lambda and the call frames are on    │
│                        the fiber's stack; the ready queue only grows      │
│                        when full                                          │
│  SQEs               1                                                     │
│  CQEs               1                                                     │
│  context switches   2  fiber → scheduler at SuspendFiber,                 │
│                        scheduler → fiber at ResumeFiber;                  │
│                        each is a couple of dozen instructions, no syscall │
│  syscalls          ~0  one io_uring_enter per TICK, shared by every       │
│                        request prepared in that tick's phase 1            │
│                        (extra ones only when the SQ is full)              │
│                                                                           │
│  With a timeout, add one vector push to arm and an O(1) swap-and-pop to   │
│  disarm. The wheel slot's vector may allocate the first time it grows.    │
└───────────────────────────────────────────────────────────────────────────┘
```

## Side paths

### When the timeout fires

Say `handle_client` had called `io.Read(client, buf, -1, 5s)`. `Syscall`
armed the fiber in `timer_wheel_` (`detail/timer_wheel.hpp`: 512 slots of
64 ms each, so about 32.7 s before a deadline wraps around the wheel;
deadlines are honoured with up to 64 ms of slack).

While the request is pending, `SubmitOrWait` sleeps no longer than
`NsUntilNext`. Once the deadline has passed, `ProcessExpiredTimers` (end of
phase 3) gets the fiber from `TimerWheel::Expire` and:

1. sets `fiber->operation.timed_out = true`;
2. prepares an `IORING_OP_ASYNC_CANCEL` aimed at `&fiber->operation`, tagged
   `k_fiber_cancel_sentinel`, and `++inflight_ops_`;
3. calls `SubmitSqes(false)` **immediately**, not at the next tick.

Step 3 is invariant 7: cancels match by `user_data`, and the `Operation`'s
address is reused by the fiber's next request. A cancel left waiting in the
SQ could hit that next request instead.

Two CQEs follow: the cancel's own (sentinel, just a decrement) and the
read's, with `-ECANCELED`, which `Syscall` reports as `ETIMEDOUT`. If the
read finished just before the cancel reached it, the read's CQE carries real
data and the cancel fails harmlessly (`-ENOENT`, or `-EALREADY` if the read was
already running). `Syscall` maps to
`ETIMEDOUT` only when `cqe_res == -ECANCELED`, so the data wins.

### Shutdown with the read still pending

`Run(st)` loops `Tick` until `st.stop_requested()`. Its `std::stop_callback`
calls `Wake()`, so a loop asleep in `SubmitOrWait` wakes up to notice. Then
`Run` closes the post queue, sets `stopping_`, and calls `CancelAndDrain`
(`runtime/runtime.cc`):

1. **One** SQE cancels everything: `io_uring_prep_cancel64(sqe, 0,
   IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY)`, submitted at once.
2. `DriveToQuiescence` ticks until nothing is ready, in flight or posted.
   Our read completes with `-ECANCELED`, `handle_client` gets an error, and
   `TRY_LOG_ERR` returns. Any further I/O it tries fails at once in
   `Syscall`'s `stopping_` check, so `inflight_ops_` only goes down.
3. `AbortIfParkedFibers` aborts, naming the primitive, if a fiber is still
   parked on a `Mutex`, `Latch` or similar: nothing could ever wake it.

`~IO` runs the same drain before `io_uring_queue_exit`, so the kernel never
holds an `Operation*` into a freed fiber (invariant 2).

### Cross-thread posting

The only code another thread may run is `Post` and the `Wake` it calls:

1. `EnqueuePost` bumps `post_state_` with a CAS (bit 63 means "closed"),
   pushes the callable onto the lock-free `MpscQueue`, then calls `Wake()`.
2. `Wake()` writes 1 to `wake_fd_`, an eventfd, under `wake_mutex_` so the
   write cannot race the destructor's `close`.
3. On the owner thread, an `IORING_OP_READ` on that eventfd is always
   armed (`ArmWakeRead`, first in `Activate`). Its CQE wakes a sleeping
   `SubmitOrWait`; `DrainCompletions` sees `k_wakeup_sentinel` and re-arms
   it.
4. Next tick, `DrainRemote` dequeues up to `batch_max_size` posted
   callables and `Spawn`s each as a fiber. From then on, it is an ordinary
   fiber and every I/O call it makes follows this page.

## The invariants this trip relies on

All of them are listed, with where each is enforced, in
`core-reading-guide.md`. The ones a single `Read` touches:

- **1.** One operation in flight per fiber: why a single embedded
  `Operation` is enough.
- **2.** The `Operation` and `buf` outlive every kernel reference: the
  fiber's stack is frozen, never freed, while `state == waiting`.
- **3.** `inflight_ops_` is exact: incremented in `Syscall`, decremented in
  `DrainCompletions`.
- **4.** `user_data` has three meanings: the table in phase 3.
- **5.** A fiber is in the ready queue at most once: `PushReady` skips a
  fiber that is already `ready`.
- **7.** A timeout's cancel is submitted before its `Operation` is reused.
- **8.** The loop sleeps only when something can wake it: a CQE, the
  eventfd, or the next timer deadline.

## Try it

- Put a breakpoint on `IO::DrainCompletions`, run the echo example, send a
  line with `nc`, and print `*reinterpret_cast<tinyio::detail::fiber::Operation*>(data)`.
  Then `p op->fiber->state` before and after `PushReady`.
- Break in `IO::SuspendFiber` and `si` through `TinyioSwitchContext`.
  Watch `rsp` jump from the fiber's stack (`fiber->stack.low` …
  `fiber->stack.high`) to the scheduler's.
- `strace -f -e io_uring_enter` the echo server under load: count
  `io_uring_enter` calls against requests served. That ratio is the
  "syscalls ≈ 0 per request" line in the box above.

## Note on `core-reading-guide.md`

Invariant 8 in that guide says `SubmitOrWait(false)`. As of `bc88f4d`,
`IO::SubmitOrWait` takes no argument: it decides internally whether to
sleep. The flag that exists is on `SubmitSqes(bool get_events)`.
