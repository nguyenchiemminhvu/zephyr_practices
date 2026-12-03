#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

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

int main(void)
{
    printk("=== Start of the test_cpu_usage application ===\n");

    while (1)
    {
        k_busy_wait(200000);
        k_sleep(K_MSEC(800));
        dump_all_thread_cycles();
    }

    return 0;
}
