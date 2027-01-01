/* Built in a separate project using the exported SDK, never kernel headers. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <rum/user.h>
#include <rum/threads.h>

static const unsigned char image_data[131073] = { [0 ... 131072] = 0x5a };
static volatile unsigned char private_bss[262145];
static void check(bool ok, int code) { if (!ok) rum_exit(code); }
static void resources_check(void)
{
    struct rum_resource_information baseline, info;
    check(!rum_resources(&baseline) && baseline.descriptors == 3 && !baseline.typed_handles, 83);
    struct rum_vm_allocate_request region = { .version = RUM_VM_ABI_VERSION, .size = sizeof region,
        .bytes = 8192, .protection = RUM_VM_READ | RUM_VM_WRITE };
    check(!rum_vm_allocate(&region), 84);
    struct rum_thread_resources *thread = (void *)(uintptr_t)(region.address + 4080);
    check(!rum_thread_resources(thread) && thread->live_threads == 1 && thread->tls_pages == 1 &&
          !thread->blocked_threads && !thread->timed_waits && !thread->thread_objects &&
          !thread->events && !thread->mutexes && !thread->semaphores, 100);
    struct rum_thread_resources blank = { .version = RUM_THREAD_RESOURCES_VERSION, .size = sizeof blank };
    for (unsigned i = 0; i < sizeof blank / sizeof(uint32_t); ++i) {
        uint32_t words[sizeof blank / sizeof(uint32_t)];
        memcpy(words, &blank, sizeof blank); ++words[i]; memcpy(thread, words, sizeof blank);
        check(rum_syscall3(RUM_SYS_THREAD_RESOURCES, (uintptr_t)thread, 0, 0) == -RUM_EINVAL &&
              !memcmp(thread, words, sizeof blank), 101);
    }
    *thread = blank;
    check(rum_syscall3(RUM_SYS_THREAD_RESOURCES, (uintptr_t)thread, 0, 1) == -RUM_EINVAL &&
          rum_syscall3(RUM_SYS_THREAD_RESOURCES, UINT32_MAX - 16, 0, 0) == -RUM_EFAULT, 102);
    struct rum_resource_information *cross = (void *)(uintptr_t)(region.address + 4080);
    check(!rum_resources(cross) && !memcmp(cross, &baseline, sizeof baseline), 85);
    struct rum_resource_information empty = { .version = RUM_RESOURCE_VERSION, .size = sizeof empty };
    for (unsigned field = 0; field < sizeof empty / sizeof(uint32_t); ++field) {
        uint32_t words[sizeof empty / sizeof(uint32_t)]; memcpy(words, &empty, sizeof empty); ++words[field];
        memcpy(cross, words, sizeof words);
        check(rum_syscall3(RUM_SYS_RESOURCES, (rum_address_t)(uintptr_t)cross, 0, 0) == -RUM_EINVAL &&
              !memcmp(cross, words, sizeof words), 98);
    }
    *cross = empty; cross->reserved_tail[3] = 1;
    check(rum_syscall3(RUM_SYS_RESOURCES, (rum_address_t)(uintptr_t)cross, 0, 0) == -RUM_EINVAL && cross->reserved_tail[3] == 1, 86);
    *cross = empty;
    check(rum_syscall3(RUM_SYS_RESOURCES, (rum_address_t)(uintptr_t)cross, 1, 0) == -RUM_EINVAL, 87);
    check(!rum_vm_protect(region.address, region.bytes, RUM_VM_READ), 88);
    check(rum_syscall3(RUM_SYS_THREAD_RESOURCES, (uintptr_t)thread, 0, 0) == -RUM_EFAULT, 103);
    check(rum_syscall3(RUM_SYS_RESOURCES, (rum_address_t)(uintptr_t)cross, 0, 0) == -RUM_EFAULT, 89);
    check(!rum_vm_protect(region.address, region.bytes, RUM_VM_READ | RUM_VM_WRITE) &&
          !memcmp(cross, &empty, sizeof empty) && !rum_vm_release(region.address, region.bytes), 90);
    check(rum_syscall3(RUM_SYS_RESOURCES, UINT32_MAX - 16, 0, 0) == -RUM_EFAULT, 91);
    rum_result_t fd = rum_open("/README.TXT", RUM_OPEN_READ, 0); check(fd == 3, 92);
    rum_object_handle_t tokens[RUM_OBJECT_HANDLE_LIMIT];
    for (unsigned i = 0; i < RUM_OBJECT_HANDLE_LIMIT; ++i)
        check(!rum_object_from_descriptor(3, RUM_OBJECT_FILE, RUM_RIGHT_READ, 0, &tokens[i]), 93);
    rum_object_handle_t extra;
    check(rum_object_from_descriptor(3, RUM_OBJECT_FILE, RUM_RIGHT_READ, 0, &extra) == -RUM_EMFILE &&
          !rum_resources(&info) && info.typed_handles == 32 && info.objects == baseline.objects + 1 &&
          info.table_references == baseline.table_references + 33 && info.types[RUM_OBJECT_FILE] == 1, 94);
    check(rum_object_read(tokens[0], (void *)(uintptr_t)1, 1) == -RUM_EFAULT &&
          rum_object_write(tokens[0], "x", 1) == -RUM_EACCES && rum_remove("/README.TXT") == -RUM_EBUSY, 95);
    struct rum_object_information wrong;
    check(rum_object_query(tokens[0], RUM_OBJECT_DIRECTORY, &wrong) == -RUM_EINVAL &&
          rum_object_duplicate(tokens[0], RUM_OBJECT_FILE, RUM_RIGHT_WRITE, 0, &extra) == -RUM_EACCES, 99);
    for (unsigned i = 0; i < RUM_OBJECT_HANDLE_LIMIT; ++i) check(!rum_object_close(tokens[i]), 96);
    struct rum_object_information object;
    check(rum_object_query(tokens[0], RUM_OBJECT_FILE, &object) == -RUM_EBADF && !rum_close((rum_handle_t)fd) &&
          !rum_resources(&info) && !memcmp(&info, &baseline, sizeof info), 97);
}

static unsigned char pattern(unsigned index, unsigned seed, unsigned round)
{
    return (unsigned char)((index * 37u) ^ (index >> 7) ^ (seed * 23u) ^ (round * 11u));
}
static void private_check(unsigned seed, bool initialize)
{
    const volatile unsigned char *source = image_data;
    for (unsigned i = 0; i < sizeof image_data; ++i) check(source[i] == 0x5a, 10);
    for (unsigned i = 0; i < sizeof private_bss; ++i) {
        check(private_bss[i] == (initialize ? 0 : pattern(i, seed, 0)), 11);
        if (initialize) private_bss[i] = pattern(i, seed, 0);
    }
}
static void protected_buffer(const char *path)
{
    struct rum_vm_allocate_request request = { .version = RUM_VM_ABI_VERSION, .size = sizeof request,
        .bytes = 8192, .protection = RUM_VM_READ | RUM_VM_WRITE };
    check(!rum_vm_allocate(&request), 12);
    rum_result_t file = rum_open(path, RUM_OPEN_READ, 0); check(file >= 3, 13);
    rum_object_handle_t object;
    check(!rum_object_from_descriptor((rum_handle_t)file, RUM_OBJECT_FILE, RUM_RIGHT_READ | RUM_RIGHT_SEEK, 0, &object), 67);
    char *cross = (char *)(uintptr_t)(request.address + 4094);
    check(!rum_vm_protect(request.address, request.bytes, RUM_VM_READ), 14);
    check(rum_read((rum_handle_t)file, cross, 4) == -RUM_EFAULT, 15);
    check(rum_object_read(object, cross, 4) == -RUM_EFAULT, 68);
    uint64_t position;
    check(!rum_seek((rum_handle_t)file, 0, RUM_SEEK_CUR, &position) && !position, 16);
    check(!rum_vm_protect(request.address, request.bytes, RUM_VM_READ | RUM_VM_WRITE) &&
          !rum_close((rum_handle_t)file) && rum_object_read(object, cross, 4) == 4 && !rum_object_close(object) &&
          !rum_vm_release(request.address, request.bytes), 17);
}
static void file_work(unsigned seed, unsigned round, char mode)
{
    unsigned char *data = calloc(65537, 1), *guard = malloc(8193);
    check(data && guard, 20);
    for (unsigned i = 0; i < 65537; ++i) check(!data[i], 21);
    memset(guard, (int)seed, 8193);
    for (unsigned i = 0; i < 8193; ++i) data[i] = pattern(i, seed, round);
    unsigned char *grown = realloc(data, 262145); check(grown != NULL, 22); data = grown;
    check(!realloc(data, SIZE_MAX) && errno == ENOMEM && !calloc(SIZE_MAX, 2), 23);
    for (unsigned i = 0; i < 8193; ++i) check(data[i] == pattern(i, seed, round) && guard[i] == seed, 24);
    char path[16]; check(snprintf(path, sizeof path, "/S%u.BIN", seed) > 0, 25);
    FILE *file = fopen(path, "w+b"); check(file != NULL, 26);
    check(fwrite(data, 1, 8193, file) == 8193 && !fflush(file) && !fseek(file, 0, SEEK_SET), 27);
    check(!rum_sleep(1), 28); /* Keep a real FAT reference while other processes run. */
    unsigned char copy[511]; unsigned offset = 0; size_t bytes;
    while ((bytes = fread(copy, 1, sizeof copy, file)) != 0) {
        check(offset <= 8193 && bytes <= 8193 - offset && !memcmp(copy, data + offset, bytes), 29);
        offset += bytes;
    }
    check(offset == 8193 && feof(file) && !ferror(file), 30);
    rum_result_t descriptor = rum_open(path, RUM_OPEN_READ | RUM_OPEN_WRITE, 0);
    rum_object_handle_t object;
    check(descriptor >= 3 && !rum_object_from_descriptor((rum_handle_t)descriptor, RUM_OBJECT_FILE, RUM_RIGHT_FILE, 0, &object) &&
          !rum_close((rum_handle_t)descriptor), 69);
    /* Rewrite identical bytes through the typed path; the host audits all
       8193 bytes after guest exit. Short transfers keep the same 512-byte cap. */
    check(rum_object_write(object, data, 513) == 512 && rum_object_write(object, data + 512, 1) == 1, 70);
    uint64_t position;
    check(!rum_object_seek(object, 0, RUM_SEEK_END, &position) && position == 8193 && !rum_object_flush(object), 71);
    check(rum_remove(path) == -RUM_EBUSY && rum_replace(path, data, 1) == -RUM_EBUSY, 72);
    if (mode == 'f') __asm__ volatile("ud2");
    if (mode == 'g') *(volatile unsigned char *)(uintptr_t)(RUM_ABI_STACK_BASE - 1) = 0;
    if (mode == 'r') *(volatile unsigned char *)(uintptr_t)image_data = 0;
    if (mode == 'c') {
        check(rum_write(3, "R", 1) == 1, 31);
        for (;;) __asm__ volatile("pause");
    }
    check(!fclose(file) && !rum_object_close(object), 32); protected_buffer(path);
    free(guard); free(data); private_check(seed, false);
}
static void pressure(bool exhaust)
{
    unsigned char *chunks[24]; unsigned count = 0;
    for (; count < (exhaust ? 24u : 2u); ++count) {
        chunks[count] = malloc(1024 * 1024);
        if (!chunks[count]) break;
        chunks[count][0] = (unsigned char)count;
        chunks[count][1024 * 1024 - 1] = (unsigned char)(count ^ 0x7f);
    }
    check(count && (!exhaust || (count < 24 && errno == ENOMEM)), 40);
    check(!rum_sleep(30), 41);
    for (unsigned i = 0; i < count; ++i) {
        check(chunks[i][0] == i && chunks[i][1024 * 1024 - 1] == (i ^ 0x7f), 42);
        free(chunks[i]);
    }
    void *again = calloc(8193, 1); check(again != NULL, 43); free(again);
}
static rum_pid_t launch(const char *self, char mode, unsigned seed, rum_handle_t control)
{
    struct rum_arguments args = { .argc = 3 };
    size_t length = strlen(self); check(length < 256, 50);
    memcpy(args.strings, self, length + 1);
    args.offsets[1] = (uint32_t)length + 1; args.strings[length + 1] = mode;
    args.offsets[2] = (uint32_t)length + 3; args.strings[length + 3] = (char)('0' + seed);
    args.string_bytes = (uint32_t)length + 5;
    struct rum_handle_mapping map = { .source = control, .target = 3 };
    rum_result_t pid;
    if (mode == 'c') {
        rum_object_handle_t own;
        check(!rum_process_open((rum_pid_t)rum_getpid(), RUM_RIGHT_QUERY, RUM_PROCESS_OPEN_INHERIT, &own), 77);
        args.argc = 4; args.offsets[3] = args.string_bytes;
        check(snprintf(args.strings + args.string_bytes, 16, "%08x", own) == 8, 78); args.string_bytes += 9;
        struct rum_object_inheritance grant = { .handle = own, .type = RUM_OBJECT_PROCESS, .rights = RUM_RIGHT_QUERY };
        pid = rum_spawn_with_objects(self, &args, &map, 1, 0, &grant, 1);
        check(!rum_object_close(own), 79);
    } else pid = rum_spawn(self, &args);
    check(pid > 0, 51); return (rum_pid_t)pid;
}
static void collect(rum_pid_t pid, unsigned termination, unsigned vector)
{
    rum_object_handle_t process;
    check(!rum_process_open(pid, RUM_RIGHT_QUERY | RUM_RIGHT_WAIT, 0, &process), 73);
    struct rum_process_object_information info = { .version = 1, .size = sizeof info };
    check(rum_process_wait(process, 0, &info) == 1 && info.process_id == pid && info.termination == termination, 74);
    struct rum_process_result result = { .version = RUM_PROCESS_ABI_VERSION, .size = sizeof result };
    check(rum_wait(pid, 0, &result) == 1 && result.termination == termination &&
          (termination == RUM_PROCESS_EXITED ? result.status == 0 : result.fault_vector == vector), 52);
    check(!rum_process_query(process, &info) && info.state == RUM_PROCESS_ENDED && info.fault_vector == vector &&
          rum_process_wait(process, RUM_PROCESS_OBJECT_NOHANG, &info) == 1 && !rum_object_close(process), 75);
}
static rum_object_handle_t gate, lock, ready, log_object;
static unsigned records;

static rum_result_t write_record(void *argument)
{
    unsigned id = (uintptr_t)argument;
    unsigned char *buffer = malloc(8193);
    check(buffer && !errno, 104);
    memset(buffer, 'A' + id, 8193);
    errno = 100 + (int)id;
    check(!rum_sync_signal(ready, RUM_OBJECT_SEMAPHORE, 1) &&
          !rum_sync_wait(gate, RUM_OBJECT_EVENT, 10000) && errno == 100 + (int)id, 105);
    rum_result_t acquired = rum_sync_wait(lock, RUM_OBJECT_MUTEX, 10000);
    check(acquired == 0 || acquired == RUM_WAIT_ABANDONED, 106);
    unsigned position = records++;
    check(acquired == (position == 1 ? RUM_WAIT_ABANDONED : 0), 107);
    for (unsigned offset = 0; offset < 8192; offset += 512)
        check(rum_object_write(log_object, buffer + offset, 512) == 512 && !rum_yield(), 108);
    check(rum_object_write(log_object, buffer + 8192, 1) == 1, 109);
    free(buffer);
    /* The first writer exits holding the mutex. Its successor owns the grant. */
    if (position) check(!rum_sync_signal(lock, RUM_OBJECT_MUTEX, 0), 110);
    return (rum_result_t)id;
}

static void threaded_io(const char *self)
{
    records = 0;
    rum_result_t fd = rum_open("/MIX.BIN", RUM_OPEN_WRITE, RUM_OPEN_CREATE | RUM_OPEN_TRUNCATE);
    check(fd >= 3 && !rum_object_from_descriptor(fd, RUM_OBJECT_FILE, RUM_RIGHT_WRITE, 0, &log_object) &&
          !rum_close(fd), 111);
    rum_object_handle_t alias, workers[3], extra;
    check(!rum_sync_create(RUM_OBJECT_EVENT, RUM_EVENT_MANUAL, 0, 0, &gate) &&
          !rum_sync_create(RUM_OBJECT_MUTEX, 0, 0, 0, &lock) &&
          !rum_sync_create(RUM_OBJECT_SEMAPHORE, 0, 0, 3, &ready) &&
          !rum_object_duplicate(gate, RUM_OBJECT_EVENT, RUM_RIGHT_WAIT, 0, &alias), 112);
    check(rum_sync_signal(alias, RUM_OBJECT_EVENT, 0) == -RUM_EACCES &&
          rum_sync_wait(alias, RUM_OBJECT_EVENT, 1) == -RUM_ETIMEDOUT, 113);
    for (unsigned i = 0; i < 3; ++i)
        check(!rum_thread_create(write_record, (void *)(uintptr_t)i, &workers[i]), 114);
    check(rum_thread_create(write_record, NULL, &extra) == -RUM_ENOMEM, 115);
    for (unsigned i = 0; i < 3; ++i)
        check(!rum_sync_wait(ready, RUM_OBJECT_SEMAPHORE, 10000), 116);
    struct rum_thread_resources counts;
    for (unsigned retry = 0; ; ++retry) {
        check(!rum_thread_resources(&counts), 117);
        if (counts.timed_waits == 3) break;
        check(retry < 32 && !rum_yield(), 118);
    }
    check(counts.live_threads == 4 && counts.blocked_threads == 3 && counts.tls_pages == 4 &&
          counts.thread_objects == 3 && counts.events == 1 && counts.mutexes == 1 && counts.semaphores == 1, 119);
    rum_pid_t child = launch(self, 'p', 0, 0);
    check(!rum_sync_signal(gate, RUM_OBJECT_EVENT, 0), 120);
    collect(child, RUM_PROCESS_EXITED, 0);
    for (unsigned i = 0; i < 3; ++i) {
        rum_result_t status;
        check(!rum_thread_join(workers[i], 10000, &status) && status == (rum_result_t)i, 121);
    }
    check(records == 3 && !rum_thread_resources(&counts) && counts.live_threads == 1 &&
          counts.thread_objects == 3 && counts.tls_pages == 1 && !counts.blocked_threads && !counts.timed_waits, 122);
    for (unsigned i = 0; i < 3; ++i) check(!rum_object_close(workers[i]), 123);
    check(!rum_object_close(log_object) && !rum_object_close(alias) && !rum_object_close(gate) &&
          !rum_object_close(lock) && !rum_object_close(ready), 124);
}

int main(int argc, char **argv)
{
    check(argc > 0 && rum_open(argv[0], RUM_OPEN_WRITE, RUM_OPEN_TRUNCATE) == -RUM_EACCES, 82);
    struct rum_object_information object;
    check(rum_object_query(RUM_OBJECT_INVALID_HANDLE, RUM_OBJECT_ANY, &object) == -RUM_EBADF, 66);
    unsigned seed = argc >= 3 ? (unsigned)(argv[2][0] - '0') : 0;
    private_check(seed, true);
    if (argc == 3 || argc == 4) {
        char mode = argv[1][0];
        if (argc == 4) {
            uint32_t token = 0;
            for (unsigned i = 0; i < 8; ++i) {
                unsigned digit = (unsigned char)argv[3][i]; digit = digit <= '9' ? digit - '0' : digit - 'a' + 10;
                check(digit < 16, 81); token = token * 16 + digit;
            }
            struct rum_process_object_information info = { .version = 1, .size = sizeof info };
            check(mode == 'c' && !argv[3][8] && !rum_process_query((rum_object_handle_t)token, &info) &&
                  info.process_id != (rum_pid_t)rum_getpid() && rum_process_terminate((rum_object_handle_t)token) == -RUM_EACCES, 80);
        }
        if (mode == 'p' || mode == 'e') pressure(mode == 'e');
        else for (unsigned round = 0; round < 4; ++round) file_work(seed, round, mode);
        return 0;
    }
    check(argc == 1, 60);
    resources_check();
    for (unsigned iteration = 0; iteration < 2; ++iteration) {
        threaded_io(argv[0]);
        resources_check();
        rum_pid_t children[4];
        for (unsigned i = 0; i < 3; ++i) children[i] = launch(argv[0], 'w', i + 1, 0);
        children[3] = launch(argv[0], 'p', 0, 0);
        for (unsigned i = 0; i < 4; ++i) collect(children[i], RUM_PROCESS_EXITED, 0);
        collect(launch(argv[0], 'e', 0, 0), RUM_PROCESS_EXITED, 0);
        collect(launch(argv[0], 'f', 4, 0), RUM_PROCESS_FAULTED, 6);
        collect(launch(argv[0], 'g', 4, 0), RUM_PROCESS_FAULTED, 14);
        collect(launch(argv[0], 'r', 4, 0), RUM_PROCESS_FAULTED, 14);
        struct rum_pipe_request pipe = { .version = RUM_PIPE_ABI_VERSION, .size = sizeof pipe };
        check(!rum_pipe(&pipe), 61);
        rum_pid_t child = launch(argv[0], 'c', 5, pipe.write_handle);
        check(!rum_close(pipe.write_handle), 62);
        char ready; check(rum_read(pipe.read_handle, &ready, 1) == 1 && ready == 'R', 63);
        rum_object_handle_t process;
        check(!rum_process_open(child, RUM_RIGHT_TERMINATE, 0, &process) && !rum_process_terminate(process), 64);
        collect(child, RUM_PROCESS_CANCELLED, 0); check(!rum_object_close(process), 76);
        check(rum_read(pipe.read_handle, &ready, 1) == 0 && !rum_close(pipe.read_handle), 65);
        private_check(0, false);
        resources_check();
    }
    return puts("SDK mixed memory and I/O passed.") == EOF;
}
