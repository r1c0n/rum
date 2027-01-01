#ifndef RUM_TASK_H
#define RUM_TASK_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <rum/interrupts.h>
#include <rum/paging.h>
#include <rum/process_limits.h>
#include <rum/session.h>
#include <rum/object_handle.h>

#define RUM_TASK_CAPACITY (RUM_SYSTEM_THREAD_LIMIT + 2u)
/* Five 100 Hz PIT ticks: nominally 50 ms; synchronous kernel work may delay it. */
#define TASK_TIME_SLICE_TICKS 5u

typedef uint32_t task_id;
struct fs_context;
struct process_handles;
struct rum_process_object_request;
struct rum_process_object_information;
struct rum_thread_request;
struct rum_thread_resources;
enum task_state { TASK_UNUSED, TASK_RUNNABLE, TASK_RUNNING, TASK_BLOCKED, TASK_EXITED };
enum task_kind { TASK_KERNEL, TASK_PROCESS };
enum task_termination {
    TASK_TERMINATION_NONE,
    TASK_TERMINATION_EXIT,
    TASK_TERMINATION_FAULT,
    TASK_TERMINATION_CANCELLED,
};
struct task_event { volatile uint32_t sequence; };
struct task_wait_queue { struct task *head, *tail; };
enum task_wait_result { TASK_WAIT_EVENT, TASK_WAIT_TIMEOUT, TASK_WAIT_CANCELLED, TASK_WAIT_INVALID,
                        TASK_WAIT_ABANDONED };
struct task_resources {
    uint32_t kernel_stack_pages, directory_pages, user_table_pages, user_pages;
};
struct task_fault {
    uint32_t vector, error, address, instruction, stack;
};
struct task_information {
    task_id id;
    rum_pid_t process_id;
    task_id parent;
    enum task_kind kind;
    enum task_state state;
    uint32_t stack_slot, stack_base, stack_top, saved_stack, directory;
    struct exception_user_frame user_frame;
    enum task_termination termination;
    rum_result_t exit_status;
    struct task_fault fault;
    struct task_resources resources;
    bool cancellation_requested;
    bool owns_space, owns_stack;
};

/* A trusted kernel producer supplies a completely mapped address space and
   initial user frame. Ownership transfers only when publication succeeds. */
struct task_process {
    struct fs_context *initial_directory; /* Optional pin, moved only on publication. */
    struct paging_space *space;
    struct exception_user_frame user_frame;
    char name[RUM_PROCESS_NAME_CAPACITY];
    /* Optional private descriptor table, moved only after successful
       publication. Failure leaves it owned by the trusted producer. */
    struct process_handles *initial_handles;
    /* Optional trusted object table, moved on publication. Otherwise inherit
       only explicitly inheritable entries from the current process. */
    struct object_handles *initial_objects;
};

struct task_snapshot {
    task_id current;
    uint32_t count, processes, states[TASK_EXITED + 1];
    uint32_t stack_pages, emergency_stack_pages, directory_pages;
    uint32_t user_table_pages, user_pages;
    uint32_t created, exited, reaped, switches;
    uint32_t event_waiters, deadline_waiters;
    uint32_t live_user_threads, blocked_user_threads;
    struct console_statistics console;
    struct task_information tasks[RUM_TASK_CAPACITY];
};

/* Once, on the boot stack after paging/heap. Registers boot and idle contexts. */
bool task_initialize(void);
/* Foreground with IF enabled. NULL space borrows the kernel directory.
   A registered inactive private space transfers ownership only on success.
   Kernel entries return normally to exit and remain cooperatively scheduled. */
task_id task_create(void (*entry)(void *), void *argument, struct paging_space *owned_space);
task_id task_create_process(const struct task_process *process);
/* Foreground context; precise preflight error for ID exhaustion, limit and
   foreground ownership. Creation still rechecks before publication. */
rum_result_t task_process_creation_status(bool foreground);
/* Atomically publishes membership and transfers the referenced console owner. */
task_id task_create_foreground_process(const struct task_process *process);
/* Kernel supervisor: publish the root shell and its protected role together. */
task_id task_create_shell_process(const struct task_process *process);
/* Compatibility marker for trusted fixtures before first execution. Production
   supervisors use task_create_shell_process to publish the role atomically. */
bool task_mark_foreground_shell(task_id);
bool task_current_is_shell(void);
bool task_mark_shell_command(task_id, const char *text);
const char *task_current_command_text(void);
rum_result_t task_session_control(unsigned action, const char *path);
/* Called only after a syscall has released temporary buffers/child resources. */
void task_exit_shell_if_requested(void);
task_id task_current_id(void);
task_id task_current_member_id(void);
bool task_stack_in_region(const struct paging_space *, uint32_t caller_sp, uint32_t address, uint32_t bytes);
bool task_current_is_process(void);
rum_result_t task_thread_request(struct rum_thread_request *);
rum_result_t task_thread_resources(struct rum_thread_resources *);
void task_record_user_entry(const struct exception_frame *);
void task_pin_user_range(const struct paging_space *, uint32_t address, size_t bytes);
/* One mapping lease per in-flight syscall/thread; survives blocking and is
   released by termination if the syscall never returns. Begin requires IF. */
bool task_user_buffers_begin(void);
bool task_user_buffers_end(void);
/* Transfer an acquired OPERATION reference to this syscall/thread. Normal
   completion or termination releases it exactly once, before closing tables. */
bool task_io_begin(struct kernel_object *);
bool task_io_end(void);
rum_pid_t task_current_process_id(void);
struct paging_space *task_current_process_space(void);
/* Each boot/worker/process context owns a directory reference inherited at
   creation. Foreground only; idle has no working directory. */
struct fs_context *task_current_filesystem(void);
struct process_handles *task_current_handles(void);
struct object_handles *task_current_objects(void);
/* IRQ-safe count only; filesystem references are never followed here. */
unsigned task_handle_count(task_id);
/* Bounded, IRQ-safe copy. False for idle, unknown IDs or insufficient capacity. */
bool task_working_directory(task_id id, char *buffer, size_t capacity);
bool task_query(task_id id, struct task_information *information);
/* Bounded, allocation-free and IRQ-safe. Copies one consistent registry view;
   false before initialization (with a zeroed result) or for a NULL result. */
bool task_snapshot_read(struct task_snapshot *snapshot);
uint32_t task_process_list(struct rum_process_entry *, uint32_t capacity, uint32_t *total);
/* Initial-shell input waits also observe child completion. IRQ notification
   wakes only a shell currently owning the console, never unrelated waiters. */
struct task_event *task_shell_input_event(void);
void task_notify_shell_input(void);
void task_notify_console_loss(task_id member);
bool task_shell_has_completion(void);
/* Nestable, thread-owned nonblocking scopes. A successful hold must be released
   by the same thread. No yield, wait, exit, or user return is legal inside one.
   Reject IRQ/idle/uninitialized callers; preserve the caller's interrupt flag. */
bool task_switch_hold(void);
bool task_switch_release(void);
/* Task context with IF set, outside switch holds and synchronous FS/block
   operations. Final object destruction may block and requires this context. */
bool task_blocking_allowed(void);
/* Also refuse held scopes and active synchronous filesystem/block operations. */
bool task_yield(void); /* Refuses IRQ context and callers with IF clear. */
rum_result_t task_sleep(uint32_t milliseconds); /* Cancellable; zero yields. */
_Noreturn void task_exit(void); /* Only worker tasks; equivalent to status zero. */
_Noreturn void task_exit_with_status(rum_result_t status); /* IF may be clear. */
/* Only a CPL-3 exception belonging to the running process may use this path. */
_Noreturn void task_exit_from_user_fault(const struct exception_frame *frame,
                                         uint32_t fault_address);
/* Foreground process lifetime. Only a process's parent can register, wait for,
   clear, or reap it. Cancellation is IRQ-safe and becomes termination only at
   a trusted kernel boundary before returning to user mode. */
bool task_foreground_end(task_id id);
bool task_cancel_foreground(void);
bool task_current_cancelled(void);
bool task_current_owns_console(void);
uint32_t task_console_owner_id(void); /* Current input lease; kernel identity only. */
rum_result_t task_pipeline_status(void);
bool task_join_pipeline(task_id);
struct rum_job_request;
struct rum_job_entry;
rum_result_t task_job_spawn_status(void);
bool task_join_job(task_id);
rum_result_t task_job_operation(struct rum_job_request *, const char *, struct rum_job_entry *);
rum_result_t task_request_termination(rum_pid_t id, bool session);
rum_result_t task_process_object_operation(struct rum_process_object_request *, struct rum_process_object_information *);
void task_cancel_current_if_requested(void);
/* PIT handler: mark due sleepers runnable and account a slice. Bounded scan,
   no switch/allocation/reaping and no wakeup of unrelated event waiters. */
void task_timer_tick(uint32_t now);
/* Common assembly return only, IF clear and after IRQ dispatch/EOI. Kernel
   returns do nothing; an outer user frame may cancel or service its slice. */
void task_on_user_return(const struct exception_frame *frame);
bool task_wait_process(task_id id, struct task_information *information);
/* Non-consuming wait: 1 complete, 0 NOHANG pending, or a public negative error.
   PID zero selects any direct child. Copy output before task_collect_child. */
rum_result_t task_wait_child(rum_pid_t id, bool nohang, struct task_information *);
bool task_collect_child(task_id id);
rum_result_t task_claim_child(rum_pid_t id, bool nohang, struct task_information *);
void task_unclaim_child(task_id id);
bool task_reap_process(task_id id);
uint32_t task_reap(void); /* Foreground; only exited, inactive resources. */
/* Boot supervisor only. Wait for adopted groups without collecting owned children. */
bool task_drain_orphans(void);

/* Keep the event alive until all waiters resume. Capture its sequence before
   checking the associated queue/predicate, then wait with that snapshot.
   Signal wakes all waiters; resumed callers must recheck their predicate. */
uint32_t task_event_sequence(const struct task_event *event);
bool task_wait(struct task_event *event, uint32_t observed);
/* Relative ticks in [0, 2^31). NULL event waits only for the deadline. First
   wake wins; cancellation takes priority if already pending on entry/resume.
   EVENT means recheck the predicate; INVALID changes no registration/state. */
enum task_wait_result task_wait_for(struct task_event *event, uint32_t observed, uint32_t ticks);
void task_event_signal(struct task_event *event); /* IRQ-safe; no switch/alloc/free. */
struct task_event *task_work_event(void); /* Timer/keyboard foreground events. */
/* Single-CPU dispatcher protocol. Caller checks task_blocking_allowed() before
   masking interrupts, checks the predicate with IF clear, then parks without
   reopening the interrupt window. Returns with IF clear. A committed grant
   survives later cancellation. Queue storage must be pinned across the wait. */
enum task_wait_result task_queue_wait_locked(struct task_wait_queue *, bool timed, uint32_t ticks);
/* IF clear, including IRQ context. Commit one FIFO grant and detach its timer.
   Returns the selected thread ID or zero if the queue is empty. */
task_id task_queue_grant_locked(struct task_wait_queue *, bool abandoned);
#endif
