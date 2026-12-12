# Scheduling safety

rum preempts user threads on one CPU. Each dispatch gets five PIT ticks,
nominally 50 ms at 100 Hz. Kernel execution remains cooperative: a tick during
a syscall or kernel worker records pending work and resumes that kernel code.
Only an outer return to userspace or an explicit safe scheduling point can
select another task.

## Resource owners

One process record supports an initial thread and up to three workers. Each
thread has its own execution record. See [threading](threading.md) for stack
layout, capacity and join semantics.

| State | Owner | Lifetime |
| --- | --- | --- |
| PID, parent, address space, private tables and user pages | Process resource record | Publication through reaping |
| Loader, stack and dynamic region registry | Private address-space record | Construction through inactive-space destruction |
| Working directory and filesystem references | Process resource record | Cloned before publication, released by reaping |
| Descriptor table and per-descriptor flags | Process resource record | Prepared before publication, closed before exited state |
| Open description, shared offset/error and backend pin | Referenced by descriptor aliases across processes | Final alias releases the backend pin |
| Termination result, cancellation and console membership | Process resource record | Publication through reaping |
| Root shell, foreground owner and return references | Referenced console session/member records | Publication through exit; final detach at reaping |
| Kernel stack, saved kernel context and user CPU frame | Each thread | Prepared privately, released after switching away |
| Runnable/blocked/exited state and event registration | Each thread | Scheduler publication through reaping |
| Switch-hold nesting count | Each thread | Balanced within one nonblocking kernel operation |
| Syscall mapping lease | Calling thread, counted in its address space | Syscall entry through return or termination, including waits |
| Remaining slice and pending reschedule request | Each thread | Reset when selected, consumed by PIT ticks |
| Child-completion event and orphan-cleanup state | Process resource record | Publication through reaping |
| Event pointer, deadline, active flag and wake reason | Each thread | Registered atomically, detached before wakeup or exit |

Kernel workers use a process resource container with PID zero and may borrow
the kernel address space or own a private one. Idle borrows kernel space and
has no directory reference. The boot thread borrows the linker-provided stack.
The emergency double-fault stack is reserved independently of both pools.

The task snapshot counts each kernel stack and attributes directory, table and
user pages to the initial thread once. Process listings report one row per PID.
A process is running if any thread is running, runnable if any thread is ready,
and waiting if all live threads are blocked.

## Where switching is allowed

| Path | Rule |
| --- | --- |
| Explicit yield or event wait | Task context, IF enabled on entry, no switch holds or active synchronous I/O |
| Exit or user fault | Release thread-local operations before switching away. Only process teardown closes the shared handle tables. |
| Idle | Check runnable work with IF clear; schedule or use the existing STI/HLT sequence |
| IRQ handler | Account a tick, signal relevant events or mark cancellation; never allocate, block, reap or switch |
| Outer interrupt/syscall return to user mode | With IF clear, check cancellation and service an expired slice after protected work and temporary ownership end |
| Nested interrupt or return to kernel mode | Resume the interrupted kernel continuation; leave any scheduling request pending |
| Construction | Prepare privately without switching and publish the complete thread with IF clear |
| Common filesystem or block callback | Finish synchronously before any yield, wait, exit or user return |
| Inactive-resource reaper | Release only exited, inactive owners; never switch or wait within the protected update |

The central scheduler requires IF clear, no active IRQ handler, no switch holds,
and no common-filesystem or block operation. It also checks that the current
process address space matches the active paging space and that TSS.ESP0 matches
the executing thread's stack. A violated internal invariant halts the kernel.
Mapping leases preserve memory lifetime while permitting scheduling and waits.
They are separate from switch holds: a blocked syscall keeps its lease, public
release/protect returns `EBUSY`, and unrelated address spaces continue running.
Normal syscall completion or thread termination releases the lease before
address-space teardown. See [User virtual memory](../sdk/virtual-memory.md).

Public yield/wait calls refuse unsafe contexts without changing run state or
attaching an event waiter.

`task_switch_hold()` starts a nestable scope and returns true on success.
Release each successful hold once with `task_switch_release()`. Both preserve
the caller's interrupt flag and reject IRQ, idle, or uninitialized callers;
release also rejects an unmatched call. A hold is not a sleepable mutex and
does not disable interrupts. Signals may still make other threads runnable.
Yield/wait remain refused until the final hold is released.

## Time slices and interrupt return

The PIT handler calls `task_timer_tick(now)`. It decrements the current thread's
saturating five-tick budget and marks a request when that budget reaches zero.
It does not select a task. Further ticks leave the request pending. The budget
uses no absolute timestamp, so the 32-bit PIT clock wrapping cannot alter it.
This is a nominal dispatch budget rather than measured CPU time: kernel work
and interrupt latency can consume or delay a slice.

The common assembly path disables interrupts after C dispatch, reloads the
original frame argument from its preserved register, then calls
`task_on_user_return()`. This occurs after IRQ nesting accounting and PIC EOI.
The boundary accepts a user return only from a running process's trusted
TSS-entry frame at the top of its guarded kernel stack. A nested interrupt has
a kernel CS and resumes without scheduling, even if the slice has expired.
The check does not depend on a global interrupt depth that would become stale
when a blocking syscall switches to another thread.

The boundary records all general registers, segment selectors, EIP, EFLAGS,
user ESP and SS. On an expired slice, the ordinary scheduler saves a kernel
continuation beneath that frame. With IF clear it selects the next runnable
task in circular slot order, updates CR3, TSS and current identity, and switches
stacks. Resuming the old continuation returns to the shared assembly restore
and `iret`; its full user frame stays on its own stack throughout. Cancellation
is checked both before selection and after resuming, since it can arrive while
the process is waiting for its next turn. The existing integer-only CPU policy
remains in effect; x87, MMX and SSE instructions are still rejected.

All runnable tasks participate in the same round-robin scan. A process with
three continuously runnable threads gets roughly three of every four user
slices when its only competitor has one runnable thread. Sleep, join and other
supported waits block only the caller. A switch between siblings keeps the
same page directory and selects the new thread's TSS.ESP0, identity and kernel
stack together with interrupts disabled.

Blocking, exiting or yielding gives up the current turn. The next task gets a fresh
budget. If only the current task can run, it receives another slice without a
stack switch. Idle is selected only when there is no other runnable work.
Kernel workers must still yield, wait or exit explicitly. No switch is inserted
into a switch-hold release, memory allocator, filesystem callback or driver.

Each tick also scans the fixed task table for due deadlines. It clears each
due registration and marks that task runnable without allocating, reclaiming or
switching contexts. This scan continues even after idle's own slice has expired.

Periodic UI events serve recovery and the kernel Snake loop. The uptime worker
uses its own event with a deadline at the next displayed second, and its stop
event wakes it immediately during session teardown. Keyboard reads, child
completion and other event waiters
use separate events. Expiring a slice does not signal or wake those waiters.
Synchronous filesystem work and bounded ATA polling can delay scheduling until
the operation finishes and execution reaches a safe boundary. There is no
real-time latency guarantee.

The normal user Snake waits on the keyboard event with an absolute input
deadline. Terminal input does not subscribe to the periodic recovery work event.

## Timed waits

`task_wait_for` stores its event pointer and optional deadline in the calling
thread's existing record. With IF clear it checks cancellation, compares the
event sequence, captures the clock and publishes the blocked state. A signal
after the caller's earlier sequence snapshot causes an immediate event return;
no IRQ can interrupt the final comparison and registration.

Intervals are restricted to less than half the unsigned 32-bit clock range.
Deadline addition wraps intentionally; unsigned `now - deadline` identifies
expiry across wrap. The active flag distinguishes an unused deadline from a
valid deadline whose numeric value is zero. Public sleep durations are bounded
to 24 hours and converted with 64-bit arithmetic before they reach this layer.

One wake helper handles event signals, timer expiry, foreground cancellation,
explicit termination and orphan cleanup. It removes the event pointer and
deadline before making a blocked task runnable. An event and timeout racing in
the same tick preserve the first wake; cancellation pending when the task
resumes overrides that reason. Exit clears registrations again, and the reaper
refuses an exited record with a registration still attached. Slots can therefore
be reused without inheriting an earlier owner's timer.

The wait helper returns to its kernel caller rather than terminating it.
This lets a syscall free temporary buffers before the common return path applies
cancellation. The IRQ callback only changes bounded scheduler state; idle and
normal task context perform the actual switch and resource reclamation.

## Shared state and protected updates

The task registry, process/thread publication, run states, event registrations,
console session references and ownership, lifecycle counters, and context-switch bookkeeping use
short interrupt-disabled updates. IRQ-side snapshots copy bounded records and
do not follow filesystem objects or allocate memory.

Construction takes a thread-owned switch hold before cloning the working
directory and allocating the guarded stack. Failure destroys only the clone
and newly allocated stack pages, releases the hold, and leaves the producer's
address space intact. Success prepares the kernel context before publication.
Neither path exposes a partially initialized runnable record.

The common filesystem serializes namespace operations with its busy flag.
`fs_operation_active()` observes that state without performing I/O. Block
wrappers retain the per-device busy flag and track active requests across all
devices. `block_request_active()` stays true until every nested request ends,
including requests that finish with a timeout or device error. The scheduler
checks both observations, so even a backend that calls yield cannot suspend
while those operations own shared state.

The current ATA PIO driver uses bounded polling and does not sleep or enable
IDE interrupts. Its wait limits and errors remain unchanged. A synchronous
transfer may delay scheduling; no responsiveness or real-time bound is implied.
Future sleeping drivers must release protected ownership before waiting, and
define request completion and cancellation lifetimes before adding a wait.

The kernel heap and paging operations do not yield. Physical allocation and
shared mapping updates retain their interrupt-protected bookkeeping. Adding
any scheduler call inside these operations requires a new ownership review.
Filesystem retain/release callbacks used by reaping must remain nonblocking
and perform no disk I/O.

## Exit, cancellation and waiting

An IRQ cancellation request marks process state and wakes a blocked initial
thread. Termination occurs at an established safe boundary. Returning to user
mode with a switch hold or active synchronous I/O is an invariant violation.
An in-progress disk write can complete before cancellation takes effect.

Exit closes handles before publishing the exited state. A surviving context
later releases the directory pin, inactive address space, and guarded stack,
then clears both pool slots. Neither the active CR3 nor the executing stack
can be reclaimed. Kernel faults retain the existing panic behavior.

Each process owns its child-completion event. Waits capture that event's
sequence before scanning owned children. Waiting does not consume a result;
the syscall copies it to validated user memory before collection. PID-based
waits reject unrelated and stale identities, and a nonblocking check never
attaches a waiter. Cancellation wakes a blocked wait so its caller can release
temporary resources before exiting at the existing return boundary.

Parent exit discovers its bounded descendant tree with IF clear, adopts it
into boot's cleanup ownership and requests cancellation of live descendants.
It releases no active child stack or address space. The ordinary reaper also
collects exited orphans; normal completions remain owned by their parent.
An exiting foreground owner restores its referenced predecessor before signalling
completion. Closing a root session also cancels and adopts any remaining session
members, revokes command authority and drops active console ownership. Old
members cannot acquire authority in a successor session. The full policy is
documented in [console sessions](console-sessions.md).

Event users capture the sequence before checking their predicate, then attach
the waiter with IF clear only if that sequence is unchanged. An early signal
therefore avoids sleeping. A resumed waiter must recheck its predicate because
another waiter may consume the resource first.

Pipe reads and writes use separate per-pipe events with the same sequence
protocol. Each blocked call retains an active-operation reference, so closing
both endpoints cannot reclaim its queue or event storage before it resumes.
Cancellation removes the wait registration and releases that reference before
the ordinary syscall-return boundary closes descriptors and ends the process.
Transfers and final endpoint closure wake the affected pipe waiters; timer
ticks do not wake them. Queue copies are bounded to 512 bytes with IF clear,
and waiting occurs after restoring IF without filesystem or block ownership.
See [pipes and stream I/O](../sdk/pipes.md) for public transfer and lifetime rules.

## Validation

Run `make test-lifecycle` for the [user thread probes](../../tests/thread-user.c).
Two CPU-bound siblings update shared counters without yielding. Another joins
alongside the initial thread. The fixture also checks guard faults, stale and
reduced-rights handles, duplicate joins, borrowed stacks, table exhaustion,
detached workers and rollback under kernel and user stack allocation failures.

Run `make test` after changing these contracts. The task fixture in
`tests/task-kernel.c` runs through the smoke suite at 64 MiB and covers:

- Nested switch holds, rejected unmatched releases, and IRQ-context rejection.
- Attempts to yield and wait inside filesystem and block callbacks.
- Nested device requests, successful I/O, injected I/O errors and timeouts.
- Refused waits leaving the task registry and event registrations unchanged.
- Register, stack, CR3 and TSS preservation across real context switches.
- Events before wait, sequence wraparound, broadcast and real PIT wakeups.
- Insufficient construction budgets, process faults and resource reclamation.

The process and file-syscall suites additionally exercise cross-page user
validation, cancellation during input and storage work, nested foreground
children, and repeated exit/fault cleanup.

For a focused preemption check, run `make test-preemption`. It boots the fixture
through direct ELF at 16 MiB and GRUB ISO at 64 MiB. Two CPU-bound ring-3 programs
never yield during their progress loops; a kernel monitor checks that each
advances during every round and receives a full slice. It checks private
registers, segments, flags including DF and CF, separate physical pages,
CR3/TSS agreement, absent stack guards and supervisor mappings. Repeated cases
cover cancellation while suspended, user instruction/mapping faults, a slice
expiring during a synchronous test syscall, nested timer interrupts, unrelated
waiters and resource counts returning to baseline. A host test seeds the actual
PIT counter at wraparound and verifies that every tick still reaches scheduler
accounting. Serial results are saved in `build/test-artifacts/preemption/`.

`make test-sleep` additionally covers timed/untimed event waits, missed-wakeup
races, event/timeout ordering, wraparound, deadline zero, long interval bounds,
reused slots, protected-context rejection, public packet validation and real
PS/2 cancellation. It checks idle wakeups after the slice budget has saturated
and waits that hold temporary kernel allocations until cancellation returns.
See [process syscalls](../sdk/process-syscalls.md#tests) for the fixtures and artifacts.

`make test-pipes` checks bounded FIFO ordering, multiple readers and writers,
endpoint aliases, atomic chunks, event races and blocked-call cancellation.
Repeated exit, user fault and parent exit must restore pipe, operation, waiter,
descriptor, process, page and heap counts. Both direct ELF/16 MiB and GRUB
ISO/64 MiB fixtures run without a disk image.

`make test-integration-stress` combines those scheduling paths with real ATA
and FAT16 work. CPU workers validate private data while file workers retain
handles across waits and a foreground process blocks on PS/2 input. Repeated
normal exit, parent fault and Ctrl+C must restore all ownership counts. The
[release guide](../development/release.md) explains host-byte, FAT-copy and `fsck.fat` checks.
