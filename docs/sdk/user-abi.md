# User ABI and ELF programs

rum builds freestanding i386 user executables with a separate startup, runtime,
linker script, and public include tree. The kernel validates and maps stripped
ELF files from the root FAT16 volume, constructs their initial stacks, enters the
prepared process in ring 3, recovers user faults, and serves ABI version 1
through the production syscall dispatcher. The normal shell launches one
foreground process with `run`, waits for its result, and reclaims its complete
address space and kernel task state before restoring the prompt.

## Building user programs

```sh
make user
```

PowerShell users can run:

```powershell
./rum.ps1 user
```

The build produces:

| Path | Purpose |
| --- | --- |
| `build/user/debug/<name>.elf` | Symbol-rich executable for GDB and `addr2line` |
| `build/user/debug/<name>.map` | Linker map |
| `build/user/system/<name>.elf` | Stripped, validated runtime asset |
| `build/user/include/rum/abi/` | Generated public headers only |

Private kernel headers are deliberately absent from the user include tree.
The canonical public headers live in `sdk/include/rum/`; startup and runtime
sources live in `sdk/lib/`, and the linker source is `sdk/linker/user.ld`.
The userspace-only C subset headers live in `sdk/include/c/`; see the
[application runtime](application-runtime.md) for allocation, stdio, formatting,
timing and error behavior.
The processed linker script is generated at `build/sdk/linker/user.ld`.
User code links with `-nostdlib`, rum's startup and syscall wrappers, and target
`libgcc`; it does not link a host C library or any kernel object.

## Adding a program

1. Add `system/apps/name/main.c` with a normal
   `int main(int argc, char **argv)` entry.
2. Include `<rum/user.h>` for the supported runtime calls.
3. Add `name` to `APP_PROGRAMS` in `mk/user.mk`.
4. Run `make user` and fix any compiler or ELF-validator error.
5. Debug with the ELF under `build/user/debug/`, not the stripped asset.
6. Prepare a new system disk to install it, or back up an existing disk and
   copy the stripped ELF into `/APPS` with host FAT tools while the VM is stopped.
   System updates to `/RUM` use [trusted recovery installation](../kernel/system-authority.md).

System commands use `system/commands/name.c` and `SYSTEM_COMMANDS`. SDK examples
use `sdk/examples/name.c` and `SDK_EXAMPLES`. The shell has its own entry at
`system/shell/main.c`. These lists form the explicit system-disk program manifest;
placing a source file in a directory does not install an executable by itself.

A minimal program looks like this:

```c
#include <rum/user.h>

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    static const char text[] = "hello from userspace\n";
    return rum_write(RUM_STDOUT, text, sizeof text - 1) < 0;
}
```

`write` may complete partially. Production programs should loop until all bytes
are written or an error is returned; `sdk/examples/hello.c` shows the complete
pattern.

## Launching a program

At the rum prompt, use a build name or a full path:

```text
> run hello first second
Hello from rum userspace!
Program exited with status 0.

> run nonzero
Program exited with status -37.
```

The shell treats unquoted spaces and tabs as argument separators. It supports
single/double quotes, backslash escapes and empty arguments; see
[shell syntax](../guides/shell.md#quotes-and-arguments). Programs receive decoded `argv`
without reparsing the source line. The typed program name becomes `argv[0]`. Bare names resolve
in `/rum` first, then the working directory; paths containing `/` use the working directory or absolute root.
If the exact filename is absent, the loader tries `.elf`.

Only one active foreground child is supported. A child can launch its own
foreground child through [process syscalls](process-syscalls.md). Its parent sleeps on a process-exit
event while the child owns console input. Normal exit preserves the full signed
status. A user exception preserves a detailed record inside the kernel; public
results expose only the exception vector. Ctrl+C records a cancellation request; a blocking child
is woken, and a CPU-bound child observes the request on the next timer or
keyboard return before ring 3 resumes. Every outcome switches away from the
child before releasing its user pages, private tables, directory, guarded
kernel stack, and task record.

## Loading an executable

`make user` builds stripped executables in `build/user/system/` and writes the
installation manifest. `prepare-disk` installs them in `/RUM` on the FAT16 root.
No user ELF is linked into the kernel or loaded as a boot module. Symbol-rich
ELFs and linker maps stay under `build/user/debug/`.

The common filesystem loader reads executable headers and validated LOAD spans
in chunks of at most 512 bytes. Test fixtures load byte buffers through the same
implementation. The loader validates the ELF layout and argument packet before
creating an address space. It then allocates distinct zeroed pages
for each LOAD segment, copies only file-backed bytes, applies final read/write
permissions, maps the fixed 64 KiB stack, and builds `argc`, `argv`, and an empty
`envp` at a 16-byte-aligned ESP.

On success, the returned `struct task_process` is complete but unpublished. The
caller transfers its address space to `task_create_process`; if publication is
not attempted or fails, the caller must destroy the space. A load failure leaves
the output empty and rolls back its directory, page tables, and user pages.

## Syscall convention

ABI version 1 uses `int 0x80`:

| Register | Meaning |
| --- | --- |
| EAX | Syscall number on entry; signed result on return |
| EBX | First argument |
| ECX | Second argument |
| EDX | Third argument |

Every general register except EAX is preserved by the kernel return contract.
Flags are unspecified. The user C primitive also preserves the usual i386
callee-saved registers.

| Number | Interface | Arguments | Result |
| --- | --- | --- | --- |
| 0 | `rum_exit(status)` | Signed exit status | Does not return |
| 1 | `rum_read(handle, buffer, capacity)` | Writable user buffer | Bytes read |
| 2 | `rum_write(handle, buffer, bytes)` | Readable user buffer | Bytes written |
| 3 | `rum_getpid()` | None | Positive process ID |
| 4 | `rum_open(path, access, flags)` | Address of versioned open packet | Handle 3–31 |
| 5 | `rum_close(handle)` | Handle | Zero |
| 6 | `rum_seek(handle, displacement, whence, position)` | Handle, in/out seek packet | Zero; position in packet |
| 7 | `rum_readdir(handle, entry)` | Handle, versioned directory-entry packet | One entry or zero at end |
| 8 | `rum_chdir(path)` | NUL-terminated path | Zero |
| 9 | `rum_getcwd(buffer, capacity)` | Writable buffer, capacity | Bytes including NUL |
| 10 | `rum_mkdir(path)` | NUL-terminated path | Zero |
| 11 | `rum_remove(path)` | NUL-terminated path | Zero |
| 12 | `rum_flush(handle)` | Filesystem handle | Zero |
| 13 | `rum_run(path, arguments, result)` | Versioned launch packet | Zero; sanitized child result |
| 14 | `rum_replace(path, data, bytes)` | Versioned whole-file packet | Zero |
| 15 | `rum_console(action)` | Clear selector; retired Snake selector returns ENOSYS | Zero |
| 16 | `rum_command_text(buffer, capacity)` | Exact command argument tail | Bytes including NUL; command child only |
| 17 | `rum_session(action, path)` | Session directory change, exit, recovery or power control | Zero; command child only |
| 18 | `rum_spawn(path, args)` | Versioned nonforeground launch packet | Positive child PID |
| 19 | `rum_wait(pid, flags, result)` | Specific child or any child, optional `RUM_WAIT_NOHANG` | 1 collected; 0 still pending |
| 20 | `rum_terminate(pid, flags)` | Owned child or explicitly delegated shell command authority | Zero when accepted |
| 21 | `rum_yield()` | All arguments zero | Zero after another scheduling turn |
| 22 | `rum_sleep(milliseconds)` | Versioned relative-delay packet; zero yields | Zero when the delay expires |
| 23 | `rum_process_list(entries, capacity, total)` | Bounded user-process snapshot | Copied count and snapshot total |
| 24 | `rum_duplicate(source, target, flags)` | Versioned duplicate packet | Target descriptor |
| 25 | `rum_spawn_with_handles(path, args, maps, count, flags)` | Versioned launch packet and explicit mapping array | Positive child PID |
| 26 | `rum_pipe(request)` | Writable versioned pipe packet with zero input flags/output fields | Zero; separate read/write descriptors and limits |
| 27 | `rum_isatty(handle)` | Descriptor; remaining registers zero | 1 console, 0 other, or negative error |
| 28 | `rum_job_*` | Writable versioned job-control packet; bounded output entries | Job ID, count, completion or zero according to operation; see [jobs](../guides/jobs.md) |
| 29 | `rum_terminal_*` | Writable versioned terminal packet; bounded cell/event buffers | Zero, input count or timeout; see [terminal API](terminal.md) |
| 30 | `rum_stat(path, info)` / `rum_fstat(handle, info)` | Versioned metadata packet and writable information output | Zero; type, size, volume mode and opaque identity |
| 31 | `rum_rename(source, destination, flags)` | Versioned rename packet; optional explicit replacement | Zero; same-backend regular files only |
| 32 | `rum_vm_allocate(request)` | Writable versioned memory packet; zero remaining registers | Zero; selected address and rounded size returned in packet |
| 33 | `rum_vm_release(address, bytes)` | Versioned release packet; zero remaining registers | Zero; exact dynamic region released |
| 34 | `rum_vm_protect(address, bytes, protection)` | Readable versioned protection packet; zero remaining registers | Zero; exact dynamic region permissions updated |
| 35 | `rum_clock(request)` | Writable clock packet | Zero, PIT ticks and frequency in packet |
| 36 | `rum_object_*` | Typed handle request | Zero, requested handle or information |
| 37 | Object I/O | Handle, operation and buffer in an I/O packet | Transfer count or operation result |
| 38 | `rum_process_*` | Process object request | Handle, information or wait result according to operation |
| 39 | `rum_resources(information)` | Writable 80-byte [resource snapshot](resource-diagnostics.md) | Zero, counts for the calling process |
| 40 | `RUM_SYS_THREAD` | Writable 48-byte [thread request](../kernel/threading.md#wire-contract) | Zero, results in packet. Successful worker exit never returns. |
| 41 | `RUM_SYS_SYNC` | Writable 48-byte [synchronization request](../kernel/threading.md#wire-contract) | Zero or `RUM_WAIT_ABANDONED` on success |
| 42 | `rum_thread_resources(counts)` | Writable 40-byte [thread snapshot](resource-diagnostics.md#thread-resources) | Zero, counts for the calling process |

### Starting a worker

Use [the SDK wrappers](application-runtime.md#threads) from `<rum/threads.h>`.
A worker shares its
process's PID, mappings, descriptors, typed handles and current directory.
`RUM_THREAD_SELF` returns its own TID. The initial thread keeps the ELF entry
stack described below. A worker starts with its argument in EAX and an empty
stack. The SDK entry stub arranges the C call and passes the return value to
`RUM_THREAD_EXIT`. Close the returned handle after joining. Calling `rum_exit`
ends the process.

### Buffers and return values

See [User virtual memory](virtual-memory.md) for allocation, region ownership,
page rounding, quotas and cleanup. Protection supports read-only and read/write;
retained syscall buffers exclude release/protection with `EBUSY`.

Handles 0, 1, and 2 are standard input, output, and error. A nonnegative result
means success. A negative result is the negation of a `RUM_E*` value from
`sdk/include/rum/abi/error.h`; these values are rum-specific and do not set a global
`errno`.

Read and write calls may return fewer bytes than requested. A zero-length call
validates the handle, direction and object kind, then returns zero without using
the buffer. Console calls transfer at most 128 bytes; file calls transfer at most
512 bytes. File reads return zero at EOF.

`rum_write` accepts standard output, standard error, and writable file handles.
Both I/O calls verify the complete requested range and every covered user page
before copying a chunk through a kernel buffer. Console code, filesystems and
drivers never receive a raw user pointer.

`rum_read` accepts readable file handles and standard input, and requires a
writable user range. Positive-length standard-input reads require foreground
ownership; nonforeground processes receive `-RUM_EACCES`. If no decoded
character is queued, the foreground caller sleeps on a keyboard-specific
event. The supervised shell also wakes for child completions and receives
`-RUM_EINTR` until it collects them with nonblocking wait. Keyboard IRQs remain
enabled while it waits, PIT ticks continue, and other runnable tasks can execute.
The call returns after copying one or more
available characters, up to its 128-byte limit.

An unsupported number returns `-RUM_ENOSYS`, an invalid or wrong-direction handle returns
`-RUM_EBADF`, and an overflowing, unmapped, supervisor-only, or wrongly
protected buffer returns `-RUM_EFAULT`. These checks return an ABI error rather
than turning bad user input into a kernel fault.

See [Filesystem syscalls](filesystem-syscalls.md) for packet layouts, seek rules,
directory iteration, access modes, partial errors, and working-directory examples.
The original syscall numbers and ABI version remain compatible; filesystem
packets have their own version field.

## Process arguments and initial stack

The launch packet `struct rum_arguments` contains copied bytes, never kernel or
host pointers. Limits are:

- 1–32 arguments, including `argv[0]`.
- 4096 total string bytes, including NUL terminators.
- Tightly packed strings described by offsets from the inline byte array.

At ELF entry, ESP is 16-byte aligned and points to:

```text
argc
argv[0] ... argv[argc - 1]   user addresses of NUL-terminated strings
0                            argv terminator
0                            empty envp
padding and argument strings
```

There is no return address or auxiliary vector. `_start` clears DF and EBP,
extracts argc/argv, aligns the C call stack, and invokes `main`. Returning from
`main` passes the full signed result to `rum_exit`.

The user stack occupies `0xbfff0000`–`0xc0000000`; the preceding page at
`0xbffef000` is always unmapped as a guard.

## Supported ELF format

The validator accepts a deliberately small subset:

- System V, little-endian ELF32.
- `ET_EXEC` for machine i386.
- Static fixed-address segments; no interpreter or dynamic linking.
- At most 16 program headers.
- Load addresses in `0x80000000`–`0xbfc00000`.
- Sorted nonempty LOAD segments with no overlapping pages.
- File size no larger than memory size.
- Entry point inside file-backed executable bytes.
- Separate executable, read-only, and writable pages; writable executable
  segments are rejected.
- No `PT_TLS`, relocation runtime, shared libraries, constructors, or destructors.

The linker places text, constants, and data/BSS on distinct pages and emits a
nonexecutable GNU-stack descriptor with the [v1 TCB flag](../kernel/threading.md#i386-thread-local-storage).
The loader zeroes BSS, segment padding, and
unused stack bytes before publication. i386 non-PAE paging has no NX bit, so
rejecting writable executable input remains a software policy.

Each stripped executable must fit `RUM_ELF_IMAGE_LIMIT` (16 MiB). LOAD pages,
thread stacks and TLS share the 16 MiB committed-memory budget with later heap
allocations. This is independent of FAT16 file sizes and does not reserve RAM.
The debug and stripped ELFs are compared in bounded chunks to ensure stripping
did not change the load image. See [executable loading](../kernel/executable-loading.md)
for complete limits, validation and failure behavior.

## CPU restrictions

User programs are compiled without x87, MMX, SSE, or SSE2. The kernel does not
save extended register state, so instructions that use it fault. Use integer
code and compiler-provided integer helpers from target `libgcc`.

User code cannot access hardware ports or supervisor pages. Initial EFLAGS are
exactly `0x202`: IF is enabled and IOPL, DF, TF, NT, VM, and optional flags are
clear.

## Troubleshooting

- **`run` cannot find a program:** use `ls` to confirm that `<name>.elf` is in the
  `/RUM` directory. Rebuild the program and install it on the disk; rebuilding alone does not update existing images.
- **`run` rejects an existing file:** the file is not a supported static i386 ELF
  or failed the runtime validator. Inspect the symbol-rich build with `readelf`.
- **A read appears to stop the process:** standard input is blocking. Type a
  supported character in the QEMU window or press Ctrl+C; timer interrupts
  continue meanwhile.
- **A write returns less than requested:** loop over the unconsumed bytes. The
  console backend currently copies at most 128 bytes per call.
- **Private kernel headers are missing:** user code may include only
  `sdk/include/rum/user.h` and copied `rum/abi/` headers.
- **The ELF checker rejects a segment:** inspect program headers with
  `i686-elf-readelf -l build/user/debug/name.elf` and check ranges, page overlap,
  alignment, and W+X flags.
- **A symbol is missing from the stripped asset:** use the matching debug ELF for
  symbols; stripping is intentional.
- **A floating-point operation faults:** extended CPU state is unsupported; keep
  the program integer-only.

Run `make test-user` after changing the public ABI, linker script, startup,
runtime, or ELF rules. Run `make test` after changing the kernel loader,
CPU entry/return, or syscall assembly.

## Reference

- [System V ELF program headers](https://gabi.xinuos.com/elf/07-pheader.html)
