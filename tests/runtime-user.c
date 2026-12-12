#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdbool.h>
#include <rum/user.h>
#include <rum/threads.h>
#include <rum/abi/layout.h>

#define REPORT 0xffffffd0u
#define PEERS 0xffffffd1u
static void check(bool ok, unsigned code) { if (!ok) rum_exit((int32_t)code); }
static rum_result_t regions(void) { return rum_syscall3(REPORT, 0, 0, 0); }
static void basic(void)
{
    check(regions() == 0 && !malloc(0) && !calloc(0, SIZE_MAX), 1);
    check(!calloc(SIZE_MAX, 2) && errno == ENOMEM && !malloc(SIZE_MAX), 2);
    unsigned char *slots[96];
    for (unsigned i = 0; i < 96; ++i) {
        slots[i] = malloc(i * 97 + 1); check(slots[i] && !((uintptr_t)slots[i] & 15), 3);
        memset(slots[i], (int)i, i * 97 + 1);
    }
    for (unsigned i = 0; i < 96; i += 2) free(slots[i]);
    for (unsigned i = 1; i < 96; i += 2) {
        unsigned char *grown = realloc(slots[i], i * 197 + 8192); check(grown != NULL, 4);
        for (unsigned j = 0; j < i * 97 + 1; ++j) check(grown[j] == i, 5);
        slots[i] = realloc(grown, 17); check(slots[i] && slots[i][16] == i, 6);
    }
    for (unsigned i = 1; i < 96; i += 2) free(slots[i]);
    check(regions() == 0, 7);
    unsigned char *zero = calloc(10001, 1); check(zero != NULL, 8);
    for (unsigned i = 0; i < 10001; ++i) check(!zero[i], 9);
    check(realloc(zero, 0) == NULL && regions() == 0, 10);
    zero = realloc(NULL, 65); check(zero != NULL, 11); free(zero);
    check(regions() == 0, 12);
}
static void files(void)
{
    unsigned char data[93], copy[94];
    for (unsigned i = 0; i < sizeof data; ++i) data[i] = (unsigned char)(i * 7);
    FILE *file = fopen("/DATA.TXT", "w+b"); check(file != NULL, 20);
    check(fwrite(data, 3, 31, file) == 31 && ftell(file) == sizeof data && fflush(file) == 0, 21);
    check(fseek(file, 0, SEEK_SET) == 0 && fread(copy, 1, sizeof copy, file) == sizeof data &&
          feof(file) && !ferror(file) && !memcmp(data, copy, sizeof data), 22);
    rewind(file); check(!feof(file) && ftell(file) == 0 && fgetc(file) == 0, 23);
    check(remove("/DATA.TXT") == -1 && errno == RUM_EBUSY && fclose(file) == 0, 24);
    file = fopen("/DATA.TXT", "ab"); check(file && fwrite("END", 1, 3, file) == 3 && !fclose(file), 25);
    file = fopen("/DATA.TXT", "rb"); check(file && !fseek(file, -3, SEEK_END) &&
        fread(copy, 1, 3, file) == 3 && !memcmp(copy, "END", 3) && !fclose(file), 26);
    file = fopen("/DATA.TXT", "w"); check(file && fprintf(file, "%s %08X %llu\n", "rum", 0x123u, UINT64_MAX) > 0 && !fclose(file), 27);
    file = fopen("/DATA.TXT", "r"); check(file && fgets((char *)copy, sizeof copy, file) &&
        !strcmp((char *)copy, "rum 00000123 18446744073709551615\n") && !fclose(file), 28);
    check(!rename("/DATA.TXT", "/MOVED.TXT") && !remove("/MOVED.TXT"), 29);
    check(!fopen("/MISSING.TXT", "r") && errno == ENOENT && !fopen("/DATA.TXT", "wbb") && errno == EINVAL, 30);
}
static void clocks(void)
{
    uint64_t before, after;
    check(!rum_monotonic_ms(&before) && !rum_sleep(21) && !rum_monotonic_ms(&after) && after >= before + 21, 40);
    check(rum_monotonic_ms(NULL) == -RUM_EINVAL && rum_clock(NULL) == -RUM_EFAULT, 41);
    struct rum_clock_request bad = { .version = RUM_CLOCK_ABI_VERSION, .size = sizeof bad, .reserved = {1} };
    check(rum_clock(&bad) == -RUM_EINVAL && bad.reserved[0] == 1 && !bad.tick_hz, 42);
    bad.reserved[0] = 0; bad.size--;
    check(rum_clock(&bad) == -RUM_EINVAL, 43);
    bad.size++; bad.version++;
    check(rum_clock(&bad) == -RUM_EINVAL, 44);
    --bad.version;
    check(rum_syscall3(RUM_SYS_CLOCK, (uint32_t)(uintptr_t)&bad, 1, 0) == -RUM_EINVAL, 45);
    struct rum_vm_allocate_request memory = { .version = RUM_VM_ABI_VERSION, .size = sizeof memory,
        .bytes = 8192, .protection = RUM_VM_READ | RUM_VM_WRITE };
    check(!rum_vm_allocate(&memory), 46);
    struct rum_clock_request *cross = (void *)(uintptr_t)(memory.address + 4096 - 16);
    *cross = (struct rum_clock_request){ .version = RUM_CLOCK_ABI_VERSION, .size = sizeof *cross };
    check(!rum_clock(cross) && cross->tick_hz && !rum_vm_protect(memory.address, memory.bytes, RUM_VM_READ), 47);
    check(rum_clock(cross) == -RUM_EFAULT && !rum_vm_release(memory.address, memory.bytes), 48);
}
static void exhaust(void)
{
    unsigned char *slots[32]; unsigned count = 0;
    for (; count < 32; ++count) {
        slots[count] = malloc(1024 * 1024);
        if (!slots[count]) break;
        slots[count][0] = (unsigned char)count; slots[count][1024 * 1024 - 1] = (unsigned char)(count ^ 0x7f);
    }
    check(count > 0 && count < 32 && errno == ENOMEM, 50);
    check(!realloc(slots[0], 16 * 1024 * 1024), 51);
    for (unsigned i = 0; i < count; ++i) {
        check(slots[i][0] == i && slots[i][1024 * 1024 - 1] == (i ^ 0x7f), 52); free(slots[i]);
    }
    check(!regions(), 53); void *again = calloc(8193, 1); check(again != NULL, 54); free(again);
}
static rum_object_handle_t mutex;
static rum_result_t abandon(void *argument)
{
    check(!errno && rum_current_tcb() != argument && rum_current_tcb()->version == RUM_TCB_VERSION, 71);
    check(!rum_sync_wait(mutex, RUM_OBJECT_MUTEX, RUM_WAIT_FOREVER), 72);
    errno = EIO;
    check(!rum_yield() && errno == EIO, 73);
    return -42;
}

static void worker_checks(void)
{
    struct rum_tcb *initial = rum_current_tcb();
    check(initial->self == RUM_ABI_STACK_BASE - 2 * RUM_ABI_PAGE_SIZE &&
          rum_vm_release(initial->self, RUM_ABI_PAGE_SIZE) == -RUM_EACCES &&
          rum_vm_protect(initial->self, RUM_ABI_PAGE_SIZE, RUM_VM_READ) == -RUM_EACCES, 74);
    struct rum_sync_request bad = { .version = RUM_SYNC_ABI_VERSION, .size = sizeof bad,
        .operation = RUM_SYNC_CREATE, .type = RUM_OBJECT_MUTEX, .reserved = {1} };
    check(rum_syscall3(RUM_SYS_SYNC, (uintptr_t)&bad, 0, 0) == -RUM_EINVAL && !bad.result_handle &&
          rum_syscall3(RUM_SYS_SYNC, UINT32_MAX, 0, 0) == -RUM_EFAULT, 75);
    check(!rum_sync_create(RUM_OBJECT_MUTEX, 0, 0, 0, &mutex), 76);
    rum_object_handle_t alias;
    check(!rum_object_duplicate(mutex, RUM_OBJECT_MUTEX, RUM_RIGHT_WAIT, 0, &alias) &&
          rum_sync_wait(alias, RUM_OBJECT_MUTEX, 0) == -RUM_EACCES && !rum_object_close(alias), 77);
    for (unsigned i = 0; i < 3; ++i) {
        rum_object_handle_t worker;
        errno = ENOENT;
        check(!rum_thread_create(abandon, initial, &worker), 78);
        rum_result_t status;
        check(!rum_thread_join(worker, RUM_WAIT_FOREVER, &status) && status == -42 &&
              errno == ENOENT && !rum_object_close(worker), 79);
        check(rum_sync_wait(mutex, RUM_OBJECT_MUTEX, 0) == RUM_WAIT_ABANDONED &&
              !rum_sync_signal(mutex, RUM_OBJECT_MUTEX, 0), 80);
    }
    check(!rum_object_close(mutex), 81);
}

static FILE *shared;
static rum_object_handle_t gate;
static rum_result_t contend(void *argument)
{
    unsigned id = (uintptr_t)argument;
    check(!rum_sync_wait(gate, RUM_OBJECT_EVENT, RUM_WAIT_FOREVER), 83);
    char *text = malloc(70000);
    check(text != NULL, 84);
    memset(text, (int)('A' + id), 300);
    text[300] = 0;
    FILE *input = fopen("/LEAK.TXT", "r");
    char word[8];
    check(input && fgets(word, sizeof word, input) && !strcmp(word, "runtime"), 85);
    check(fprintf(shared, "%s\n", text) == 301 && !fclose(input), 86);
    free(text);
    return (int)id;
}

static void contention(void)
{
    rum_object_handle_t workers[3];
    shared = fopen("/SHARED.TXT", "r+b");
    check(shared && !rum_sync_create(RUM_OBJECT_EVENT, RUM_EVENT_MANUAL, 0, 0, &gate), 87);
    for (unsigned i = 0; i < 3; ++i)
        check(!rum_thread_create(contend, (void *)(uintptr_t)i, &workers[i]), 88);
    check(!rum_sync_signal(gate, RUM_OBJECT_EVENT, 0), 89);
    for (unsigned i = 0; i < 3; ++i) {
        rum_result_t status;
        check(!rum_thread_join(workers[i], RUM_WAIT_FOREVER, &status) && status == (int)i &&
              !rum_object_close(workers[i]), 90);
    }
    rewind(shared);
    unsigned seen = 0;
    for (unsigned i = 0; i < 3; ++i) {
        char line[301];
        check(fread(line, 1, sizeof line, shared) == sizeof line && line[300] == '\n' &&
              line[0] >= 'A' && line[0] <= 'C', 91);
        for (unsigned j = 1; j < 300; ++j) check(line[j] == line[0], 92);
        seen |= 1u << (line[0] - 'A');
    }
    check(seen == 7 && !fclose(shared) && !rum_object_close(gate), 93);
}

int main(int argc, char **argv)
{
    check(argc == 3, 60);
    char mode = argv[1][0]; unsigned index = (unsigned)(argv[2][0] - '0');
    check(!errno && rum_current_tcb()->version == RUM_TCB_VERSION, 70);
    if (mode == 'i') { basic(); files(); clocks(); worker_checks(); return 0; }
    if (mode == 't') { contention(); return 0; }
    if (mode == 'e') { exhaust(); return 0; }
    if (mode == 'o') {
        rum_object_handle_t worker = 0;
        errno = EIO;
        check(rum_thread_create(abandon, NULL, &worker) == -RUM_ENOMEM && !worker && errno == EIO, 94);
        check(!malloc(1) && errno == ENOMEM && !regions(), 61);
        return 0;
    }
    unsigned char *data = malloc(1024 * 1024); check(data != NULL, 62);
    memset(data, (int)(index + 1), 1024 * 1024);
    FILE *leak = NULL;
    if (mode != 'n') { leak = fopen("/LEAK.TXT", "r"); check(leak != NULL, 63); }
    check(rum_syscall3(REPORT, (uint32_t)(uintptr_t)data, 1024 * 1024, index + 1) == 0, 64);
    if (mode == 'f') __asm__ volatile("ud2");
    if (mode == 's') for (;;) __asm__ volatile("pause");
    if (mode == 'n') {
        errno = 100 + (int)index;
        while (rum_syscall3(PEERS, 0, 0, 0) != 2) __asm__ volatile("pause");
        check(!rum_yield() && errno == 100 + (int)index, 82);
        for (unsigned i = 0; i < 500000; ++i) {
            unsigned offset = (i * 313u) & (1024 * 1024 - 1);
            check(*(volatile unsigned char *)(data + offset) == index + 1, 65);
        }
        free(data); check(!regions(), 66);
    }
    return 0; /* l intentionally leaves its heap and FILE open. */
}
