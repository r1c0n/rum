# Threading contract for rum 0.9

Each process starts with one thread and can create up to three workers through
[`RUM_SYS_THREAD`](#wire-contract). They share the address space, handles and
working directory. Each has a separate stack, register frame and scheduler
state. Applications can use [the SDK thread API](../sdk/application-runtime.md#threads)
to start C workers and coordinate them with events, mutexes and semaphores.

## Capacity on a 16 MiB machine

There are 16 process/worker containers and 32 execution slots system-wide
for initial threads, sibling threads and kernel workers combined, with up to
four threads per process including its initial thread. Boot and idle have
permanent records outside that limit. Count constructing and retiring slots
against their limits until rollback or reclamation completes. A retained join
handle holds a completion record and consumes an object slot, independently
of execution capacity. Background launches leave room in both pools for a
foreground program. Worker creation also leaves the last execution slot free.

| Resource | Reservation | Physical cost at capacity |
| --- | --- | --- |
| Kernel stacks | Idle at slot 0, execution slots 1–32, emergency at 33 | 34 × 16 KiB plus one shared 4 KiB page table |
| User stacks and TLS | Four descending slots per private space | At most 32 × (64 KiB stack + 4 KiB TLS) system-wide |
| Guards | One 4 KiB page below each stack, including kernel stacks | No frames |
| Private stack tables and directories | One stack-window table and one directory per process | Up to 16 × 8 KiB |
| Scheduler metadata | Up to 34 thread records and 18 process containers | Budget 256 bytes per execution record and 4 KiB per container |

The maximum is **713 frames (2,852 KiB)** including TLS,
private directories and stack tables. The scheduler record budget adds at most
80.5 KiB. Boot's existing 16 KiB stack is part of the kernel image. These are
bounds on threading overhead. The kernel, page allocator, VM metadata, object
storage, executable mappings and application heaps also need RAM. Admission
must check actual free resources, the 16 MiB per-space commit quota and the
64-entry VM registry, and unwind partial construction on failure.

To reproduce the minimum-RAM check, build `build/tests/paging-ok.elf` and run
`python3 scripts/smoke-test.py --paging-only`. The 16 MiB guest maps all 34
kernel stacks, checks their guards through another page directory, reserves
the remaining user-side frame budget through the physical allocator and
returns every frame. The user portion of this check models maximum occupancy.

Slot zero keeps the released initial ESP and argument layout. For user slot
`i`, check `i < 4` before calculating `top = 0xc0000000 - i * 0x12000`.
The 64 KiB below top is the stack, the next page down is its guard, and the
page below the guard is reserved for TLS. All four slots fit in one PDE.
Stack and TLS pages are process-owned mappings with thread-specific lifetime.
Only kernel construction may install them. User VM operations must reject
their release or reprotection. The ELF launcher maps slot zero. Each successful
worker creation maps one more stack.

## i386 thread-local storage

The SDK linker sets the OS-specific bit `RUM_ELF_PF_TCB_V1` (0x00100000) on
the empty read/write GNU-stack header. The loader charges one extra page to
the process budget and maps a writable thread control block (TCB) for slot zero.
Legacy executables retain the flat GS selector, original stack and original
page budget. Each worker gets a TCB when the kernel builds its stack.

The page starts at `top - 0x12000`. The GDT has four ring-3 data descriptors
with these fixed bases and a 4095-byte inclusive limit. The kernel checks the
slot before calculating the base. No syscall accepts a caller-selected base.
GS starts at `0x3b + 8 * slot`. The common interrupt path saves and restores
GS alongside the other segment registers. Selecting a different process also
changes CR3, so identical TLS addresses in separate processes map private frames.

| Offset | Initial 32-bit value |
| --- | --- |
| 0 | Linear address of this TCB |
| 4 | `RUM_TCB_VERSION` (1) |
| 8 | Zero, the thread's C `errno` |
| 12 | Reserved, zero |

The remainder of the page starts zeroed. The kernel checks the initial mapping,
header and selector before publication. User writes to the TCB cannot change
the kernel's slot or thread identity. Siblings share the address space and
can access each other's mappings. The reaper delays freeing a worker's TLS and
stack while either is borrowed by a syscall or a saved ESP. Applications must
keep GS intact. Compiler-generated TLS sections and dynamic TLS are unsupported.

## Owners and protection

| State | Owner and protection when threads share a process |
| --- | --- |
| PID, parent, name, child list/event, process reference, orphan flag, termination, status and fault | Process lifecycle registry. Publish the first terminal reason once. Parent identity follows the process even when its creating thread exits. |
| Address space, region registry, page tables, mapping lease count | Process VM. A thread owns its individual syscall lease while using user memory, including across waits. Disallow incompatible mapping changes until the last lease ends. |
| Descriptor slots/flags and typed slots/generation/rights | Process tables. Validate and retain under the table guard, then operate through the retained object. Duplicate and inherit only authorized grants. |
| CWD and directory pin | Process filesystem context. Resolve a relative path from a retained CWD snapshot. Swap the reference as a unit on chdir. |
| Offset, pending error, append, backend pin | Shared open description. Serialize offset selection through I/O completion. Serialize append placement across descriptions at the filesystem as well. |
| Jobs, foreground owner, console membership/event, root-shell role and delegated command text | Process/session registry. A thread owns only its active read or terminal lease. A sibling exit cannot close the session or transfer the foreground. |
| TID, run state, stacks, kernel continuation, entry arguments, registers, TLS, slice and reschedule flag | Thread. Scheduler guard protects publication, switch and retirement. Restore the saved GS after selecting identity, CR3 and the TSS entry stack. |
| Switch holds, event pointer/sequence, deadline, wake reason, active I/O reference and syscall scratch | Calling thread. Scheduler guard arbitrates wakeups. The syscall owns its copies, mapping lease and operation reference until it stops accessing their targets. |
| Completion status and waiters | Referenced thread object retains the result after stack reclamation. Synchronization object owns its state, mutex owner or permit count. Scheduler guard couples state changes to waiter registration. |

The initial task identifies the process in parent, session and job lookups.
Process listings and memory totals count that owner once. Scheduler snapshots
also count each execution stack and wait registration. The launcher and reaper
still allocate and release the initial task and process container together.
Each worker returns its execution slot independently of the process and its handles.

### Concurrent access

A descriptor lookup takes an operation reference before releasing the table
guard. Closing or replacing a descriptor reserves its slot until the old
reference has been released. A pending read can finish through its reference
even after the descriptor closes. A failed final close restores the original
entry. Spawn retains the grants selected from the parent before installing
the child's handles.

Aliases share one file position, directory cursor and deferred error. A
nonempty file transfer commits its byte count and cursor together. A seek or
second transfer that reenters the same description returns `EBUSY`. A short
transfer returns its committed byte count. The next nonempty transfer through
any alias reports a deferred backend error once. For independent append opens,
the filesystem selects EOF and writes one transfer under the same namespace
guard. A caller that loops over short writes may interleave with another writer
between calls. Pipes keep their existing wait and atomic-write rules.

A relative path sees one working directory throughout lookup. Rename resolves
both names from that same directory. A successful chdir publishes the new path
and directory pin together. Spawn pins its starting directory for executable
lookup, the optional `.elf` lookup and the child's initial working directory.
Later parent directory changes leave that pin valid.

Each blocking syscall that uses user buffers retains a mapping lease. As long
as any lease remains, release and protection changes return `EBUSY` for dynamic
regions in that address space. Registered stack and TLS mappings are kernel
owned. A dynamic region containing a running or suspended user's stack pointer
also rejects release and read-only protection, including an empty stack at the
upper boundary.

A consuming child wait claims one completed result before copying it out.
Competing waiters can take another child or wait for the claim to resolve. A
failed result copy releases the claim for retry. A synchronous foreground
launch reserves its child for the launching thread. Opening a process handle
rechecks the target and its authority before installing the grant.

The foreground process supplies console authority. One thread at a time owns
a raw input read or an interactive terminal session. A competing reader gets
`EBUSY`. Foreground transfer revokes the old lease and wakes its waiter.
Thread-specific terminal cleanup releases only that thread's lease.

## Lock order and execution context

On this single CPU, a short interrupt guard saves/restores IF and acts as a
compiler memory barrier. The scheduler can switch only at explicit safe points
or outer user return. Follow these nesting rules when adding synchronization.

1. Update process lifecycle, session membership, wait state and runnable queues
   together under the short scheduler guard. Timer and keyboard IRQs may mark
   work here. A contended wait registers and hands control to the scheduler
   atomically. Restore IF before returning to ordinary caller code.
2. Snapshot one process resource at a time (VM, CWD or handle tables). Retain
   the mapping/object before dropping its guard. When a coherent two-table
   snapshot is required, take descriptor then typed table under one short IF
   guard. Acquire object references last and drop guards in reverse order.
   Never enter a sleepable lock, driver, allocator or destructor from that guard.
3. For file I/O the order is open description, common filesystem, FAT backend,
   block device, driver. Synchronous FS/block busy scopes exclude switching.
   An operation needing a pipe or input wait must release short guards and any
   lock needed by its producer before registering. A retained reference spans
   the wait. A scheduler wake may run under a device guard only as a bounded
   leaf update that never calls back into the device.
4. Detach references during a short update, then run final releases and backend
   callbacks in task context with IF enabled, outside switch holds and I/O
   scopes. Pure bounded rights checks may inspect protected state. Heap/PMM
   internals may briefly mask IRQs for their own bookkeeping. Neither may wait.

| Context | Permitted work |
| --- | --- |
| IRQ, nested interrupt, or ordinary IF-clear update | Bounded accounting, marking cancellation, signaling pre-existing registrations. No allocation, blocking, final release or backend calls. |
| Task, IF enabled, inside switch hold or synchronous FS/block operation | Bounded construction or synchronous work. Only documented nonblocking allocator/backend paths. Restore ownership before waiting. |
| Task, IF enabled, no protected scope | Allocate, acquire sleepable locks, validate/copy user packets, run final destruction, or wait after releasing producer dependencies. |
| Outer return to user mode | Select a runnable thread or deliver pending process cancellation using the trusted return frame. Kernel continuations finish at safe boundaries. |

These rules also apply to teardown. The inactive-space reaper releases the
directory pin through a nonblocking path. Final releases that can sleep must
finish in task context before the process publishes completion.

## Thread creation, completion and process exit

Creation targets the caller's process. The kernel checks the packet and mapped
program address, builds both stacks and the saved frame privately, then publishes
the handle and runnable thread together. A failure rolls back the allocations
and leaves the packet unchanged. A full handle table returns `EMFILE`. A thread
limit or insufficient memory returns `ENOMEM`. TIDs are nonzero and never
recycled. Exhaustion returns `EOVERFLOW`. Only the typed handle grants access.

On i386, execution begins at `start` with a 16-byte-aligned ESP at the top of
the new stack, sanitized selectors and flags, and the 32-bit `argument` in EAX.
The kernel never dereferences this value. If it identifies shared data, the
caller must keep that data alive. There is no return address. An assembly stub
must arrange the C calling convention and finish with `RUM_THREAD_EXIT`.
See [the test entry](../../tests/thread-entry.s) and
[its worker](../../tests/thread-user.c). The initial thread keeps the original
ELF stack and cannot use thread exit.

Worker exit releases its wait, active I/O, VM lease and mutex ownership.
Another thread reclaims both stacks after the switch. A saved user ESP or
pending syscall buffer in that stack defers reclamation until the last borrower
leaves it. Joining while using the target stack returns `EBUSY` to avoid
waiting for one's own buffer or ESP. Self-join and initial-thread exit return
`EINVAL`.

After reclamation all joiners wake with the same signed status. Joining never
consumes the result. A duplicate with WAIT can join again, including after the
execution slot is reused. Closing a handle leaves any already registered join
intact. Closing the last handle without joining lets the worker finish and
discards its result when no operation references remain. Closed tokens return
`EBADF`, insufficient rights or requested inheritance return `EACCES`.

### Process-wide termination

Returning from `main`, calling `rum_exit` on any thread, a user fault or
process cancellation stops the whole group. The first decision under the
scheduler guard fixes the result. A later Ctrl+C cannot replace an exit
status or fault. Only the exception vector crosses the public ABI.

1. The kernel closes admission and wakes cancellable waits. Each wake unlinks
   the queue entry and disarms its timer. Thread and child creation recheck
   admission before publication and roll back private allocations on failure.
2. Each thread finishes its kernel work on its own stack. An IRQ can request
   cancellation during a synchronous disk write. The write can still commit
   before the thread reaches a safe boundary. Each thread abandons its
   mutexes and releases its terminal, I/O and mapping leases before retiring.
3. The initial thread blocks if worker slots remain. A slot stays occupied
   until the worker switches away and its stack and TLS have no borrowers.
   The last worker's reaper wakes the initial thread. Repeated cancellation
   cannot interrupt this wait.
4. The initial thread closes both handle tables, transfers abandoned
   descendants to boot, updates the job and console, and publishes one
   completion to process handles and the parent. Workers never publish a
   separate child or job result.
5. Collection releases the inactive address space, working-directory pin
   and initial kernel stack. A retained process handle can still observe
   the result after collection. Boot automatically collects adopted groups
   and waits for them before restarting the shell or entering recovery.
   Shutdown and reboot use the power path's five-second drain before flush.

Run `make test-lifecycle test-console-sessions` for mixed waits, faults,
interrupted creation, retained results, Ctrl+C during I/O and shell recovery.

## Using synchronization inside the kernel

Call `sync_request(table, &packet)` with a kernel-resident packet, in task
context with IF enabled and outside switch holds and synchronous I/O. Initialize
`version`, `size`, `operation`, `type` and the inputs listed below. Zero the
remaining words. A successful create returns its typed handle in the packet.
The shared pool holds 64 events, mutexes and semaphores combined. A full
pool returns ENOMEM. A full handle table returns EMFILE and releases the
constructor's slot. Duplicate handles can grant a subset of rights within
the same table. Requests to make them inheritable fail with EACCES.

An empty poll returns ETIMEDOUT without switching. Positive finite waits use
the PIT sleep conversion (round up and add one tick for the initial phase).
Deadlines use a half-range comparison across 32-bit tick wrap. Durations above
24 hours return ERANGE, apart from the explicit infinite-wait value.
Semaphore overflow fails the whole release. Repeated sets on an already-set
event coalesce. Manual reset releases all current waiters and stays set until
reset. Auto reset grants one FIFO waiter, or stores one signal for a later wait.

Each blocked operation pins its object and links the calling thread into one
FIFO. Timeout, grant and cancellation unlink the waiter and disarm its deadline
under the same interrupt guard. The first decision stands when execution resumes.
A committed semaphore grant consumes one permit even if process cancellation
arrives before user return. A cancelled registration consumes none. Legacy
sequence-event waits retain their existing cancellation-on-resume behavior.

IRQ producers call `sync_signal_pinned(object, count)` with an event or
semaphore reference retained in task context. Disconnect the producer before
dropping that pin. Signaling performs at most one handoff per registered
waiter, even for a release of UINT32_MAX permits. Only task context can release
a mutex. Its owner pin survives closing every handle and passes directly to the
next waiter on handoff. Thread exit abandons each owned mutex before closing
tables. With no waiter, the next acquisition reports abandonment.

Run `make test-sleep` for the direct ELF and GRUB fixtures. The wait fixture
checks the pending-IRQ registration boundary, FIFO grants, object references,
mutex abandonment and final close. The process fixture orders cancellation
on either side of a grant and checks both the semaphore count and mutex abandonment.

## Wire contract

Syscall 40 (`RUM_SYS_THREAD`) takes a readable and writable 48-byte
`struct rum_thread_request` from [thread.h](../../sdk/include/rum/abi/thread.h)
in EBX. Set ECX and EDX to zero. Set `version` to 1, `size` to 48 and
`operation` to a `RUM_THREAD_*` value. Clear all unused, reserved and output
fields before each call. Success returns zero and copies back the packet.
An invalid packet layout or operation returns `-RUM_EINVAL`. An inaccessible
packet or unmapped start address returns `-RUM_EFAULT`.

For JOIN, zero polls and `RUM_WAIT_FOREVER` (0xffffffff) waits indefinitely.
Other values are milliseconds rounded up using the PIT sleep conversion.
Durations over 24 hours return `-RUM_ERANGE`. A live QUERY returns zero in
both `finished` and `status`.

| Thread operation | Inputs | Success output |
| --- | --- | --- |
| CREATE | `start` in a mapped user program region and opaque `argument` | New TID and non-inheritable thread handle with QUERY, WAIT and DUPLICATE |
| SELF | None | Calling TID |
| EXIT | Signed `status` | Worker never returns |
| QUERY | Thread handle with QUERY | TID, `finished` (0 or 1), status if finished |
| JOIN | Thread handle with WAIT, `timeout_ms` | Same completed result as QUERY, or ETIMEDOUT on an unsatisfied poll/deadline |

Syscall 41 (`RUM_SYS_SYNC`) takes a writable 48-byte `struct rum_sync_request`
in EBX with ECX and EDX zero. Use `RUM_SYNC_ABI_VERSION` (1) and clear unused
fields. The dispatcher retains the packet during waits and copies the result
back on success, including `RUM_WAIT_ABANDONED`. The kernel service takes
the same packet in kernel memory.

| Synchronization operation | Rules |
| --- | --- |
| CREATE | Select EVENT, MUTEX or SEMAPHORE. Return a process-local handle with QUERY, WAIT, SIGNAL and DUPLICATE. Events accept a boolean initial value and optional MANUAL flag. Mutex starts unowned. Semaphore requires a positive maximum and initial value at most that maximum. |
| WAIT | WAIT right and matching type. Consume one semaphore permit, observe a manual event, consume an auto-reset event, or acquire a mutex. Mutex acquisition also requires SIGNAL so the caller can release it. |
| SIGNAL | SIGNAL right. Set an event, release an owned mutex, or add a positive semaphore count in `value`. Reject counts exceeding `maximum - current` before changing state. |
| RESET | EVENT plus SIGNAL. Clear signaled state. |
| QUERY | QUERY right. Return event mode/value, mutex held (0 or 1), or semaphore current/maximum. Other output words remain zero. |

Mutexes are nonrecursive. Reacquiring one's own mutex fails with EBUSY.
Only its owner may release it. Owner exit abandons it. The next acquirer takes
ownership and receives the positive `RUM_WAIT_ABANDONED` result. That caller
must repair or discard the protected data before releasing the mutex.
Wait grants and timeout/cancellation compete at one scheduler decision. A grant
commits its permit or ownership once. A later cancellation follows normal owner
cleanup. FIFO order applies among eligible registered waiters.

Successful release/signal publishes prior writes. Successful acquire/wait
observes the matching publication. Thread start sees writes before creation,
and successful join sees the worker's writes through exit. SDK syscall
boundaries must carry compiler memory clobbers. Timeout, failed polls and
ordinary unsynchronized loads provide no ordering guarantee.

Thread and synchronization objects reserve type values 8–11. Grants only
shrink on duplication. The first interface confines them to one process,
including during spawn. Calls 0–39, the initial ELF frame, descriptors 0–2,
process waits and the released 80-byte resource packet retain their ABI.
The v1 aggregate counts include thread and synchronization objects. Its eight
existing type bins keep their original meanings. Syscall 42 reports
[thread resources](../sdk/resource-diagnostics.md#thread-resources) in a
separate 40-byte packet. One interrupt guard covers the calling process's
thread records, mapping registry and typed handles.
