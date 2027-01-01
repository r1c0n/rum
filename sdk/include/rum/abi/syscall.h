#ifndef RUM_ABI_SYSCALL_H
#define RUM_ABI_SYSCALL_H

#include <rum/abi/types.h>

#define RUM_ABI_VERSION 1
#define RUM_SYSCALL_VECTOR 0x80

/* EAX = number/result; EBX, ECX, EDX = up to three 32-bit arguments.
   Return preserves every general register except EAX. Flags are unspecified.
   The kernel validates all handles and user pointers before using them. */
#define RUM_SYS_EXIT   0 /* EBX: signed exit status; does not return. */
#define RUM_SYS_READ   1 /* EBX: handle, ECX: address, EDX: byte capacity. */
#define RUM_SYS_WRITE  2 /* EBX: handle, ECX: address, EDX: byte count. */
#define RUM_SYS_GETPID 3 /* No arguments; returns a positive process ID. */
#define RUM_SYS_OPEN    4 /* ebx: rum_open_request address; returns handle */
#define RUM_SYS_CLOSE   5 /* ebx: handle */
#define RUM_SYS_SEEK    6 /* ebx: handle, ecx: in/out rum_seek_request */
#define RUM_SYS_READDIR 7 /* ebx: handle, ecx: in/out rum_directory_entry */
#define RUM_SYS_CHDIR   8 /* ebx: NUL-terminated path */
#define RUM_SYS_GETCWD  9 /* ebx: writable buffer, ecx: capacity; bytes incl NUL */
#define RUM_SYS_MKDIR  10 /* ebx: NUL-terminated path */
#define RUM_SYS_REMOVE 11 /* ebx: NUL-terminated path; open identities are busy */
#define RUM_SYS_FLUSH  12 /* ebx: filesystem handle */
#define RUM_SYS_RUN    13 /* ebx: rum_run_request; wait/reap before returning */
#define RUM_SYS_REPLACE 14 /* ebx: rum_replace_request */
#define RUM_SYS_CONSOLE 15 /* ebx: RUM_CONSOLE_* operation */
#define RUM_SYS_COMMAND_TEXT 16 /* ebx: buffer, ecx: capacity; command child only */
#define RUM_SYS_SESSION 17 /* ebx: RUM_SESSION_*, ecx: path for CHDIR, edx: zero */
#define RUM_SYS_SPAWN 18 /* ebx: rum_spawn_request; returns positive child PID */
#define RUM_SYS_WAIT 19 /* ebx: rum_wait_request; 1 completed, 0 NOHANG pending */
#define RUM_SYS_TERMINATE 20 /* ebx: rum_terminate_request; request cancellation */
#define RUM_SYS_YIELD 21 /* No arguments; voluntarily give up the current turn. */
#define RUM_SYS_SLEEP 22 /* ebx: rum_sleep_request; zero after the delay. */
#define RUM_SYS_PROCESS_LIST 23 /* ebx: in/out rum_process_list_request */
#define RUM_SYS_DUPLICATE 24 /* ebx: rum_duplicate_request; returns target descriptor */
#define RUM_SYS_SPAWN_MAPPED 25 /* ebx: rum_spawn_mapped_request; returns child PID */
#define RUM_SYS_PIPE 26 /* ebx: in/out rum_pipe_request; zero on success */
#define RUM_SYS_ISATTY 27 /* ebx: descriptor; 1 console, 0 other, or negative error */
#define RUM_SYS_JOB 28 /* ebx: in/out rum_job_request; other arguments zero */
#define RUM_SYS_TERMINAL 29 /* ebx: in/out rum_terminal_request; other args zero */
#define RUM_SYS_STAT 30 /* ebx: rum_stat_request; output rum_file_information */
#define RUM_SYS_RENAME 31 /* ebx: rum_rename_request; regular files only */
#define RUM_SYS_VM_ALLOCATE 32 /* ebx: in/out rum_vm_allocate_request; other args zero */
#define RUM_SYS_VM_RELEASE 33 /* ebx: rum_vm_release_request; other args zero */
#define RUM_SYS_VM_PROTECT 34 /* ebx: rum_vm_protect_request; other args zero */
#define RUM_SYS_CLOCK 35 /* ebx: in/out rum_clock_request; other arguments zero */
#define RUM_SYS_OBJECT 36 /* ebx: in/out rum_object_request; other args zero */
#define RUM_SYS_OBJECT_IO 37 /* ebx: rum_object_io_request; other args zero */
#define RUM_SYS_PROCESS_OBJECT 38 /* ebx: rum_process_object_request; other args zero */
#define RUM_SYS_RESOURCES 39 /* ebx: in/out rum_resource_information; other args zero */
#define RUM_SYS_THREAD 40 /* ebx: in/out rum_thread_request; other arguments zero */
#define RUM_SYS_SYNC 41 /* ebx: in/out rum_sync_request; other arguments zero */
#define RUM_SYS_THREAD_RESOURCES 42 /* ebx: in/out rum_thread_resources; other args zero */
#define RUM_SYS_COUNT  43
#define RUM_ABI_PID_MAX 0x7FFFFFFF /* Positive IDs fit the signed result type. */

#define RUM_STDIN  0
#define RUM_STDOUT 1
#define RUM_STDERR 2

#endif
