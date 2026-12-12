# Memory map and ownership

This page is the quick reference for choosing an address range and deciding who
must release a memory resource. Constants live in
`kernel/include/rum/memory_layout.h`; process limits live in
`kernel/include/rum/process_limits.h`. Every end address below is exclusive.

## Virtual address map

| Start | End | Purpose | Mapping policy |
| --- | --- | --- | --- |
| `0x00000000` | `0x40000000` | Kernel identity window | Supervisor-only; page zero absent; capped at detected RAM and 1 GiB |
| `0x40000000` | `0x40400000` | Kernel heap | Shared supervisor mappings created on demand |
| `0x40400000` | `0x7fc00000` | General kernel aliases | Shared supervisor mappings owned by kernel paging |
| `0x7fc00000` | `0x80000000` | Guarded kernel stacks | Shared supervisor stack pages with unmapped guards |
| `0x80000000` | `0xbfc00000` | User programs and data | Private user mappings per address space |
| `0xbfc00000` | `0xbffef000` | Reserved stack-window gap | Unmapped |
| `0xbffef000` | `0xbfff0000` | User stack guard | Unmapped |
| `0xbfff0000` | `0xc0000000` | User stack | Private user mappings, growing downward |
| `0xc0000000` | 4 GiB | Unassigned | Unmapped |

The kernel loads at `0x00200000`. Its 16 KiB boot stack is part of BSS and stays
reserved for the kernel lifetime. The first MiB covers firmware and legacy
device memory and is never returned by the physical allocator.

Reserving a virtual range does not allocate pages. The heap, alias, stack, and
user APIs decide when to create mappings and enforce the boundaries above.

## Kernel stack slots

A virtual kernel stack slot has one guard page followed by a 16 KiB stack:

```text
slot guard = RUM_KERNEL_STACK_BASE + slot * RUM_KERNEL_STACK_STRIDE
slot base  = guard + RUM_PAGE_SIZE
slot top   = base + RUM_KERNEL_STACK_SIZE
```

Slot 0 belongs to idle. Worker record index 2 starts at slot 1. The final slot
belongs to double-fault recovery. The guard is never mapped, and each stack page
owns an independently allocated physical frame.

Stack mappings are present in every registered page directory because the CPU
must be able to switch stacks while changing CR3. They remain supervisor-only.

## Resource limits

| Resource | Limit | Enforced by |
| --- | --- | --- |
| Worker/process records | 16, plus permanent boot and idle records | Task registry |
| Private user memory | 16 MiB per address space, including all user stacks and TLS | Paging |
| Kernel stack | 16 KiB plus a 4 KiB guard | Stack-slot paging |
| Kernel stack slots | 34 reserved, covering idle, 32 execution slots and emergency | Layout assertions |
| User stack | 64 KiB plus a 4 KiB guard | User mapping API |
| Thread control block | 4 KiB below each guard for TLS-enabled programs | ELF loader and worker creation |
| Arguments | 32 including `argv[0]` | Public ABI and launch validation |
| Argument strings | 4096 bytes including NULs | Public ABI and launch validation |
| Executable files | 16 MiB; LOAD pages and stack still share the 16 MiB process budget | ELF loader |
| Process handles | 32 including standard streams | Per-process table; files use slots 3–31 |

Physical RAM or kernel metadata can run out before a policy limit is reached.
The [threading contract](threading.md) gives the per-thread stack and TLS
reservations and their cost on the minimum supported machine.

The [user virtual-memory contract](../sdk/virtual-memory.md) defines dynamic
region ownership, packet validation and quotas. Paging snapshots also report
private-space metadata payload bytes, live region counts and per-space directory ownership; these
are separate from committed user pages and shared kernel tables.
Callers must handle allocation failure without changing existing ownership.

## Ownership table

| Resource | Owner | Release rule |
| --- | --- | --- |
| Kernel image, boot stack, and Multiboot data | Kernel reservation | Never released |
| Kernel directory and identity tables | Kernel paging | Retained for kernel lifetime |
| Dynamic shared kernel table | Kernel paging | Remove from every space, reload active CR3, then free when empty |
| Heap data frame | Kernel heap | Stays mapped for reuse even after blocks are freed |
| Heap metadata block | Allocating subsystem | Release with `kfree` after removing references |
| Private directory and paging metadata | Address space, then task/process after transfer | Destroy only while inactive |
| Private user table and data page | Address space | Release explicitly or during inactive-space destruction |
| Guarded worker stack | Task/process record | Unmap and free only after switching away |
| Idle and double-fault stacks | Task system | Retained for kernel lifetime |
| Task/process record | Fixed registry | Clear only after every owned resource is detached |
| Shared kernel-table reference | Borrowing address space | Never frees the referenced kernel table |
| FAT caches | FAT16 | Release on unmount |
| Filesystem reference and backend pin | Open object or working-directory context | Close before removal, replacement, or unmount |

An alias does not transfer ownership. `paging_unmap_page` removes a virtual
mapping but does not free the returned data frame. The component that allocated
that frame remains responsible for it.

## Process publication and cleanup

A process address space is built while it is inactive and owned by the caller.
The [ELF loader](executable-loading.md) validates a bounded header snapshot and
argument packet, streams file-backed segments, maps program and stack pages,
and returns that private space with a
trusted CPU frame. Everything must be complete before `task_create_process` is
called.

On successful publication, ownership of the space moves to the process record.
On failure, the caller keeps the space and tears it down. Publication acquires
a kernel stack and clones the creator's working-directory reference. Failure
rolls back both internally.

The process resource record owns the address space, handles, and directory
reference. Its initial thread owns the guarded kernel stack and saved CPU
context. Construction holds off scheduling while these private records are
prepared, then publishes both with interrupts disabled. Page diagnostics combine
the process-owned address-space pages and thread-owned stack pages once each.

Exit closes file handles in task context with IRQs enabled, then changes state
and switches to a surviving context before page reclamation. The
reaper may then destroy the inactive CR3, user pages and tables, guarded kernel
stack, working-directory reference, and record. Never free the active directory,
the executing stack, or a structure still referenced by another owner.

## Rules to preserve

- Keep shared kernel mappings supervisor-only in every directory.
- Zero a private user frame before publishing its PTE.
- Validate a whole range before copying any user byte.
- Roll back only resources acquired by the failed operation.
- Do not count borrowed kernel tables as private address-space ownership.
- Invalidate or reload translations before reusing an unmapped frame.
- Keep accounting in the owner record so `diag` can explain every live page.

See [Memory management](memory.md) for the allocator and paging APIs and
[Kernel tasks](tasks.md) for stack and process lifetimes.
