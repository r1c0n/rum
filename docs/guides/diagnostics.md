# Kernel diagnostics

For a sanitized application-local summary, use the userspace `handles` command
or [resource-count syscall](../sdk/resource-diagnostics.md). The kernel report below
is available through trusted recovery and intentionally includes debug addresses.

Enter `recovery`, then use `diag` when rum boots but something about memory or task
state looks wrong. It takes a consistent, allocation-free snapshot and prints
it to both VGA and COM1.

```text
> diag
Task: 1 | CR3: 0x00131000 | TSS.ESP0: 0x00211000
Kernel ESP: 0x00210400 | CR0: 0x8001001f
...
```

Addresses and counts vary with the build, RAM size, and current task.

The `Sessions` line counts active and closing console sessions, retained member
records and their session/process references. Closing sessions can remain while
cancelled children finish cleanup. All session counts should reach zero after
userspace has stopped and recovery has reclaimed its children. See
[Console sessions](../kernel/console-sessions.md#kernel-ownership).

## Reading `diag`

| Output | Meaning |
| --- | --- |
| `Task` | Scheduler ID of the running context; boot is 1 and idle is 2 |
| `CR3` | Page-directory address actually loaded in the CPU |
| `TSS.ESP0` | Top of the ring-0 entry stack for the current context |
| `Kernel ESP` | Stack pointer sampled while the snapshot was taken |
| `Current stack` | Valid lower and upper bounds for the running kernel stack |
| `record CR3` | Directory owned or borrowed by the current task record |
| `Paging` | Directory, shared kernel-table, and private user-table counts |
| `User pages` | Private user data pages across registered address spaces |
| `Physical` | Free pages compared with pages managed by the allocator |
| `Tasks` | Live records and their owned kernel-stack/directory pages |
| `Processes` | Published user-process records and their private user resources |
| `User threads` | Live user threads, the blocked subset and mapped TLS pages |
| `Waits` | Queued waits and armed deadlines across kernel and user tasks. A timed event contributes to both |
| `Thread objects` | Worker objects, events, mutexes and semaphores across the system |
| `Lifecycle` | Created, exited, reaped, and actual context-switch totals |
| `Heap` | Live payload, mapped capacity, reusable space, and allocation count |
| `Filesystem` | Mounted volumes and open references |
| `Handles` | Descriptor references, live open descriptions, and aliases sharing those descriptions |
| `Pipes` | Live pipes, buffered bytes, endpoint descriptions, active operations and blocked calls |
| `Jobs` | Session job records, running/building and completed records, and active waits |
| `Terminal` | Normal display state or the kernel task identity holding an interactive lease |

After entering recovery, the user thread, TLS, wait and synchronization
counts should all be zero. A live program can retain a join result even
after the worker's execution slot and TLS have been freed.

Each task entry also shows whether its stack and directory are owned or
borrowed. Kernel tasks have PID zero. A published process has a positive PID,
a parent task, an owned private directory, and accounted user pages. Process
entries show their scheduler state, termination kind, cancellation state, and
owned directory, stack, user-page, and private-table counts. An exited process
also shows its hexadecimal exit status, cancellation result, or fault vector,
error code, and user EIP.

## What healthy output looks like

In the kernel recovery console:

- Hardware `CR3`, active paging `CR3`, and the current record's `CR3` agree.
- `Kernel ESP` lies between the current stack bounds.
- `TSS.ESP0` equals the upper stack bound.
- Exactly one task is `running`; boot and idle remain present.
- Recovery has zero published processes and zero task-owned user pages. During
  normal operation, the userspace shell owns a process and private pages;
  foreground command children add their own resources until they are reaped.
- Handle/description/alias counts reach zero after userspace and its children
  are reclaimed. Private tables being prepared for launch are included while
  construction is active. See [shared handles](../sdk/shared-handles.md).
- Pipe counts, active operations and waiters also return to zero after process
  cleanup. Endpoint counts include shared open descriptions once, regardless
  of descriptor aliases. See [pipes](../sdk/pipes.md).
- Job records include completed results awaiting `wait` or `fg`. All job and
  active-wait counts return to zero after shell teardown. See [jobs](jobs.md).
- Terminal state returns to `normal` after its owner exits, faults or is
  cancelled. Its screen snapshot and input lease cannot remain attached to a
  reclaimed process. See [terminal cleanup](../sdk/terminal.md).
- Free physical pages may decrease when the heap grows, even after individual
  heap allocations are freed. Heap pages stay mapped for reuse.

An exited process remains visible until the kernel observes its signed status
or fault record and explicitly reaps it. Its directory, user pages, and guarded
kernel stack remain owned during that interval. After reaping, the record and
all of those counts should disappear together.

Do not add paging and task directory totals together. A task-owned directory is
already included in the paging total. Paging may also contain an unpublished
space that a loader is still constructing.

## Panic output

A fatal kernel exception prints the saved CPU state first, followed by the
current task, CR3, TSS.ESP0, and kernel-stack bounds. Page faults also include
CR2 and a plain-language access description. A user exception does not use this
panic report; it becomes the process fault record described above.

COM1 receives two machine-readable lines:

- `rum_diag_cpu` contains the task kind, PID, parent, status, hardware and record
  CR3 values, current kernel ESP, TSS.ESP0, and stack bounds.
- `rum_diag_resources` contains task/process lifecycle and memory ownership
  counts, including emergency-stack, paging, heap, object and file resources.

These reports intentionally contain kernel addresses for local debugging. They
are available only through the kernel shell and serial console. The public user
ABI exposes process IDs, syscall results and bounded caller-local resource
counts, never kernel pointers, page-table addresses, stack bounds or another
process's private ownership records.

The exception's `esp` value is the interrupted stack pointer. `diag_kesp` is the
stack pointer used while producing diagnostics. They describe different moments
and are not expected to match.

For a double fault, diagnostics run from the dedicated emergency stack and the
kernel page directory. The report reconstructs the failed context from the
normal TSS before halting.

## Investigating a problem

If rum panics:

1. Copy the complete COM1 output from the launching terminal.
2. Resolve the reported EIP against the matching ELF:

   ```sh
   .tools/cross/bin/i686-elf-addr2line -e build/rum.elf -f 0xADDRESS
   ```

3. Compare hardware CR3 with `diag_recordcr3` and `diag_activecr3`.
4. Check that `diag_kesp` is within `diag_base..diag_top`.
5. Look for resource totals that fail to return to their earlier values after
   repeated creation and cleanup.

The full QEMU suite stores serial logs, screenshots, register dumps, and memory
ownership reports in `build/test-artifacts/`. Run `make test` to regenerate them.

## Diagnostics API

`diagnostics_capture` writes a `struct kernel_diagnostics` supplied by the
caller. It does not allocate, block, switch tasks, or reclaim resources, and it
restores the caller's interrupt state. Use it from foreground code or a fatal
exception. Device IRQ handlers should use the smaller, bounded
`task_snapshot_read` interface instead.

`diagnostics_render` formats an existing snapshot through a writer callback.
`diagnostics_print` captures and writes a normal report, while
`diagnostics_panic` emits the compact fatal report used by exception handling.
