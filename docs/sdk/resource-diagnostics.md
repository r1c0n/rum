# Resource counts

Use `handles` to inspect the resources passed to a command:

```text
/> handles
This process: 3 descriptors, 0 typed handles
3 objects, 3 table references
  console inputs: 1
  console outputs: 2
Threads: 1 live, 0 blocked, 0 timed waits, 1 TLS page
Thread objects: 0, 0 events, 0 mutexes, 0 semaphores
```

The command reports its own tables, not the shell's or the entire system's.
Pipelines and redirection change the kinds of objects it receives. For example,
`handles | cat` reports a pipe writer instead of a console output for stdout.
Use `recovery`, then `diag`, for the trusted kernel's full resource ledger.

## Application interface

`rum_resources(&information)` fills a `struct rum_resource_information` from
`<rum/abi/resources.h>` and returns zero or a negative error. It reads only the
caller's descriptor and typed-handle tables. There is no target process argument.

| Field | Meaning |
| --- | --- |
| `descriptors` | Occupied legacy descriptor entries, including standard streams |
| `typed_handles` | Occupied generation-aware handle entries |
| `objects` | Distinct objects referenced by either of those tables |
| `table_references` | Local table entries retaining those objects; equals descriptors plus typed handles |
| `types[8]` | Distinct objects of types 1–7. Index zero stays zero. |

An alias adds a table reference but does not add an object. Opening the same file
again creates another description and therefore another object. Pipe reader and
writer endpoints are separate objects. A process object can remain after its
execution resources have been reaped, until its last legitimate owner closes it.

Counts do not include another process's aliases, global references, temporary
operation references, unpublished constructors or loader buffers. Tokens,
addresses, paths, offsets, names and other processes' private data are absent.
The snapshot acquires no references, allocates nothing, invokes no backend and
does not change offsets, errors or ownership. It scans at most 64 entries under
one short interrupt guard. Siblings see the same process tables. Thread objects
count toward `objects` and their handles toward `typed_handles` and
`table_references`. They have no bin in the original `types` array, so its
sum may be smaller than `objects`.

## Wire contract

Syscall **39**, `RUM_SYS_RESOURCES`, uses EBX as a readable/writable 80-byte
packet address; ECX and EDX must be zero. The packet contains 20 fixed-width
32-bit words:

```text
version, size, flags, reserved,
descriptors, typed_handles, objects, table_references,
types[8], reserved_tail[4]
```

Raw callers set version `RUM_RESOURCE_VERSION` (1), size 80 and every other
word to zero. The SDK wrapper initializes that request on each call. Unknown
versions/sizes, nonzero output words, flags or reserved words return `EINVAL`.
Invalid, unmapped, overflowing or non-writable spans return `EFAULT`, including
packets crossing a protected page boundary. Validation completes before any
snapshot is copied out. A rejected syscall leaves the packet and ownership
unchanged. Successful reserved words remain zero.

This append-only ABI addition does not change calls 0–38 or existing packet
layouts. An older kernel returns `ENOSYS`; `local-resource-counts-v1` in the SDK
manifest identifies the requirement. Released 0.7 applications continue using
their original headers, startup and runtime.

## Thread resources

Call `rum_thread_resources` from the program you want to inspect. The shell
launches `handles` in its own process, so its thread counts describe that
command. The two resource calls take independent snapshots.

```c
#include <rum/threads.h>

struct rum_thread_resources counts;
if (rum_thread_resources(&counts) == 0) {
    /* counts.live_threads includes the calling thread. */
}
```

| Field | Meaning |
| --- | --- |
| `live_threads` | Running, runnable and blocked threads in this process |
| `blocked_threads` | Live threads waiting for an event, object, I/O or timer |
| `timed_waits` | Blocked threads with an armed deadline, including sleepers |
| `tls_pages` | Pages mapped for thread control blocks, including any awaiting safe reclamation |
| `thread_objects` | Distinct worker objects in the typed table, including retained results |
| `events`, `mutexes`, `semaphores` | Distinct synchronization objects in that table |

After a successful join, the worker's stacks and TLS have been reclaimed.
Its object remains visible while a handle is open. A detached worker can
still be running after the last handle closes. Duplicating a handle leaves
the object count unchanged.

Syscall **42**, `RUM_SYS_THREAD_RESOURCES`, takes a writable 40-byte
`struct rum_thread_resources` from `<rum/abi/thread.h>` in EBX. Set
`version` to 1, `size` to 40 and all other fields, ECX and EDX to zero.
Malformed requests return `EINVAL` and invalid memory returns `EFAULT`.
The SDK initializes the packet. The kernel samples all counts together
and returns zero on success. The SDK feature is `thread-resources-v1`.

## Verification

The shared-handle host checks distinguish aliases from unique objects, exclude
a second process's table, fill all 32 typed slots and verify that a snapshot
does not acquire references or touch the filesystem. The external SDK workload
combines cross-page packets, malformed fields, read-only output, capacity,
wrong types, rights denial and stale tokens with concurrent file I/O, process
faults and pipe cancellation. After owners close, both caller-local snapshots
and recovery's global resource ledger return to their baseline.
