#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_heap.h>

/* Reference the internal system heap */
extern struct k_heap _system_heap;

static void thread_stats_cb(const struct k_thread *thread, void *user_data)
{
    uint64_t total_cycles = *(uint64_t *)user_data;
    k_thread_runtime_stats_t stats;

    /* Cast away const because k_thread_runtime_stats_get expects k_tid_t */
    if (k_thread_runtime_stats_get((k_tid_t)thread, &stats) == 0)
    {
        const char *name = k_thread_name_get((k_tid_t)thread);
        uint32_t pct = (total_cycles > 0)
                       ? (uint32_t)((stats.execution_cycles * 100ULL) / total_cycles)
                       : 0;

        printk("  %-16s (prio %3d): %10llu cycles (%2u%%)\n",
               (name && name[0] != '\0') ? name : "unnamed",
               k_thread_priority_get((k_tid_t)thread),
               stats.execution_cycles,
               pct);
    }
}

void dump_all_thread_cycles(void)
{
    k_thread_runtime_stats_t total_stats;

    if (k_thread_runtime_stats_all_get(&total_stats) != 0)
    {
        printk("Failed to get total runtime stats\n");
        return;
    }

    printk("--- Thread Cycles (Total: %llu) ---\n", total_stats.execution_cycles);
    k_thread_foreach(thread_stats_cb, &total_stats.execution_cycles);
}

static void thread_stack_cb(const struct k_thread *thread, void *user_data)
{
    size_t unused;

    ARG_UNUSED(user_data);

    if (k_thread_stack_space_get(thread, &unused) == 0)
    {
        const char *name = k_thread_name_get((k_tid_t)thread);
        size_t total = thread->stack_info.size;
        size_t used = total - unused;
        uint32_t pct = (total > 0) ? (uint32_t)((used * 100U) / total) : 0;

        printk("  %-16s: %4zu / %4zu bytes (%2u%% used, %4zu free)\n",
               (name && name[0] != '\0') ? name : "unnamed",
               used, total, pct, unused);
    }
}

void dump_all_thread_stacks(void)
{
    printk("--- Thread Stack Usage ---\n");
    k_thread_foreach(thread_stack_cb, NULL);
}

void dump_heap_stats(void)
{
    struct sys_memory_stats stats;

    if (sys_heap_runtime_stats_get(&_system_heap.heap, &stats) == 0)
    {
        printk("--- System Heap Usage ---\n");
        printk("  Allocated: %zu bytes\n", stats.allocated_bytes);
        printk("  Free:      %zu bytes\n", stats.free_bytes);
        printk("  Max Used:  %zu bytes\n", stats.max_allocated_bytes);
    }
}

int main(void)
{
    printk("=== Start of the test_cpu_usage application ===\n");

    while (1)
    {
        k_busy_wait(200000);
        k_sleep(K_MSEC(800));
        dump_all_thread_cycles();
        dump_all_thread_stacks();
        dump_heap_stats();
    }

    return 0;
}
