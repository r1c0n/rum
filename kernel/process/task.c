#include <rum/context.h>
#include <rum/cpu_policy.h>
#include <rum/abi/thread.h>
#include <rum/abi/tls.h>
#include <rum/heap.h>
#include <rum/block.h>
#include <rum/cpu.h>
#include <rum/fs.h>
#include <rum/fs_policy.h>
#include <rum/gdt.h>
#include <rum/handles.h>
#include <rum/interrupts.h>
#include <rum/abi/syscall.h>
#include <rum/abi/error.h>
#include <rum/memory.h>
#include <rum/process_limits.h>
#include <rum/task.h>
#include <rum/session.h>
#include <rum/jobs.h>
#include <rum/sync.h>
#include <rum/terminal_session.h>
#include <rum/process_reference.h>
#include <rum/keyboard.h>
#include <rum/timer.h>

#define IF 0x200u
#define STACK_PAGES (RUM_KERNEL_STACK_SIZE / RUM_PAGE_SIZE)
#define BOOT 0u
#define IDLE 1u
#define TASK_SLOTS RUM_TASK_CAPACITY
#define EMERGENCY_STACK_SLOT (RUM_KERNEL_STACK_SLOTS - 1u)

/* Kernel workers use private process containers with PID zero. */
struct process_state {
    task_id leader, foreground_waiter, collector;
    struct process_reference *reference;
    rum_pid_t process_id;
    task_id parent;
    enum task_kind kind;
    struct paging_space *space;
    bool owns_space;
    enum task_termination termination;
    rum_result_t exit_status;
    struct task_fault fault;
    struct fs_context filesystem;
    struct process_handles handles;
    struct object_handles objects;
    bool orphaned;
    /* A slot stays occupied until both stacks and TLS have been reclaimed.
       Only the initial thread can wait here and finalize the process. */
    unsigned worker_slots, retired_stacks;
    struct task *drain_waiter;
    struct task_event children_event;
    struct task_event console_event;
    char name[RUM_PROCESS_NAME_CAPACITY];
    struct console_member console;
    char command_text[RUM_COMMAND_TEXT_CAPACITY];
    bool command_has_text;
};

struct thread_result {
    struct kernel_object object;
    struct task_wait_queue waiters;
    struct task *worker;
    task_id tid;
    rum_result_t status;
};

struct task {
    task_id id;
    enum task_state state;
    uint32_t stack, stack_slot, stack_base, stack_top, stack_pages;
    uint32_t switch_holds;
    uint32_t slice_ticks;
    bool reschedule;
    bool user_buffers_held;
    bool retiring;
    unsigned user_slot, pinned_stacks;
    struct thread_result *completion; /* Weak, cleared by the last handle/operation. */
    struct kernel_object *io_object;
    void (*entry)(void *);
    void *argument;
    struct exception_user_frame user_frame;
    struct task_event *waiting;
    struct task_wait_queue *wait_queue;
    struct task *wait_prev, *wait_next;
    uint32_t deadline;
    bool deadline_active;
    enum task_wait_result wake_reason;
    struct process_state *process;
};
static struct process_state processes[RUM_PROCESS_LIMIT + 2u];
static struct task tasks[TASK_SLOTS];
_Static_assert(sizeof(struct task) <= 256 && sizeof(struct process_state) <= RUM_PAGE_SIZE,
               "recheck the minimum-RAM thread and process record budget");
static struct task *current;
static task_id next_id = 3;
static rum_pid_t next_process_id = 1;
static bool ready;
static uint32_t created, exited, reaped, switches;
static struct task_event work_event;
/* Debug symbols also let QEMU checks audit the actual stack owners. */
volatile uint32_t task_idle_stack_base, task_emergency_stack_base, task_current_stack_top;
extern const char __boot_stack_bottom[], __boot_stack_top[];
static _Noreturn void start_task(void);
static _Noreturn void idle_loop(void *argument);
static void reap_retired_stacks(void);
/* Trust comes from the kernel's execution container, not an ELF name, path,
   inherited handle or public request flag. All user processes have the same
   system-write ceiling, including the explicitly marked initial shell. */
static bool system_authority(void)
{
    return !irq_in_handler() && (!ready || (current && current->process->kind == TASK_KERNEL));
}
static bool block_authority(void)
{
    return system_authority() || (!irq_in_handler() && fs_operation_active());
}

static void clear_wait(struct task *task)
{
    if (task->wait_queue) {
        if (task->wait_prev) task->wait_prev->wait_next = task->wait_next;
        else task->wait_queue->head = task->wait_next;
        if (task->wait_next) task->wait_next->wait_prev = task->wait_prev;
        else task->wait_queue->tail = task->wait_prev;
        task->wait_queue = NULL;
        task->wait_prev = task->wait_next = NULL;
    }
    task->waiting = NULL;
    task->deadline_active = false;
    task->deadline = 0;
}

/* IF clear; no allocation, destruction or context switch. */
static void wake_task(struct task *task, enum task_wait_result reason)
{
    clear_wait(task);
    task->wake_reason = reason;
    task->state = TASK_RUNNABLE;
}

/* IF clear. The first decision closes admission and detaches cancellable
   waits. It never releases a reference owned by another kernel continuation.
   A later request cannot overwrite the result or wake the private drain wait. */
static bool stop_group_locked(struct process_state *owner, enum task_termination why,
                              rum_result_t status)
{
    if (owner->termination != TASK_TERMINATION_NONE) return false;
    owner->termination = why;
    owner->exit_status = status;
    if (owner->kind == TASK_PROCESS) {
        console_cancel_member(&owner->console);
        for (unsigned i = 2; i < TASK_SLOTS; ++i)
            if (tasks[i].process == owner && tasks[i].state == TASK_BLOCKED)
                wake_task(&tasks[i], TASK_WAIT_CANCELLED);
    }
    return true;
}

static void request_cancellation(struct task *target)
{
    (void)stop_group_locked(target->process, TASK_TERMINATION_CANCELLED, 0);
}

/* Caller publishes only with interrupts disabled, after construction completes. */
static void publish(struct task *slot, const struct task *prepared)
{
    if (cpu_interrupt_save() & IF) cpu_halt();
    for (unsigned i = 1; i < RUM_PROCESS_LIMIT + 2u; ++i) {
        if (processes[i].leader) continue;
        processes[i] = *prepared->process;
        processes[i].leader = prepared->id;
        *slot = *prepared;
        slot->process = &processes[i];
        return;
    }
    cpu_halt(); /* available_slot reserved capacity before publication. */
}

static bool new_stack(struct task *task, uint32_t slot)
{
    if (!paging_kernel_stack_allocate(slot)) return false;
    task->stack_slot = slot;
    task->stack_base = RUM_KERNEL_STACK_SLOT_BASE(slot);
    task->stack_top = RUM_KERNEL_STACK_SLOT_TOP(slot);
    task->stack_pages = STACK_PAGES;
    return true;
}

static void prepare_stack(struct task *task)
{
    struct kernel_context *context = (void *)(uintptr_t)(task->stack_top - sizeof *context);
    *context = (struct kernel_context){ .eip = (uintptr_t)start_task, .return_address = (uintptr_t)cpu_halt };
    task->stack = (uintptr_t)context;
}

bool task_initialize(void)
{
    if (ready || irq_in_handler() || !paging_kernel_space() ||
        paging_active_space() != paging_kernel_space()) return false;
    struct process_state idle_process = { .space = paging_kernel_space() };
    struct task idle = { .id = 2, .state = TASK_RUNNABLE,
        .entry = idle_loop, .process = &idle_process };
    if (!new_stack(&idle, 0)) return false;
    if (!paging_kernel_stack_allocate(EMERGENCY_STACK_SLOT)) {
        (void)paging_kernel_stack_release(0);
        return false;
    }
    uint32_t emergency_base = RUM_KERNEL_STACK_SLOT_BASE(EMERGENCY_STACK_SLOT);
    if (!gdt_set_double_fault_stack(RUM_KERNEL_STACK_SLOT_TOP(EMERGENCY_STACK_SLOT),
                                    paging_directory_address(paging_kernel_space()))) {
        (void)paging_kernel_stack_release(EMERGENCY_STACK_SLOT);
        (void)paging_kernel_stack_release(0);
        return false;
    }
    struct fs_context filesystem = {0};
    enum fs_error filesystem_error = fs_initialize() ? fs_context_initialize(&filesystem) : FS_UNAVAILABLE;
    if (filesystem_error != FS_OK && filesystem_error != FS_UNAVAILABLE) {
        (void)paging_kernel_stack_release(EMERGENCY_STACK_SLOT);
        (void)paging_kernel_stack_release(0);
        return false;
    }
    uint32_t saved = cpu_interrupt_save();
    processes[BOOT] = (struct process_state){
        .leader = 1, .space = paging_kernel_space(), .filesystem = filesystem };
    tasks[BOOT] = (struct task){ .id = 1, .state = TASK_RUNNING,
        .stack_base = (uintptr_t)__boot_stack_bottom, .stack_top = (uintptr_t)__boot_stack_top,
        .process = &processes[BOOT] };
    publish(&tasks[IDLE], &idle);
    prepare_stack(&tasks[IDLE]);
    current = &tasks[BOOT];
    if (!gdt_set_kernel_context(current->stack_top,
                                paging_directory_address(current->process->space))) {
        current = NULL;
        memset(tasks, 0, sizeof tasks);
        memset(processes, 0, sizeof processes);
        cpu_interrupt_restore(saved);
        (void)paging_kernel_stack_release(EMERGENCY_STACK_SLOT);
        (void)paging_kernel_stack_release(0);
        (void)fs_context_destroy(&filesystem);
        return false;
    }
    task_idle_stack_base = idle.stack_base;
    task_emergency_stack_base = emergency_base;
    task_current_stack_top = current->stack_top;
    if (!fs_set_authority_policy(system_authority, system_authority) || !block_set_authority_policy(block_authority)) cpu_halt();
    ready = true;
    current->slice_ticks = TASK_TIME_SLICE_TICKS;
    cpu_interrupt_restore(saved);
    return true;
}

/* Call with interrupts disabled. A private space may have exactly one live
   owner, regardless of whether that owner is a kernel task or user process. */
static struct task *available_slot(struct paging_space *space)
{
    unsigned owner = 2;
    while (owner < RUM_PROCESS_LIMIT + 2u && processes[owner].leader) ++owner;
    if (owner == RUM_PROCESS_LIMIT + 2u) return NULL;
    struct task *slot = NULL;
    for (uint32_t i = 2; i < TASK_SLOTS; ++i) {
        if (space && tasks[i].state != TASK_UNUSED && tasks[i].process->space == space) return NULL;
        if (!slot && tasks[i].state == TASK_UNUSED) slot = &tasks[i];
    }
    return slot;
}

/* Keep one registry slot for a foreground control tool when asynchronous
   children fill the pool. Kernel producers retain their existing policy. */
static bool background_capacity(void)
{
    if (current->process->kind != TASK_PROCESS) return true;
    unsigned owners = 0, slots = 0;
    for (unsigned i = 2; i < RUM_PROCESS_LIMIT + 2u; ++i) owners += !processes[i].leader;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) slots += tasks[i].state == TASK_UNUSED;
    return owners > 1 && slots > 1;
}

static bool valid_user_frame(const struct paging_space *space,
                             const struct exception_user_frame *frame)
{
    if (!space || !frame) return false;
    if (frame->core.gs == USER_TLS_SELECTOR(0)) {
        struct rum_tcb tcb;
        uint32_t base;
        if (!thread_tls_base(0, &base) || !paging_user_accessible(space, base, RUM_THREAD_TLS_SIZE, true) ||
            !paging_copy_from_user(space, &tcb, base, sizeof tcb) || tcb.self != base ||
            tcb.version != RUM_TCB_VERSION || tcb.error || tcb.reserved) return false;
    } else if (frame->core.gs != USER_DATA_SELECTOR) return false;
    if (frame->core.fs != USER_DATA_SELECTOR || frame->core.es != USER_DATA_SELECTOR ||
        frame->core.ds != USER_DATA_SELECTOR || frame->core.cs != USER_CODE_SELECTOR ||
        frame->ss != USER_DATA_SELECTOR || frame->core.vector || frame->core.error ||
        frame->core.eflags != IF + 2 || frame->esp % RUM_STACK_ALIGNMENT ||
        !memory_range_contains(RUM_USER_BASE, RUM_USER_PROGRAM_END, frame->core.eip, 1) ||
        !memory_range_contains(RUM_USER_STACK_BASE, RUM_USER_STACK_TOP, frame->esp,
                               RUM_ABI_STACK_FIXED_WORDS * sizeof(uint32_t))) return false;
    return paging_user_accessible(space, frame->core.eip, 1, false) &&
           paging_user_accessible(space, frame->esp,
                                  RUM_ABI_STACK_FIXED_WORDS * sizeof(uint32_t), true);
}

task_id task_create(void (*entry)(void *), void *argument, struct paging_space *owned_space)
{
    if (!ready || !entry || irq_in_handler()) return 0;
    uint32_t saved = cpu_interrupt_save();
    struct paging_space_statistics space = {0};
    bool valid = (saved & IF) && next_id &&
        (!owned_space || (paging_space_stats(owned_space, &space) && !space.kernel &&
                          owned_space != paging_active_space()));
    struct task *slot = valid ? available_slot(owned_space) : NULL;
    cpu_interrupt_restore(saved);
    if (!slot || !task_switch_hold()) return 0;
    /* No other foreground task can run during construction. IRQs only wake
       published tasks; zeroing the stack does not hold the scheduler lock. */
    uint32_t stack_slot = (uint32_t)(slot - tasks) - 1;
    struct process_state owner = { .kind = TASK_KERNEL,
        .space = owned_space ? owned_space : paging_kernel_space(), .owns_space = owned_space != NULL };
    struct task constructed = { .id = next_id, .state = TASK_RUNNABLE,
        .entry = entry, .argument = argument, .process = &owner };
    if (fs_context_clone(&current->process->filesystem, &owner.filesystem) != FS_OK) {
        (void)task_switch_release();
        return 0;
    }
    if (!new_stack(&constructed, stack_slot)) {
        (void)fs_context_destroy(&owner.filesystem);
        (void)task_switch_release();
        return 0;
    }
    saved = cpu_interrupt_save();
    ++next_id;
    prepare_stack(&constructed);
    publish(slot, &constructed);
    task_id id = slot->id;
    ++created;
    cpu_interrupt_restore(saved);
    (void)task_switch_release();
    return id;
}

static void discard_process_construction(struct process_state *owner)
{
    if (object_handles_destroy(&owner->objects) || process_handles_destroy(&owner->handles) ||
        fs_context_destroy(&owner->filesystem) != FS_OK) cpu_halt();
}
static task_id create_process(const struct task_process *process, bool make_foreground, bool shell)
{
    if (!ready || !process || irq_in_handler()) return 0;
    uint32_t saved = cpu_interrupt_save();
    struct paging_space_statistics space = {0};
    bool valid = (saved & IF) && !task_current_cancelled() && next_id && next_process_id <= RUM_ABI_PID_MAX &&
        (make_foreground || background_capacity()) &&
        console_can_launch(current->process->kind == TASK_PROCESS ? &current->process->console : NULL, make_foreground) &&
        paging_space_stats(process->space, &space) && !space.kernel &&
        process->space != paging_active_space() && valid_user_frame(process->space, &process->user_frame);
    struct task *slot = valid ? available_slot(process->space) : NULL;
    task_id parent = valid ? current->process->leader : 0;
    cpu_interrupt_restore(saved);
    if (!slot || !process_filesystem_context()) return 0;

    struct process_state owner = { .process_id = next_process_id, .parent = parent,
        .foreground_waiter = make_foreground ? current->id : 0,
        .kind = TASK_PROCESS, .space = process->space, .owns_space = true };
    struct task constructed = { .id = next_id, .state = TASK_RUNNABLE,
        .process = &owner, .user_frame = process->user_frame };
    const char *name = process->name[0] ? process->name : "program";
    for (unsigned i = 0; i < sizeof owner.name - 1 && name[i]; ++i)
        owner.name[i] = (unsigned char)name[i] >= 32 && (unsigned char)name[i] <= 126 ? name[i] : '?';
    if (!process->initial_directory && fs_context_clone(&current->process->filesystem, &owner.filesystem) != FS_OK) {
        return 0;
    }
    if (!process->initial_handles && process_handles_initialize(&owner.handles)) {
        (void)fs_context_destroy(&owner.filesystem);
        return 0;
    }
    /* Default console descriptions are real objects. Construct them before
       the short reservation hold so failure can run their final destructors.
       Recheck the slot/IDs after taking that hold. */
    if (!task_switch_hold()) { discard_process_construction(&owner); return 0; }
    saved = cpu_interrupt_save();
    slot = next_id && next_process_id <= RUM_ABI_PID_MAX ? available_slot(process->space) : NULL;
    owner.process_id = next_process_id; constructed.id = next_id;
    cpu_interrupt_restore(saved);
    if (!slot) { (void)task_switch_release(); discard_process_construction(&owner); return 0; }
    uint32_t stack_slot = (uint32_t)(slot - tasks) - 1;
    if (!process->initial_objects && object_handles_inherit(&owner.objects, &current->process->objects, RUM_RIGHT_MASK)) {
        (void)task_switch_release();
        discard_process_construction(&owner);
        return 0;
    }
    if (!new_stack(&constructed, stack_slot)) {
        (void)task_switch_release();
        discard_process_construction(&owner);
        return 0;
    }

    /* The record becomes visible only after every owned resource and the saved
       kernel context are complete. Failed calls leave the caller's space alone. */
    saved = cpu_interrupt_save();
    struct console_member *parent_console = current->process->kind == TASK_PROCESS ? &current->process->console : NULL;
    /* Ctrl+C can arrive during stack/cwd construction. Recheck under the
       publication lock so cancellation never leaves a half-attached session. */
    if ((!make_foreground && !background_capacity()) ||
        !console_can_launch(parent_console, make_foreground) || task_current_cancelled()) {
        cpu_interrupt_restore(saved);
        (void)paging_kernel_stack_release(stack_slot);
        (void)task_switch_release();
        discard_process_construction(&owner);
        return 0;
    }
    if (process->initial_directory) {
        owner.filesystem = *process->initial_directory;
        *process->initial_directory = (struct fs_context){0};
    }
    if (process->initial_handles) {
        owner.handles = *process->initial_handles;
        *process->initial_handles = (struct process_handles){0};
    }
    if (process->initial_objects) {
        owner.objects = *process->initial_objects;
        *process->initial_objects = (struct object_handles){0};
    }
    ++next_id;
    ++next_process_id;
    prepare_stack(&constructed);
    publish(slot, &constructed);
    task_id id = slot->id;
    if (!console_attach(&slot->process->console, id, parent_console, make_foreground)) cpu_halt();
    if (shell && !console_mark_shell(&slot->process->console)) cpu_halt();
    ++created;
    cpu_interrupt_restore(saved);
    (void)task_switch_release();
    terminal_session_reconcile();
    return id;
}

rum_result_t task_process_creation_status(bool make_foreground)
{
    if (!ready || irq_in_handler()) return -RUM_EBUSY;
    uint32_t saved = cpu_interrupt_save();
    rum_result_t result = !(saved & IF) || current == &tasks[IDLE] ? -RUM_EBUSY :
        task_current_cancelled() ? -RUM_EINTR :
        !next_id || next_process_id > RUM_ABI_PID_MAX ? -RUM_EOVERFLOW :
        !console_can_launch(current->process->kind == TASK_PROCESS ? &current->process->console : NULL, make_foreground) ? -RUM_EBUSY :
        !available_slot(NULL) || (!make_foreground && !background_capacity()) ? -RUM_ENOMEM : 0;
    cpu_interrupt_restore(saved);
    return result;
}

task_id task_create_process(const struct task_process *process)
{
    return create_process(process, false, false);
}

task_id task_create_foreground_process(const struct task_process *process)
{
    return create_process(process, true, false);
}

task_id task_create_shell_process(const struct task_process *process)
{
    if (!ready || irq_in_handler() || current->process->kind != TASK_KERNEL) return 0;
    return create_process(process, true, true);
}

bool task_mark_foreground_shell(task_id id)
{
    if (!ready || !id || irq_in_handler() || current->process->kind != TASK_KERNEL) return false;
    uint32_t saved = cpu_interrupt_save();
    bool marked = false;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].id == id &&
        tasks[i].process->parent == current->process->leader && tasks[i].process->kind == TASK_PROCESS &&
        tasks[i].state == TASK_RUNNABLE) {
        marked = console_mark_shell(&tasks[i].process->console); break;
    }
    cpu_interrupt_restore(saved);
    return marked;
}

bool task_current_is_shell(void)
{
    return task_current_is_process() && console_is_shell(&current->process->console);
}

rum_result_t task_pipeline_status(void)
{
    if (!task_current_is_shell() || !console_pipeline_active(&current->process->console)) return -RUM_EACCES;
    return console_pipeline_cancelled(&current->process->console) ? -RUM_EINTR : 0;
}
bool task_join_pipeline(task_id id)
{
    if (!task_current_is_shell()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool joined = false;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].id == id && tasks[i].state == TASK_RUNNABLE &&
        tasks[i].process->parent == current->process->leader && tasks[i].process->kind == TASK_PROCESS) {
        joined = console_pipeline_join(&current->process->console, &tasks[i].process->console);
        if (joined && console_pipeline_cancelled(&current->process->console)) request_cancellation(&tasks[i]);
        break;
    }
    cpu_interrupt_restore(saved); return joined;
}

rum_result_t task_job_spawn_status(void)
{
    if (!task_current_is_shell()) return -RUM_EACCES;
    struct kernel_job *job = jobs_building(current->process->leader);
    if (!job) return -RUM_EACCES;
    return job->cancelled ? -RUM_EINTR : job->entry.stage_count == RUM_JOB_STAGE_LIMIT ? -RUM_E2BIG : 0;
}
bool task_join_job(task_id id)
{
    if (!task_current_is_shell()) return false;
    uint32_t saved = cpu_interrupt_save();
    struct kernel_job *job = jobs_building(current->process->leader);
    bool joined = false;
    for (unsigned i = 2; job && i < TASK_SLOTS; ++i) if (tasks[i].id == id && tasks[i].state == TASK_RUNNABLE &&
        tasks[i].process->kind == TASK_PROCESS && tasks[i].process->parent == current->process->leader) {
        joined = jobs_join(job, id, tasks[i].process->process_id);
        if (!joined) break;
        tasks[i].process->console.job_id = job->entry.job_id;
        if (job->entry.stage_count == 1 && (job->entry.flags & RUM_JOB_FOREGROUND) &&
            !console_job_input(&current->process->console, job->entry.job_id, &tasks[i].process->console)) cpu_halt();
        if (job->cancelled) request_cancellation(&tasks[i]);
        break;
    }
    cpu_interrupt_restore(saved); return joined;
}

/* IF clear, fixed registry scan; requests never reap an active continuation. */
static void cancel_job_members(struct kernel_job *job)
{
    jobs_cancel(job);
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        struct task *t = &tasks[i];
        if (t->state == TASK_UNUSED || t->state == TASK_EXITED || t->user_slot || t->process->kind != TASK_PROCESS ||
            t->process->console.job_id != job->entry.job_id || t->process->parent != job->owner) continue;
        request_cancellation(t);
    }
}

bool task_mark_shell_command(task_id id, const char *text)
{
    if (!task_current_is_shell() || !id || irq_in_handler()) return false;
    size_t bytes = 0;
    while (text && bytes < RUM_COMMAND_TEXT_CAPACITY && text[bytes]) ++bytes;
    if (bytes == RUM_COMMAND_TEXT_CAPACITY) return false;
    uint32_t saved = cpu_interrupt_save();
    bool marked = false;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].id == id &&
        tasks[i].process->parent == current->process->leader && tasks[i].process->kind == TASK_PROCESS &&
        tasks[i].state == TASK_RUNNABLE) {
        if (!console_grant_command(&current->process->console, &tasks[i].process->console)) break;
        tasks[i].process->command_has_text = text != NULL;
        if (text) memcpy(tasks[i].process->command_text, text, bytes + 1);
        marked = true; break;
    }
    cpu_interrupt_restore(saved);
    return marked;
}

const char *task_current_command_text(void)
{
    return task_current_is_process() && current->process->command_has_text &&
        console_command_shell(&current->process->console) ? current->process->command_text : NULL;
}

rum_result_t task_session_control(unsigned action, const char *path)
{
    if (action == RUM_SESSION_PIPELINE_BEGIN || action == RUM_SESSION_PIPELINE_END) {
        if (!task_current_is_shell()) return -RUM_EACCES;
        if (!process_filesystem_context()) return -RUM_EBUSY;
        return (action == RUM_SESSION_PIPELINE_BEGIN ? console_pipeline_begin(&current->process->console) :
            console_pipeline_end(&current->process->console)) ? 0 : -RUM_EBUSY;
    }
    if (action < RUM_SESSION_CHDIR || action > RUM_SESSION_REBOOT) return -RUM_EINVAL;
    if (!process_filesystem_context()) return -RUM_EBUSY;
    struct console_member *shell = console_command_shell(&current->process->console);
    if (!shell) return -RUM_EACCES;
    struct task *parent = NULL;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].state != TASK_UNUSED &&
        &tasks[i].process->console == shell && tasks[i].id == current->process->parent) parent = &tasks[i];
    if (!parent || !console_is_shell(&parent->process->console) ||
        (parent->state != TASK_BLOCKED && parent->state != TASK_RUNNABLE)) return -RUM_EACCES;
    /* A different child's completion may make the synchronous RUN continuation
       runnable. The command grant, not that transient wait registration, proves
       the shell cannot return to user mode until this direct child ends. */
    if (action == RUM_SESSION_CHDIR) return process_fs_error(fs_context_chdir(&parent->process->filesystem, path));
    return console_request_exit(&current->process->console,
        action == RUM_SESSION_RECOVERY ? RUM_SHELL_RECOVERY_STATUS :
        action == RUM_SESSION_SHUTDOWN ? RUM_SHELL_SHUTDOWN_STATUS :
        action == RUM_SESSION_REBOOT ? RUM_SHELL_REBOOT_STATUS : RUM_SHELL_RESTART_STATUS) ? 0 : -RUM_EACCES;
}

void task_exit_shell_if_requested(void)
{
    int32_t status;
    if (task_current_is_shell() && console_exit_requested(&current->process->console, &status))
        task_exit_with_status(status);
}

task_id task_current_id(void)
{
    return ready ? current->id : 0;
}

bool task_current_is_process(void)
{
    return ready && current && current->process->kind == TASK_PROCESS;
}

void task_record_user_entry(const struct exception_frame *frame)
{
    current->user_frame = *(const struct exception_user_frame *)frame;
    /* A sibling may have switched its ESP off a retired stack. */
    if (current->process->retired_stacks) reap_retired_stacks();
}

void task_pin_user_range(const struct paging_space *space, uint32_t address, size_t bytes)
{
    if (!current || !current->user_buffers_held || current->process->space != space ||
        address + bytes <= RUM_USER_STACK_WINDOW_BASE) return;
    for (unsigned slot = 1; slot < RUM_PROCESS_THREAD_LIMIT; ++slot) {
        uint32_t top;
        thread_stack_top(slot, &top);
        if (address < top && address + bytes > top - RUM_USER_THREAD_STRIDE)
            current->pinned_stacks |= 1u << slot;
    }
}

static bool uses_worker_stack(const struct task *thread, const struct task *worker)
{
    uint32_t top;
    if (!thread_stack_top(worker->user_slot, &top)) cpu_halt();
    return (thread->pinned_stacks & (1u << worker->user_slot)) ||
        (!thread->retiring && thread->user_frame.esp <= top &&
         thread->user_frame.esp > top - RUM_USER_THREAD_STRIDE);
}

task_id task_current_member_id(void)
{
    return task_current_is_process() ? current->process->console.id : 0;
}

bool task_stack_in_region(const struct paging_space *space, uint32_t caller_sp, uint32_t address, uint32_t bytes)
{
    if (caller_sp && caller_sp >= address && caller_sp - address <= bytes) return true;
    uint32_t saved = cpu_interrupt_save();
    bool found = false;
    for (unsigned i = 2; ready && i < TASK_SLOTS; ++i) {
        const struct task *t = &tasks[i];
        if (t == current || t->state == TASK_UNUSED || t->state == TASK_EXITED ||
            t->process->kind != TASK_PROCESS || t->process->space != space) continue;
        uint32_t sp = t->user_frame.esp;
        if (sp >= address && sp - address <= bytes) { found = true; break; }
    }
    cpu_interrupt_restore(saved);
    return found;
}

rum_pid_t task_current_process_id(void)
{
    return task_current_is_process() ? current->process->process_id : 0;
}

struct paging_space *task_current_process_space(void)
{
    return task_current_is_process() ? current->process->space : NULL;
}

struct fs_context *task_current_filesystem(void)
{
    return ready && current && current->process->filesystem.directory && !irq_in_handler() ? &current->process->filesystem : NULL;
}

struct process_handles *task_current_handles(void)
{
    return task_current_is_process() && !irq_in_handler() ? &current->process->handles : NULL;
}

struct object_handles *task_current_objects(void)
{
    return task_current_is_process() && !irq_in_handler() ? &current->process->objects : NULL;
}

unsigned task_handle_count(task_id id)
{
    uint32_t saved = cpu_interrupt_save();
    unsigned count = 0;
    if (ready && id) for (unsigned i = 0; i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && tasks[i].id == id) {
            count = process_handles_count(&tasks[i].process->handles); break;
        }
    cpu_interrupt_restore(saved);
    return count;
}

bool task_working_directory(task_id id, char *buffer, size_t capacity)
{
    if (!ready || !id || !buffer || !capacity) return false;
    uint32_t saved = cpu_interrupt_save();
    bool found = false;
    buffer[0] = 0;
    for (unsigned i = 0; i < TASK_SLOTS; ++i) {
        const struct task *task = &tasks[i];
        if (task->state == TASK_UNUSED || task->id != id || !task->process->filesystem.directory) continue;
        size_t length = 0;
        while (length < FS_PATH_CAPACITY && task->process->filesystem.path[length]) ++length;
        if (length < capacity && length < FS_PATH_CAPACITY) {
            memcpy(buffer, task->process->filesystem.path, length + 1); found = true;
        }
        break;
    }
    cpu_interrupt_restore(saved);
    return found;
}

static struct task_information information(const struct task *task)
{
    struct paging_space_statistics memory = {0};
    bool owns_space = !task->user_slot && task->process->owns_space;
    if (owns_space && !paging_space_stats(task->process->space, &memory)) cpu_halt();
    return (struct task_information){ .id = task->id, .process_id = task->process->process_id,
        .parent = task->process->parent, .kind = task->process->kind, .state = task->state,
        .stack_slot = task->stack_slot, .stack_base = task->stack_base,
        .stack_top = task->stack_top, .saved_stack = task->stack,
        .user_frame = task->user_frame, .termination = task->process->termination,
        .exit_status = task->process->exit_status, .fault = task->process->fault,
        .resources = { .kernel_stack_pages = task->stack_pages,
            .directory_pages = memory.directory_pages,
            .user_table_pages = memory.private_table_pages,
            .user_pages = memory.user_pages },
        .cancellation_requested = task->process->termination == TASK_TERMINATION_CANCELLED,
        .directory = paging_directory_address(task->process->space), .owns_space = owns_space,
        .owns_stack = task != &tasks[BOOT] };
}

bool task_query(task_id id, struct task_information *result)
{
    if (!ready || !id || !result) return false;
    uint32_t saved = cpu_interrupt_save();
    bool found = false;
    for (uint32_t i = 0; i < TASK_SLOTS; ++i) {
        const struct task *task = &tasks[i];
        if (task->state != TASK_UNUSED && task->id == id) {
            *result = information(task);
            found = true;
            break;
        }
    }
    cpu_interrupt_restore(saved);
    return found;
}

static uint32_t process_run_state(const struct process_state *owner)
{
    if (current->process == owner && current->state == TASK_RUNNING) return RUM_PROCESS_RUNNING;
    uint32_t state = RUM_PROCESS_ENDED;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        if (tasks[i].process != owner) continue;
        if (tasks[i].state == TASK_RUNNABLE) return RUM_PROCESS_RUNNABLE;
        if (tasks[i].state == TASK_BLOCKED) state = RUM_PROCESS_WAITING;
    }
    return state;
}

uint32_t task_process_list(struct rum_process_entry *entries, uint32_t capacity, uint32_t *total)
{
    if (!total || capacity > RUM_PROCESS_LIST_LIMIT || (capacity && !entries)) return 0;
    uint32_t saved = cpu_interrupt_save(), count = 0;
    *total = 0;
    if (ready) for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        const struct task *task = &tasks[i];
        if (task->state == TASK_UNUSED || task->process->kind != TASK_PROCESS ||
            task->id != task->process->leader) continue;
        ++*total;
        if (count == capacity) continue;
        struct rum_process_entry *entry = &entries[count++];
        *entry = (struct rum_process_entry){ .process_id = task->process->process_id,
            .state = process_run_state(task->process),
            .flags = task->process->termination == TASK_TERMINATION_CANCELLED ? RUM_PROCESS_CANCELLING : 0 };
        for (unsigned j = 0; j < TASK_SLOTS; ++j)
            if (tasks[j].state != TASK_UNUSED && tasks[j].id == task->process->parent)
                entry->parent_id = tasks[j].process->process_id;
        memcpy(entry->name, task->process->name, sizeof entry->name);
    }
    cpu_interrupt_restore(saved); return count;
}

struct task_event *task_shell_input_event(void)
{
    return task_current_is_shell() ? &current->process->console_event : NULL;
}
void task_notify_shell_input(void)
{
    if (!ready) return;
    uint32_t saved = cpu_interrupt_save();
    for (unsigned i = 2; i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && !tasks[i].user_slot && console_is_shell(&tasks[i].process->console) &&
            console_owns_input(&tasks[i].process->console)) task_event_signal(&tasks[i].process->console_event);
    cpu_interrupt_restore(saved);
}
void task_notify_console_loss(task_id member)
{
    uint32_t saved = cpu_interrupt_save();
    for (unsigned i = 2; ready && i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && tasks[i].id == member)
            task_event_signal(&tasks[i].process->console_event);
    cpu_interrupt_restore(saved);
}
bool task_shell_has_completion(void)
{
    if (!task_current_is_shell()) return false;
    uint32_t saved = cpu_interrupt_save(); bool complete = false;
    for (unsigned i = 2; i < TASK_SLOTS; ++i)
        if (tasks[i].state == TASK_EXITED && !tasks[i].user_slot && tasks[i].process->kind == TASK_PROCESS &&
            tasks[i].process->parent == current->process->leader && !tasks[i].process->orphaned) complete = true;
    cpu_interrupt_restore(saved); return complete;
}

rum_result_t task_thread_resources(struct rum_thread_resources *output)
{
    if (!task_current_is_process() || irq_in_handler()) return -RUM_EBUSY;
    struct rum_thread_resources counts = { .version = RUM_THREAD_RESOURCES_VERSION, .size = sizeof counts };
    struct paging_space_statistics memory;
    uint32_t saved = cpu_interrupt_save();
    struct process_state *owner = current->process;
    if (!paging_space_stats(owner->space, &memory)) cpu_halt();
    counts.tls_pages = memory.tls_pages;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        const struct task *t = &tasks[i];
        if (t->process != owner || t->state == TASK_UNUSED || t->state == TASK_EXITED) continue;
        ++counts.live_threads;
        if (t->state == TASK_BLOCKED) ++counts.blocked_threads;
        if (t->deadline_active) ++counts.timed_waits;
    }
    /* Only typed handles can name these objects. Count aliases once. */
    const struct object_handle_entry *entries = owner->objects.entries;
    for (unsigned i = 0; i < RUM_OBJECT_HANDLE_LIMIT; ++i) {
        const struct kernel_object *object = entries[i].object;
        if (!object) continue;
        unsigned j = 0;
        while (j < i && entries[j].object != object) ++j;
        if (j != i) continue;
        switch (object->type->kind) {
        case OBJECT_THREAD: ++counts.thread_objects; break;
        case OBJECT_EVENT: ++counts.events; break;
        case OBJECT_MUTEX: ++counts.mutexes; break;
        case OBJECT_SEMAPHORE: ++counts.semaphores; break;
        default: break;
        }
    }
    cpu_interrupt_restore(saved);
    *output = counts;
    return 0;
}

bool task_snapshot_read(struct task_snapshot *snapshot)
{
    if (!snapshot) return false;
    uint32_t saved = cpu_interrupt_save();
    *snapshot = (struct task_snapshot){0};
    if (ready) {
        snapshot->current = current->id;
        snapshot->console = console_stats();
        snapshot->emergency_stack_pages = STACK_PAGES;
        snapshot->created = created; snapshot->exited = exited;
        snapshot->reaped = reaped; snapshot->switches = switches;
        for (uint32_t i = 0; i < TASK_SLOTS; ++i) {
            if (tasks[i].state == TASK_UNUSED) continue;
            struct task_information item = information(&tasks[i]);
            snapshot->tasks[snapshot->count++] = item;
            ++snapshot->states[item.state];
            if (item.kind == TASK_PROCESS && item.state != TASK_EXITED) {
                ++snapshot->live_user_threads;
                if (item.state == TASK_BLOCKED) ++snapshot->blocked_user_threads;
            }
            if (tasks[i].waiting || tasks[i].wait_queue) ++snapshot->event_waiters;
            if (tasks[i].deadline_active) ++snapshot->deadline_waiters;
            snapshot->stack_pages += item.resources.kernel_stack_pages;
            if (item.kind == TASK_PROCESS && tasks[i].id != tasks[i].process->leader) continue;
            if (item.kind == TASK_PROCESS) ++snapshot->processes;
            snapshot->directory_pages += item.resources.directory_pages;
            snapshot->user_table_pages += item.resources.user_table_pages;
            snapshot->user_pages += item.resources.user_pages;
        }
    }
    cpu_interrupt_restore(saved);
    return ready;
}

/* Call with interrupts disabled. */
static bool reap_slot(struct task *task)
{
    if (!task || task->user_slot || task->state != TASK_EXITED || task == current ||
        task->process->worker_slots || task->process->drain_waiter ||
        (task->process->collector && task->process->collector != current->id) ||
        (task->process->foreground_waiter && task->process->foreground_waiter != current->id) ||
        task->waiting || task->wait_queue || task->deadline_active || task->deadline || task->io_object ||
        task->process->console.references || task->process->console.live ||
        (task->process->owns_space && task->process->space == paging_active_space())) return false;
    /* Exit must release file handles before this interrupt-protected reaper.
       Refuse to discard a record with outstanding ownership. */
    if (process_handles_count(&task->process->handles) || object_handles_count(&task->process->objects)) return false;
    /* Pin release is allocation-free and performs no backend I/O. Keep the
       address space intact if a foreground filesystem operation is busy. */
    if (fs_context_destroy(&task->process->filesystem) != FS_OK) return false;
    if (task->process->owns_space && !paging_space_destroy(task->process->space)) return false;
    if (!paging_kernel_stack_release(task->stack_slot)) cpu_halt();
    if (!console_detach(&task->process->console)) cpu_halt();
    process_reference_detach(task->process->reference);
    if (task->process->kind == TASK_PROCESS)
        for (unsigned i = 0; i < TASK_SLOTS; ++i)
            if (tasks[i].state != TASK_UNUSED && tasks[i].id == task->process->parent) {
                task_event_signal(&tasks[i].process->children_event);
                break;
            }
    *task->process = (struct process_state){0};
    *task = (struct task){0};
    ++reaped;
    return true;
}

/* Handles own the completion record. Closing the last one detaches the
   worker without cancelling it or extending its execution lifetime. */
static rum_result_t destroy_thread(struct kernel_object *object)
{
    struct thread_result *result = (void *)object;
    uint32_t saved = cpu_interrupt_save();
    if (result->worker) result->worker->completion = NULL;
    cpu_interrupt_restore(saved);
    if (!kfree(result)) cpu_halt();
    return 0;
}
static const struct object_type thread_type = { OBJECT_THREAD, destroy_thread, NULL };

static rum_result_t create_thread(struct rum_thread_request *request)
{
    struct process_state *owner = current->process;
    if (task_current_cancelled()) return -RUM_EINTR;
    if (!memory_range_contains(RUM_USER_BASE, RUM_USER_PROGRAM_END, request->start, 1) ||
        !paging_user_accessible(owner->space, request->start, 1, false)) return -RUM_EFAULT;
    if (!next_id) return -RUM_EOVERFLOW;
    unsigned free_count = 0;
    struct task *slot = NULL;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        if (tasks[i].state == TASK_UNUSED) { if (!slot) slot = &tasks[i]; ++free_count; }
    }
    unsigned index = 1;
    while (index < RUM_PROCESS_THREAD_LIMIT && (owner->worker_slots & (1u << index))) ++index;
    uint32_t top;
    if (free_count < 2 || !thread_stack_top(index, &top)) return -RUM_ENOMEM;
    struct thread_result *result = kcalloc(1, sizeof *result);
    if (!result) return -RUM_ENOMEM;
    rum_result_t error = object_initialize(&result->object, &thread_type);
    if (error) { (void)kfree(result); return error; }
    struct task worker = { .id = next_id, .state = TASK_RUNNABLE, .user_slot = index,
        .process = owner, .completion = result };
    cpu_user_frame_initialize(&worker.user_frame, request->start, top);
    worker.user_frame.core.gs = USER_TLS_SELECTOR(index);
    worker.user_frame.core.eax = request->argument;
    if (!new_stack(&worker, (unsigned)(slot - tasks) - 1)) { error = -RUM_ENOMEM; goto discard; }
    if (!paging_user_allocate(owner->space, top - RUM_USER_STACK_SIZE,
                              RUM_USER_STACK_SIZE / RUM_PAGE_SIZE, PAGING_WRITABLE)) {
        error = -RUM_ENOMEM;
        goto discard_kernel_stack;
    }
    struct rum_tcb tcb = { .version = RUM_TCB_VERSION };
    if (!thread_tls_base(index, &tcb.self) ||
        !paging_user_allocate(owner->space, tcb.self, 1, PAGING_WRITABLE)) {
        if (!paging_release_worker_stack(owner->space, index, false)) cpu_halt();
        error = -RUM_ENOMEM;
        goto discard_kernel_stack;
    }
    if (!paging_copy_to_user(owner->space, tcb.self, &tcb, sizeof tcb)) {
        error = -RUM_EIO;
        goto discard_user_stack;
    }
    prepare_stack(&worker);
    uint32_t saved = cpu_interrupt_save();
    if (task_current_cancelled()) {
        cpu_interrupt_restore(saved);
        error = -RUM_EINTR;
        goto discard_user_stack;
    }
    if (object_publish(&result->object, OBJECT_OWNER)) cpu_halt();
    error = object_handle_install(&owner->objects,
        &result->object, RUM_RIGHT_THREAD, RUM_RIGHT_THREAD, 0, &request->result_handle);
    if (!error) {
        result->tid = request->tid = next_id++;
        result->worker = slot;
        owner->worker_slots |= 1u << index;
        *slot = worker;
        ++created;
    }
    cpu_interrupt_restore(saved);
    if (!error) return 0;
discard_user_stack:
    if (!paging_release_worker_stack(owner->space, index, true)) cpu_halt();
discard_kernel_stack:
    if (!paging_kernel_stack_release(worker.stack_slot)) cpu_halt();
discard:
    if (object_release(&result->object, OBJECT_OWNER)) cpu_halt();
    return error;
}

static void reap_worker(struct task *worker)
{
    if (worker == current || worker->state != TASK_EXITED) return;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        const struct task *peer = &tasks[i];
        if (peer->state != TASK_UNUSED && peer->state != TASK_EXITED && peer->process == worker->process &&
            uses_worker_stack(peer, worker)) return;
    }
    if (!paging_release_worker_stack(worker->process->space, worker->user_slot, true) ||
        !paging_kernel_stack_release(worker->stack_slot)) cpu_halt();
    struct process_state *owner = worker->process;
    unsigned bit = 1u << worker->user_slot;
    if (!(owner->worker_slots & owner->retired_stacks & bit)) cpu_halt();
    owner->retired_stacks &= ~bit;
    owner->worker_slots &= ~bit;
    if (worker->completion) {
        worker->completion->worker = NULL;
        while (task_queue_grant_locked(&worker->completion->waiters, false)) {}
    }
    *worker = (struct task){0};
    ++reaped;
    if (!owner->worker_slots && owner->drain_waiter) {
        wake_task(owner->drain_waiter, TASK_WAIT_EVENT);
        owner->drain_waiter = NULL;
    }
}

/* IF clear. The last borrower may be the only runnable thread, so there
   need not be another context switch to retry a deferred reclamation. */
static void reap_retired_stacks(void)
{
    for (unsigned i = 2; i < TASK_SLOTS; ++i)
        if (tasks[i].user_slot && tasks[i].process == current->process &&
            tasks[i].state == TASK_EXITED) reap_worker(&tasks[i]);
}

static struct task *job_authority(void)
{
    if (!task_current_is_process()) return NULL;
    if (task_current_is_shell()) return current;
    struct console_member *shell = console_command_shell(&current->process->console);
    for (unsigned i = 2; shell && i < TASK_SLOTS; ++i)
        if ((tasks[i].state == TASK_BLOCKED || tasks[i].state == TASK_RUNNABLE) &&
            tasks[i].id == current->process->parent && &tasks[i].process->console == shell) return &tasks[i];
    return NULL;
}
rum_result_t task_job_operation(struct rum_job_request *request, const char *name, struct rum_job_entry *entries)
{
    if (!process_filesystem_context()) return -RUM_EBUSY;
    struct task *shell = job_authority();
    if (!shell) return -RUM_EACCES;
    unsigned action = request->operation;
    if ((action == RUM_JOB_CREATE || action == RUM_JOB_COMMIT || action == RUM_JOB_ACK) && shell != current)
        return -RUM_EACCES;
    if (action == RUM_JOB_LIST) {
        request->count = jobs_list(shell->process->leader, entries, request->capacity, &request->total);
        return (rum_result_t)request->count;
    }
    uint32_t saved = cpu_interrupt_save();
    struct kernel_job *job;
    if (action == RUM_JOB_CREATE) {
        rum_result_t error = jobs_create(shell->process->leader, name, request->flags, &job);
        if (!error && (request->flags & RUM_JOB_FOREGROUND) &&
            !console_job_focus(&current->process->console, job->entry.job_id, NULL)) {
            jobs_commit(job); (void)jobs_release(job); error = -RUM_EBUSY;
        }
        if (!error) request->job_id = job->entry.job_id;
        cpu_interrupt_restore(saved); return error ? error : (rum_result_t)request->job_id;
    }
    job = jobs_find(shell->process->leader, request->job_id);
    if (!job) { cpu_interrupt_restore(saved); return -RUM_ESRCH; }
    rum_result_t result = 0;
    if (action == RUM_JOB_COMMIT) {
        if (!job->building || !job->entry.stage_count) result = -RUM_EINVAL;
        else jobs_commit(job);
    } else if (action == RUM_JOB_CANCEL) {
        cancel_job_members(job); jobs_commit(job);
    } else if (action == RUM_JOB_FOCUS) {
        struct console_member *input = NULL;
        for (unsigned i = 2; i < TASK_SLOTS; ++i) if (job->tasks[0] && tasks[i].id == job->tasks[0]) input = &tasks[i].process->console;
        if (job->building) result = -RUM_EBUSY;
        else if (job->entry.state != RUM_JOB_DONE) {
            if (!console_job_focus(&current->process->console, job->entry.job_id, input)) result = -RUM_EBUSY;
            else job->entry.flags |= RUM_JOB_FOREGROUND;
        }
    } else if (action == RUM_JOB_ACK) {
        if (job->entry.state != RUM_JOB_DONE) result = -RUM_EBUSY;
        else job->entry.flags |= RUM_JOB_NOTIFIED;
    } else if (action == RUM_JOB_RELEASE) {
        if (job->entry.state != RUM_JOB_DONE || job->operations) result = -RUM_EBUSY;
        for (unsigned i = 2; !result && i < TASK_SLOTS; ++i) if (tasks[i].state != TASK_UNUSED && !tasks[i].user_slot &&
            tasks[i].process->parent == shell->process->leader && tasks[i].process->console.job_id == job->entry.job_id &&
            !reap_slot(&tasks[i])) result = -RUM_EBUSY;
        if (!result && !jobs_release(job)) result = -RUM_EBUSY;
    } else if (action == RUM_JOB_WAIT) {
        if (job->building) { cpu_interrupt_restore(saved); return -RUM_EBUSY; }
        ++job->operations;
        cpu_interrupt_restore(saved);
        for (;;) {
            if (task_current_cancelled() || job->abandoned) { result = -RUM_EINTR; break; }
            uint32_t observed = task_event_sequence(&job->event);
            saved = cpu_interrupt_save();
            bool done = job->entry.state == RUM_JOB_DONE;
            if (done) { *entries = job->entry; request->count = 1; result = 1; }
            cpu_interrupt_restore(saved);
            if (done) break;
            if (request->flags & RUM_JOB_WAIT_NOHANG) break;
            if (!task_wait(&job->event, observed)) { result = -RUM_EBUSY; break; }
        }
        saved = cpu_interrupt_save(); --job->operations; jobs_reclaim(job);
    } else result = -RUM_EINVAL;
    /* A delegated wait may resume after the shell has been collected. */
    if (job->owner && !job->abandoned && job->entry.state == RUM_JOB_DONE) {
        console_job_end(&shell->process->console, job->entry.job_id);
        job->entry.flags &= ~RUM_JOB_FOREGROUND;
    }
    cpu_interrupt_restore(saved); return result;
}

static uint32_t reap_exited(bool include_processes)
{
    if (!ready || irq_in_handler()) return 0;
    uint32_t count = 0;
    for (uint32_t i = 2; i < TASK_SLOTS; ++i) {
        struct task *task = &tasks[i];
        if (task->user_slot) {
            uint32_t saved = cpu_interrupt_save();
            reap_worker(task);
            cpu_interrupt_restore(saved);
            continue;
        }
        if (task->state == TASK_UNUSED ||
            (task->process->kind == TASK_PROCESS && !task->process->orphaned &&
             (!include_processes || task->process->parent != current->process->leader))) continue;
        /* Kernel-space borrowers share the active directory; only owned
           private directories must be inactive before release. */
        /* Keep owner records and released frames consistent for IRQ snapshots.
           Reclamation never waits for a device or switches execution. */
        uint32_t saved = cpu_interrupt_save();
        bool released = reap_slot(task);
        cpu_interrupt_restore(saved);
        if (released) ++count;
    }
    process_references_reclaim();
    return count;
}

bool task_reap_process(task_id id)
{
    if (!ready || !id || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool released = false;
    for (uint32_t i = 2; i < TASK_SLOTS; ++i) {
        struct task *task = &tasks[i];
        if (task->id == id && task->process->kind == TASK_PROCESS &&
            task->process->parent == current->process->leader) {
            released = reap_slot(task);
            break;
        }
    }
    cpu_interrupt_restore(saved);
    process_references_reclaim();
    return released;
}

uint32_t task_reap(void)
{
    return reap_exited(true);
}

bool task_drain_orphans(void)
{
    if (!task_blocking_allowed() || current != &tasks[BOOT]) return false;
    struct task_event *event = &current->process->children_event;
    for (;;) {
        (void)reap_exited(false);
        uint32_t observed = task_event_sequence(event);
        bool pending = false;
        for (unsigned i = 2; i < TASK_SLOTS; ++i) {
            if (tasks[i].state != TASK_UNUSED && !tasks[i].user_slot && tasks[i].process->orphaned) {
                pending = true;
                break;
            }
        }
        if (!pending) return true;
        if (!task_wait(event, observed)) return false;
    }
}

static bool switch_protected(void)
{
    return current->switch_holds || fs_operation_active() || block_request_active();
}

bool task_blocking_allowed(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool allowed = (saved & IF) && current && current != &tasks[IDLE] &&
        current->state == TASK_RUNNING && !switch_protected();
    cpu_interrupt_restore(saved); return allowed;
}

/* Call with IF clear. All CR3s borrow supervisor kernel code/data/stacks, so
   the old and new stacks stay mapped during the atomic bookkeeping switch. */
static void schedule(void)
{
    if ((cpu_interrupt_save() & IF) || !ready || irq_in_handler() ||
        !current || !current->process || switch_protected() ||
        current->process->space != paging_active_space() ||
        rum_tss.esp0 != current->stack_top) cpu_halt();
    struct task *previous = current, *next = NULL;
    /* Include the running task in the circular search. If it is the only
       runnable context, keep it instead of taking a detour through idle. */
    if (previous->state == TASK_RUNNING) previous->state = TASK_RUNNABLE;
    uint32_t index = (uint32_t)(previous - tasks);
    for (uint32_t offset = 1; offset <= TASK_SLOTS; ++offset) {
        uint32_t candidate = (index + offset) % TASK_SLOTS;
        if (candidate != IDLE && tasks[candidate].state == TASK_RUNNABLE) {
            next = &tasks[candidate];
            break;
        }
    }
    if (!next) next = &tasks[IDLE];
    next->state = TASK_RUNNING;
    previous->reschedule = false;
    next->reschedule = false;
    next->slice_ticks = TASK_TIME_SLICE_TICKS;
    if (next == previous) return;
    if (!paging_switch_space(next->process->space) ||
        !gdt_set_kernel_context(next->stack_top,
                                paging_directory_address(next->process->space))) cpu_halt();
    current = next;
    task_current_stack_top = next->stack_top;
    ++switches;
    kernel_context_switch(&previous->stack, next->stack);
    /* This continuation now belongs to the resumed task, on its own stack. */
    (void)reap_exited(false);
}

bool task_user_buffers_begin(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool held = (saved & IF) && current->process->kind == TASK_PROCESS && !current->user_buffers_held &&
                paging_user_buffers_acquire(current->process->space);
    if (held) current->user_buffers_held = true;
    cpu_interrupt_restore(saved);
    return held;
}

bool task_user_buffers_end(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool released = current->user_buffers_held && paging_user_buffers_release(current->process->space);
    if (released) {
        current->user_buffers_held = false;
        unsigned borrowed = current->pinned_stacks;
        current->pinned_stacks = 0;
        if (borrowed & current->process->retired_stacks) reap_retired_stacks();
    }
    cpu_interrupt_restore(saved);
    return released;
}

bool task_io_begin(struct kernel_object *object)
{
    if (!ready || irq_in_handler() || !task_current_is_process() || !object) return false;
    uint32_t saved = cpu_interrupt_save();
    bool valid = (saved & IF) && !current->io_object && object->state == OBJECT_PUBLISHED &&
                 object->owners[OBJECT_OPERATION];
    if (valid) current->io_object = object;
    cpu_interrupt_restore(saved); return valid;
}
bool task_io_end(void)
{
    if (!ready || irq_in_handler()) return false;
    struct kernel_object *object = current->io_object;
    if (object) {
        if (object_release(object, OBJECT_OPERATION)) return false;
        current->io_object = NULL;
    }
    process_references_reclaim(); return true;
}

bool task_switch_hold(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool held = current != &tasks[IDLE] && current->switch_holds != UINT32_MAX;
    if (held) ++current->switch_holds;
    cpu_interrupt_restore(saved);
    return held;
}

bool task_switch_release(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool released = current != &tasks[IDLE] && current->switch_holds != 0;
    if (released) --current->switch_holds;
    cpu_interrupt_restore(saved);
    return released;
}

bool task_yield(void)
{
    if (!ready || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    if (!(saved & IF) || current == &tasks[IDLE] || switch_protected()) {
        cpu_interrupt_restore(saved); return false;
    }
    current->state = TASK_RUNNABLE;
    schedule();
    cpu_interrupt_restore(saved);
    return true;
}

static void release_thread_operations(void)
{
    if (current->retiring || current->waiting || current->wait_queue || current->deadline_active)
        cpu_halt();
    current->retiring = true;
    cpu_interrupt_enable();
    sync_abandon_current();
    terminal_session_exit(current->id);
    if (!task_io_end()) cpu_halt();
    if (current->user_buffers_held && !task_user_buffers_end()) cpu_halt();
}

static _Noreturn void exit_worker(rum_result_t status)
{
    release_thread_operations();
    (void)cpu_interrupt_save();
    if (current->completion) current->completion->status = status;
    current->process->retired_stacks |= 1u << current->user_slot;
    current->state = TASK_EXITED;
    ++exited;
    schedule();
    cpu_halt();
}

rum_result_t task_thread_request(struct rum_thread_request *r)
{
    if (!r || r->version != RUM_THREAD_ABI_VERSION || r->size != sizeof *r || r->reserved ||
        r->finished || r->tid || r->result_handle || r->operation < RUM_THREAD_CREATE ||
        r->operation > RUM_THREAD_QUERY || (r->operation != RUM_THREAD_CREATE && (r->start || r->argument)) ||
        (r->operation != RUM_THREAD_EXIT && r->status) || (r->operation != RUM_THREAD_JOIN && r->timeout_ms))
        return -RUM_EINVAL;
    if (!task_current_is_process() || !task_blocking_allowed()) return -RUM_EBUSY;
    if (r->operation != RUM_THREAD_JOIN && r->operation != RUM_THREAD_QUERY) {
        if (r->handle) return -RUM_EINVAL;
        if (r->operation == RUM_THREAD_CREATE) return create_thread(r);
        if (r->operation == RUM_THREAD_SELF) { r->tid = current->id; return 0; }
        if (!current->user_slot) return -RUM_EINVAL;
        exit_worker(r->status);
    }
    bool join = r->operation == RUM_THREAD_JOIN;
    bool timed = r->timeout_ms != RUM_WAIT_FOREVER;
    uint32_t ticks = 0;
    if (timed && !timer_duration_ticks(r->timeout_ms, &ticks)) return -RUM_ERANGE;
    struct kernel_object *object;
    rum_result_t error = object_handle_acquire(&current->process->objects, r->handle, OBJECT_THREAD,
        join ? RUM_RIGHT_WAIT : RUM_RIGHT_QUERY, &object);
    if (error) return error;
    if (!task_io_begin(object)) {
        if (object_release(object, OBJECT_OPERATION)) cpu_halt();
        return -RUM_EBUSY;
    }
    struct thread_result *result = (void *)object;
    uint32_t saved = cpu_interrupt_save();
    if (join && result->worker) {
        if (result->worker == current) error = -RUM_EINVAL;
        else if (uses_worker_stack(current, result->worker)) error = -RUM_EBUSY;
        else {
            enum task_wait_result wake = task_queue_wait_locked(&result->waiters, timed, ticks);
            if (wake == TASK_WAIT_TIMEOUT) error = -RUM_ETIMEDOUT;
            else if (wake == TASK_WAIT_CANCELLED) error = -RUM_EINTR;
            else if (wake != TASK_WAIT_EVENT) error = -RUM_EBUSY;
        }
    }
    if (!error) {
        r->tid = result->tid;
        r->finished = result->worker == NULL;
        r->status = r->finished ? result->status : 0;
    }
    cpu_interrupt_restore(saved);
    return error;
}

/* Not an ordinary cancellable wait. The leader has already dropped its
   operations and cannot re-enter user mode. Only the last reaper wakes it. */
static void drain_workers(void)
{
    uint32_t saved = cpu_interrupt_save();
    struct process_state *owner = current->process;
    if (owner->retired_stacks) reap_retired_stacks();
    if (owner->worker_slots) {
        owner->drain_waiter = current;
        current->state = TASK_BLOCKED;
        schedule();
    }
    if (owner->worker_slots || owner->retired_stacks || owner->drain_waiter) cpu_halt();
    cpu_interrupt_restore(saved);
}

static _Noreturn void terminate_current(enum task_termination termination,
                                        rum_result_t status,
                                        const struct exception_frame *frame,
                                        uint32_t fault_address)
{
    if (!ready || irq_in_handler() || current == &tasks[BOOT] || current == &tasks[IDLE] ||
        switch_protected()) cpu_halt();
    (void)cpu_interrupt_save();
    bool first = stop_group_locked(current->process, termination, status);
    if (first && frame) {
        current->user_frame = *(const struct exception_user_frame *)frame;
        current->process->fault = (struct task_fault){
            .vector = frame->vector,
            .error = frame->error,
            .address = frame->vector == 14 ? fault_address : 0,
            .instruction = frame->eip,
            .stack = exception_frame_esp(frame),
        };
    }
    if (current->user_slot) exit_worker(status);
    release_thread_operations();
    drain_workers();
    if (object_handles_destroy(&current->process->objects)) cpu_halt();
    if (process_handles_destroy(&current->process->handles)) cpu_halt();
    (void)cpu_interrupt_save();
    /* Abandon the complete descendant tree before publishing the parent's
       exit. Adopt it into boot's cleanup ownership, wake/cancel live members,
       and let the ordinary inactive-resource reaper discard their results.
       Build the set first: rewriting parents during discovery loses ancestry. */
    bool descendants[TASK_SLOTS] = {0};
    task_id pending[TASK_SLOTS] = { current->process->leader };
    unsigned head = 0, tail = 1;
    while (head < tail) {
        task_id parent = pending[head++];
        for (unsigned i = 2; i < TASK_SLOTS; ++i) {
            if (tasks[i].state == TASK_UNUSED || tasks[i].user_slot || &tasks[i] == current || descendants[i] ||
                tasks[i].process->parent != parent) continue;
            descendants[i] = true;
            pending[tail++] = tasks[i].id; /* Each fixed slot is queued once. */
        }
    }
    if (console_is_root(&current->process->console))
        for (unsigned i = 2; i < TASK_SLOTS; ++i)
            if (tasks[i].state != TASK_UNUSED && !tasks[i].user_slot && &tasks[i] != current &&
                console_same_session(&tasks[i].process->console, &current->process->console)) descendants[i] = true;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (descendants[i]) {
        struct task *child = &tasks[i];
        child->process->parent = tasks[BOOT].id;
        child->process->foreground_waiter = child->process->collector = 0;
        child->process->orphaned = true;
        request_cancellation(child);
    }
    struct kernel_job *job = jobs_for_task(current->process->leader);
    if (job) {
        struct rum_process_result result = { .version = RUM_PROCESS_ABI_VERSION, .size = sizeof result,
            .process_id = current->process->process_id, .termination = current->process->termination,
            .status = current->process->exit_status, .fault_vector = current->process->termination == TASK_TERMINATION_FAULT ? current->process->fault.vector : 0 };
        jobs_exit(job, current->process->leader, &result);
        if (job->cancelled) cancel_job_members(job);
        if (job->entry.state == RUM_JOB_DONE) {
            console_job_end(&current->process->console, job->entry.job_id);
            job->entry.flags &= ~RUM_JOB_FOREGROUND;
        }
        jobs_reclaim(job);
    }
    jobs_abandon(current->process->leader);
    if (console_member_exit(&current->process->console)) keyboard_discard_input();
    current->state = TASK_EXITED;
    if (current->process->reference) {
        struct rum_process_object_information info = current->process->reference->information;
        info.state = RUM_PROCESS_ENDED; info.flags = 0;
        info.termination = current->process->termination; info.status = current->process->exit_status;
        info.fault_vector = current->process->termination == TASK_TERMINATION_FAULT ? current->process->fault.vector : 0;
        process_reference_complete(current->process->reference, &info);
    }
    ++exited;
    if (current->process->kind == TASK_PROCESS)
        for (unsigned i = 0; i < TASK_SLOTS; ++i)
            if (tasks[i].state != TASK_UNUSED && tasks[i].id == current->process->parent) {
                task_event_signal(&tasks[i].process->children_event);
                if (console_is_shell(&tasks[i].process->console)) task_event_signal(&tasks[i].process->console_event);
                break;
            }
    schedule();
    cpu_halt(); /* An exited context can never become runnable again. */
}

_Noreturn void task_exit_with_status(rum_result_t status)
{
    terminate_current(TASK_TERMINATION_EXIT, status, NULL, 0);
}

_Noreturn void task_exit_from_user_fault(const struct exception_frame *frame,
                                         uint32_t fault_address)
{
    if (!ready || !current || current->process->kind != TASK_PROCESS || !frame ||
        !exception_frame_from_user(frame) || irq_in_handler()) cpu_halt();
    terminate_current(TASK_TERMINATION_FAULT, 0, frame, fault_address);
}

_Noreturn void task_exit(void)
{
    task_exit_with_status(0);
}

bool task_foreground_end(task_id id)
{
    if (!ready || !id || irq_in_handler()) return false;
    uint32_t saved = cpu_interrupt_save();
    bool cleared = false;
    for (uint32_t i = 2; i < TASK_SLOTS; ++i) {
        if (tasks[i].id == id && tasks[i].process->kind == TASK_PROCESS &&
            tasks[i].process->parent == current->process->leader && tasks[i].state == TASK_EXITED &&
            (!tasks[i].process->collector || tasks[i].process->collector == current->id) &&
            (!tasks[i].process->foreground_waiter || tasks[i].process->foreground_waiter == current->id) &&
            tasks[i].process->console.foreground_launch) {
            tasks[i].process->console.foreground_launch = false;
            cleared = true;
            break;
        }
    }
    cpu_interrupt_restore(saved);
    return cleared;
}

bool task_cancel_foreground(void)
{
    uint32_t saved = cpu_interrupt_save();
    bool requested = false;
    struct kernel_job *job = ready ? jobs_by_id(console_job_target()) : NULL;
    if (job) { cancel_job_members(job); cpu_interrupt_restore(saved); return true; }
    task_id foreground = console_cancellation_target();
    bool pipeline = ready && console_pipeline_cancel();
    if (pipeline) requested = true;
    if (ready && (foreground || pipeline)) {
        for (uint32_t i = 2; i < TASK_SLOTS; ++i) {
            struct task *task = &tasks[i];
            if (task->state == TASK_UNUSED || task->state == TASK_EXITED || task->user_slot || task->process->kind != TASK_PROCESS ||
                (pipeline ? !console_pipeline_member(&task->process->console) : task->process->leader != foreground)) continue;
            request_cancellation(task);
            requested = true;
        }
    }
    cpu_interrupt_restore(saved);
    return requested;
}

bool task_current_cancelled(void)
{
    uint32_t saved = cpu_interrupt_save();
    bool requested = task_current_is_process() && current->process->termination != TASK_TERMINATION_NONE;
    cpu_interrupt_restore(saved);
    return requested;
}

bool task_current_owns_console(void)
{
    return task_current_is_process() && !current->process->orphaned && console_owns_input(&current->process->console);
}
uint32_t task_console_owner_id(void)
{
    if (!ready) return 0;
    uint32_t saved = cpu_interrupt_save(), result = 0;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].state != TASK_UNUSED && tasks[i].state != TASK_EXITED &&
        tasks[i].process->kind == TASK_PROCESS && !tasks[i].process->orphaned &&
        console_owns_input(&tasks[i].process->console)) { result = tasks[i].process->leader; break; }
    cpu_interrupt_restore(saved); return result;
}

/* Caller holds IF clear. Discovery alone grants nothing; both legacy requests
   and explicit process opens use this same parent/session policy. */
static bool process_authorized(const struct task *target, bool session)
{
    if (!target || target->process == current->process || target->process->console.shell || target->process->orphaned) return false;
    if (!session) return target->process->parent == current->process->leader;
    struct task *shell = NULL;
    for (unsigned i = 2; i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && tasks[i].id == current->process->parent &&
            console_is_shell(&tasks[i].process->console)) shell = &tasks[i];
    return shell && console_command_shell(&current->process->console) == &shell->process->console &&
        console_same_session(&target->process->console, &shell->process->console) && target->process->parent == shell->process->leader;
}
rum_result_t task_request_termination(rum_pid_t id, bool session)
{
    if (!id || id > RUM_ABI_PID_MAX) return -RUM_EINVAL;
    if (!task_current_is_process() || irq_in_handler()) return -RUM_EACCES;
    uint32_t saved = cpu_interrupt_save();
    struct task *target = NULL;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].state != TASK_UNUSED) {
        if (!tasks[i].user_slot && tasks[i].process->kind == TASK_PROCESS && tasks[i].process->process_id == id)
            target = &tasks[i];
    }
    rum_result_t result = 0;
    if (!target) result = -RUM_ESRCH;
    else if (!process_authorized(target, session)) result = -RUM_EACCES;
    else request_cancellation(target);
    cpu_interrupt_restore(saved);
    return result;
}

static struct rum_process_object_information process_object_information(const struct task *task)
{
    struct rum_process_object_information info = { .version = RUM_PROCESS_OBJECT_VERSION, .size = sizeof info,
        .process_id = task->process->process_id,
        .state = process_run_state(task->process),
        .flags = task->process->termination == TASK_TERMINATION_CANCELLED ? RUM_PROCESS_CANCELLING : 0 };
    if (task->process->reference) info.parent_id = task->process->reference->information.parent_id;
    else for (unsigned i = 0; i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && tasks[i].id == task->process->parent) info.parent_id = tasks[i].process->process_id;
    memcpy(info.name, task->process->name, sizeof info.name);
    if (task->state == TASK_EXITED) {
        info.flags = 0; info.termination = task->process->termination; info.status = task->process->exit_status;
        info.fault_vector = info.termination == TASK_TERMINATION_FAULT ? task->process->fault.vector : 0;
    }
    return info;
}
static rum_result_t open_process_reference(struct rum_process_object_request *request)
{
    struct process_reference *candidate = NULL;
    rum_result_t result;
    process_references_reclaim();
    for (;;) {
        uint32_t saved = cpu_interrupt_save();
        struct task *target = NULL;
        for (unsigned i = 2; i < TASK_SLOTS; ++i)
            if (tasks[i].state != TASK_UNUSED && tasks[i].process->kind == TASK_PROCESS &&
                tasks[i].process->leader == tasks[i].id &&
                tasks[i].process->process_id == request->process_id) target = &tasks[i];
        uint32_t authorized = target && target->process == current->process ? RUM_RIGHT_COMMON :
            process_authorized(target, request->flags & RUM_PROCESS_OPEN_SESSION) ? RUM_RIGHT_PROCESS : 0;
        result = !target ? -RUM_ESRCH : !authorized || (request->rights & ~authorized) ? -RUM_EACCES : 0;
        if (result) { cpu_interrupt_restore(saved); break; }
        struct process_reference *reference = target->process->reference;
        if (!reference && !candidate) {
            task_id identity = target->id;
            struct rum_process_object_information initial = process_object_information(target);
            cpu_interrupt_restore(saved);
            candidate = process_reference_create(identity, &initial);
            if (!candidate) return -RUM_ENOMEM;
            continue; /* Recheck PID, authority and canonical reference after construction. */
        }
        if (!reference) {
            reference = candidate;
            reference->information = process_object_information(target);
        }
        result = object_acquire(&reference->object, OBJECT_OWNER);
        if (!result) {
            result = object_handle_install(&current->process->objects, &reference->object, authorized, request->rights,
                request->flags & RUM_PROCESS_OPEN_INHERIT ? RUM_OBJECT_INHERIT : 0, &request->result_handle);
            if (result && object_release(&reference->object, OBJECT_OWNER)) cpu_halt();
        }
        if (!result && reference == candidate) {
            target->process->reference = candidate;
            candidate = NULL;
        }
        cpu_interrupt_restore(saved);
        break;
    }
    if (candidate) { process_reference_detach(candidate); process_references_reclaim(); }
    return result;
}
rum_result_t task_process_object_operation(struct rum_process_object_request *request, struct rum_process_object_information *info)
{
    if (!task_current_is_process() || !task_blocking_allowed()) return -RUM_EBUSY;
    if (request->operation == RUM_PROCESS_OBJECT_OPEN) return open_process_reference(request);
    uint32_t needed = request->operation == RUM_PROCESS_OBJECT_QUERY ? RUM_RIGHT_QUERY :
        request->operation == RUM_PROCESS_OBJECT_WAIT ? RUM_RIGHT_WAIT : RUM_RIGHT_TERMINATE;
    struct kernel_object *object;
    rum_result_t result = object_handle_acquire(&current->process->objects, request->handle, OBJECT_PROCESS, needed, &object);
    if (result) return result;
    if (!task_io_begin(object)) {
        if (object_release(object, OBJECT_OPERATION)) cpu_halt();
        return -RUM_EBUSY;
    }
    struct process_reference *reference = process_reference_from_object(object);
    if (!reference) return -RUM_ENOSYS;
    if (request->operation == RUM_PROCESS_OBJECT_WAIT)
        return process_reference_wait(reference, request->flags & RUM_PROCESS_OBJECT_NOHANG, info);
    uint32_t saved = cpu_interrupt_save();
    struct task *target = NULL;
    for (unsigned i = 2; reference->attached && i < TASK_SLOTS; ++i)
        if (tasks[i].state != TASK_UNUSED && tasks[i].id == reference->execution_id &&
            tasks[i].process->reference == reference) target = &tasks[i];
    if (request->operation == RUM_PROCESS_OBJECT_QUERY) *info = target ? process_object_information(target) : reference->information;
    else if (target) request_cancellation(target);
    else if (reference->information.state != RUM_PROCESS_ENDED) result = -RUM_ESRCH;
    cpu_interrupt_restore(saved); return result;
}

void task_cancel_current_if_requested(void)
{
    if (task_current_cancelled())
        terminate_current(TASK_TERMINATION_CANCELLED, 0, NULL, 0);
}

void task_timer_tick(uint32_t now)
{
    if (!ready) return;
    for (unsigned i = 0; i < TASK_SLOTS; ++i)
        if (tasks[i].state == TASK_BLOCKED && tasks[i].deadline_active &&
            timer_deadline_reached(now, tasks[i].deadline)) wake_task(&tasks[i], TASK_WAIT_TIMEOUT);
    /* A saturating per-dispatch budget does not depend on the absolute PIT
       count, so wrapping that clock cannot extend or shorten a time slice. */
    if (!current || !current->slice_ticks) return;
    if (!--current->slice_ticks) current->reschedule = true;
}

void task_on_user_return(const struct exception_frame *frame)
{
    if (!ready || !frame || !exception_frame_from_user(frame)) return;
    /* A real CPL-3 entry uses TSS.ESP0 and has exactly one complete frame at
       its top. Nested IRQs interrupt CPL 0 and cannot use this boundary. No
       user pointer or user-selected frame is accepted here. */
    if ((cpu_interrupt_save() & IF) || irq_in_handler() ||
        current->process->kind != TASK_PROCESS || switch_protected() ||
        (uintptr_t)frame != current->stack_top - sizeof(struct exception_user_frame)) cpu_halt();
    task_record_user_entry(frame);
    task_cancel_current_if_requested();
    if (current->reschedule) schedule();
    task_cancel_current_if_requested(); /* Cancellation may arrive while away. */
    /* The complete interrupt frame is still on this task's guarded stack.
       Resuming schedule returns to assembly, which restores it with IRET. */
}

bool task_wait_process(task_id id, struct task_information *result)
{
    if (!ready || !id || !result || irq_in_handler()) return false;
    struct task_information child;
    return task_query(id, &child) && child.kind == TASK_PROCESS &&
           child.parent == current->process->leader && task_wait_child(child.process_id, false, result) == 1;
}

static rum_result_t wait_child_result(rum_pid_t id, bool nohang, bool claim, struct task_information *result)
{
    if (id > RUM_ABI_PID_MAX || !result) return -RUM_EINVAL;
    if (!ready || irq_in_handler()) return -RUM_EBUSY;
    uint32_t saved = cpu_interrupt_save();
    bool safe = (saved & IF) && current != &tasks[IDLE] && !switch_protected();
    cpu_interrupt_restore(saved);
    if (!safe) return -RUM_EBUSY;
    struct task_event *event = &current->process->children_event;
    for (;;) {
        if (task_current_cancelled()) return -RUM_EINTR;
        uint32_t observed = task_event_sequence(event);
        saved = cpu_interrupt_save();
        bool found = false;
        for (unsigned i = 2; i < TASK_SLOTS; ++i) {
            const struct task *child = &tasks[i];
            if (child->state == TASK_UNUSED || child->user_slot || child->process->kind != TASK_PROCESS ||
                child->process->orphaned || child->process->parent != current->process->leader ||
                (id && child->process->process_id != id) ||
                (child->process->foreground_waiter && child->process->foreground_waiter != current->id)) continue;
            found = true;
            if (child->state == TASK_EXITED && (!claim || !child->process->collector)) {
                if (claim) child->process->collector = current->id;
                *result = information(child);
                cpu_interrupt_restore(saved);
                return 1;
            }
        }
        cpu_interrupt_restore(saved);
        if (!found) return -RUM_ECHILD;
        if (nohang) return 0;
        if (!task_wait(event, observed)) return -RUM_EBUSY;
    }
}

rum_result_t task_wait_child(rum_pid_t id, bool nohang, struct task_information *result)
{
    return wait_child_result(id, nohang, false, result);
}
rum_result_t task_claim_child(rum_pid_t id, bool nohang, struct task_information *result)
{
    return wait_child_result(id, nohang, true, result);
}
void task_unclaim_child(task_id id)
{
    uint32_t saved = cpu_interrupt_save();
    for (unsigned i = 2; i < TASK_SLOTS; ++i) {
        if (tasks[i].id != id || tasks[i].state != TASK_EXITED ||
            tasks[i].process->collector != current->id) continue;
        tasks[i].process->collector = 0;
        task_event_signal(&current->process->children_event);
        break;
    }
    cpu_interrupt_restore(saved);
}

bool task_collect_child(task_id id)
{
    if (!ready || irq_in_handler()) return false;
    struct task_information info;
    if (!task_query(id, &info) || info.parent != current->process->leader || info.state != TASK_EXITED) return false;
    for (unsigned i = 2; i < TASK_SLOTS; ++i) if (tasks[i].id == id &&
        tasks[i].process->console.foreground_launch && !task_foreground_end(id)) return false;
    bool collected = task_reap_process(id);
    if (!collected) task_unclaim_child(id);
    return collected;
}

uint32_t task_event_sequence(const struct task_event *event)
{
    return event ? event->sequence : 0;
}

void task_event_signal(struct task_event *event)
{
    if (!event) return;
    uint32_t saved = cpu_interrupt_save();
    ++event->sequence;
    if (ready) {
        for (uint32_t i = 0; i < TASK_SLOTS; ++i) {
            if (tasks[i].state == TASK_BLOCKED && tasks[i].waiting == event) {
                wake_task(&tasks[i], TASK_WAIT_EVENT);
            }
        }
    }
    cpu_interrupt_restore(saved);
}

static enum task_wait_result park_locked(bool timed, uint32_t duration)
{
    current->deadline_active = timed;
    current->deadline = timed ? timer_ticks() + duration : 0;
    current->state = TASK_BLOCKED;
    schedule();
    if (current->waiting || current->wait_queue || current->deadline_active || current->deadline) cpu_halt();
    return current->wake_reason;
}

enum task_wait_result task_queue_wait_locked(struct task_wait_queue *queue, bool timed, uint32_t duration)
{
    if ((cpu_interrupt_save() & IF) != 0) cpu_halt();
    if (!queue || !ready || irq_in_handler() || current == &tasks[IDLE] ||
        current->state != TASK_RUNNING || switch_protected() || current->wait_queue ||
        current->waiting || (timed && duration >= TIMER_HALF_RANGE)) return TASK_WAIT_INVALID;
    if (task_current_cancelled()) return TASK_WAIT_CANCELLED;
    if (timed && !duration) return TASK_WAIT_TIMEOUT;
    current->wait_queue = queue;
    current->wait_prev = queue->tail;
    if (queue->tail) queue->tail->wait_next = current;
    else queue->head = current;
    queue->tail = current;
    return park_locked(timed, duration);
}

task_id task_queue_grant_locked(struct task_wait_queue *queue, bool abandoned)
{
    if ((cpu_interrupt_save() & IF) != 0) cpu_halt();
    struct task *first = queue->head;
    if (!first) return 0;
    wake_task(first, abandoned ? TASK_WAIT_ABANDONED : TASK_WAIT_EVENT);
    return first->id;
}

static enum task_wait_result wait_common(struct task_event *event, uint32_t observed,
                                         bool timed, uint32_t duration)
{
    if (!ready || (!event && !timed) || irq_in_handler()) return TASK_WAIT_INVALID;
    uint32_t saved = cpu_interrupt_save();
    if (!(saved & IF) || current == &tasks[IDLE] || switch_protected() ||
        (timed && duration >= TIMER_HALF_RANGE)) {
        cpu_interrupt_restore(saved); return TASK_WAIT_INVALID;
    }
    enum task_wait_result reason;
    if (task_current_cancelled()) reason = TASK_WAIT_CANCELLED;
    else if (event && event->sequence != observed) reason = TASK_WAIT_EVENT;
    else if (timed && !duration) reason = TASK_WAIT_TIMEOUT;
    else {
        /* Tick capture, sequence check and registration form one update. An
           IRQ cannot pass a deadline or signal the event between them. */
        current->waiting = event;
        reason = park_locked(timed, duration);
        if (task_current_cancelled()) reason = TASK_WAIT_CANCELLED;
    }
    cpu_interrupt_restore(saved);
    return reason;
}

bool task_wait(struct task_event *event, uint32_t observed)
{
    /* Existing cancellable callers recheck their predicate/cancellation flag.
       Do not terminate here: their kernel frames may own temporary resources. */
    return wait_common(event, observed, false, 0) != TASK_WAIT_INVALID;
}

enum task_wait_result task_wait_for(struct task_event *event, uint32_t observed, uint32_t duration)
{
    return wait_common(event, observed, true, duration);
}

rum_result_t task_sleep(uint32_t milliseconds)
{
    uint32_t duration;
    if (!timer_duration_ticks(milliseconds, &duration)) return -RUM_ERANGE;
    if (!duration) {
        if (!task_yield()) return -RUM_EBUSY;
        return task_current_cancelled() ? -RUM_EINTR : 0;
    }
    enum task_wait_result reason = task_wait_for(NULL, 0, duration);
    return reason == TASK_WAIT_TIMEOUT ? 0 : reason == TASK_WAIT_CANCELLED ? -RUM_EINTR : -RUM_EBUSY;
}

struct task_event *task_work_event(void)
{
    return &work_event;
}

static _Noreturn void start_task(void)
{
    (void)reap_exited(false);
    if (current->process->kind == TASK_PROCESS) {
        task_cancel_current_if_requested();
        interrupt_enter(&current->user_frame);
    }
    cpu_interrupt_enable();
    current->entry(current->argument);
    task_exit();
}

static _Noreturn void idle_loop(void *argument)
{
    (void)argument;
    for (;;) {
        (void)reap_exited(false);
        uint32_t saved = cpu_interrupt_save();
        bool pending = false;
        for (uint32_t i = 0; i < TASK_SLOTS; ++i)
            if (i != IDLE && tasks[i].state == TASK_RUNNABLE) { pending = true; break; }
        if (pending) schedule();
        else cpu_idle(); /* Check and STI/HLT are indivisible with respect to IRQs. */
        cpu_interrupt_restore(saved);
    }
}
