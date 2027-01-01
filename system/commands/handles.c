#include <rum/tools.h>
#include <rum/threads.h>
int main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) { tool_print("Usage: handles\n"); return 1; }
    struct rum_resource_information info;
    rum_result_t result = rum_resources(&info);
    struct rum_thread_resources threads;
    if (!result) result = rum_thread_resources(&threads);
    if (result < 0) { tool_error("handles", result); return 1; }
    tool_print("This process: "); tool_number(info.descriptors); tool_print(" descriptors, ");
    tool_number(info.typed_handles); tool_print(" typed handles\n");
    tool_number(info.objects); tool_print(" objects, "); tool_number(info.table_references); tool_print(" table references\n");
    const char *names[] = {"", "files", "directories", "pipe readers", "pipe writers", "console inputs", "console outputs", "processes"};
    for (unsigned i = 1; i < RUM_RESOURCE_TYPE_COUNT; ++i) if (info.types[i]) {
        tool_print("  "); tool_print(names[i]); tool_print(": "); tool_number(info.types[i]); tool_print("\n");
    }
    tool_print("Threads: "); tool_number(threads.live_threads); tool_print(" live, ");
    tool_number(threads.blocked_threads); tool_print(" blocked, ");
    tool_number(threads.timed_waits); tool_print(" timed waits, ");
    tool_number(threads.tls_pages); tool_print(threads.tls_pages == 1 ? " TLS page\n" : " TLS pages\n");
    tool_print("Thread objects: "); tool_number(threads.thread_objects); tool_print(", ");
    tool_number(threads.events); tool_print(" events, ");
    tool_number(threads.mutexes); tool_print(" mutexes, ");
    tool_number(threads.semaphores); tool_print(" semaphores\n");
    return 0;
}
