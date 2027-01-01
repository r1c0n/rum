#include <assert.h>
#include <stdio.h>
#include <rum/abi/elf.h>
#include <rum/abi/error.h>
#include <rum/abi/layout.h>
#include <rum/abi/memory.h>
#include <rum/abi/process.h>
#include <rum/abi/syscall.h>
#include <rum/abi/time.h>
#include <rum/abi/object.h>
#include <rum/abi/process-object.h>
#include <rum/abi/resources.h>
#include <rum/abi/thread.h>
#include <rum/abi/tls.h>
#include <rum/process_limits.h>

int main(void)
{
    _Static_assert(RUM_SYS_EXIT == 0 && RUM_SYS_READ == 1 && RUM_SYS_WRITE == 2 && RUM_SYS_GETPID == 3,
                   "preserve the original syscall numbers");
    _Static_assert(RUM_SYS_RESOURCES == 39 && sizeof(struct rum_resource_information) == 80 &&
                   RUM_RESOURCE_TYPE_COUNT == 8, "preserve released resource diagnostics");
    _Static_assert(RUM_OBJECT_THREAD > RUM_OBJECT_PROCESS && !(RUM_RIGHT_PROCESS & RUM_RIGHT_SIGNAL) &&
                   !(RUM_RIGHT_THREAD & (RUM_RIGHT_TERMINATE | RUM_RIGHT_SIGNAL)),
                   "thread reservations do not widen existing grants");
    assert(RUM_ABI_PROGRAM_BASE == RUM_USER_BASE &&
           RUM_ABI_PROGRAM_END == RUM_USER_PROGRAM_END &&
           RUM_ABI_STACK_BASE == RUM_USER_STACK_BASE &&
           RUM_ABI_STACK_TOP == RUM_USER_STACK_TOP &&
           RUM_ABI_PAGE_SIZE == RUM_PAGE_SIZE &&
           RUM_ABI_STACK_ALIGNMENT == RUM_STACK_ALIGNMENT);
    assert(RUM_PROCESS_ARGUMENT_LIMIT == RUM_ABI_ARGUMENT_LIMIT &&
           RUM_PROCESS_ARGUMENT_BYTES == RUM_ABI_ARGUMENT_BYTES);
    size_t largest_stack = (RUM_ABI_ARGUMENT_LIMIT + RUM_ABI_STACK_FIXED_WORDS) *
                          sizeof(rum_address_t) + RUM_ABI_ARGUMENT_BYTES +
                          RUM_ABI_STACK_ALIGNMENT - 1;
    assert(largest_stack < RUM_ABI_STACK_SIZE);
    const unsigned numbers[] = {RUM_SYS_EXIT, RUM_SYS_READ, RUM_SYS_WRITE, RUM_SYS_GETPID,
        RUM_SYS_OPEN, RUM_SYS_CLOSE, RUM_SYS_SEEK, RUM_SYS_READDIR, RUM_SYS_CHDIR,
        RUM_SYS_GETCWD, RUM_SYS_MKDIR, RUM_SYS_REMOVE, RUM_SYS_FLUSH,
        RUM_SYS_RUN, RUM_SYS_REPLACE, RUM_SYS_CONSOLE, RUM_SYS_COMMAND_TEXT, RUM_SYS_SESSION,
        RUM_SYS_SPAWN, RUM_SYS_WAIT, RUM_SYS_TERMINATE, RUM_SYS_YIELD, RUM_SYS_SLEEP, RUM_SYS_PROCESS_LIST,
        RUM_SYS_DUPLICATE, RUM_SYS_SPAWN_MAPPED, RUM_SYS_PIPE, RUM_SYS_ISATTY, RUM_SYS_JOB, RUM_SYS_TERMINAL,
        RUM_SYS_STAT, RUM_SYS_RENAME, RUM_SYS_VM_ALLOCATE, RUM_SYS_VM_RELEASE, RUM_SYS_VM_PROTECT, RUM_SYS_CLOCK,
        RUM_SYS_OBJECT, RUM_SYS_OBJECT_IO, RUM_SYS_PROCESS_OBJECT, RUM_SYS_RESOURCES, RUM_SYS_THREAD,
        RUM_SYS_SYNC, RUM_SYS_THREAD_RESOURCES};
    _Static_assert(sizeof numbers / sizeof numbers[0] == RUM_SYS_COUNT, "complete syscall list");
    for (unsigned i = 0; i < RUM_SYS_COUNT; ++i) {
        assert(numbers[i] == i); /* Existing call numbers are append-only. */
        for (unsigned j = 0; j < i; ++j) assert(numbers[i] != numbers[j]);
    }
    rum_result_t error = -RUM_EFAULT;
    assert(error < 0 && (uint32_t)error == 0xFFFFFFFEu);
    assert((rum_result_t)RUM_ABI_PID_MAX > 0);
    assert(sizeof(struct rum_arguments) == 4232 && sizeof(struct rum_elf_header) == 52);
    puts("PASS: fixed-width user ABI, shared layout/limits and maximum argument stack");
    return 0;
}
