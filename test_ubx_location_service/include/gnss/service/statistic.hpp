/**
 * @file statistic.hpp
 * @brief Runtime service-layer telemetry: thread CPU load, PVT jitter t-digest, and resource top-k.
 *
 * Can be enabled or disabled dynamically at run time (`enable()` / `disable()`), mirroring raw
 * recording under `gnss_hal`. Runs on two isolated background threads so neither `main()` nor any
 * receiver / tick / consumer thread is impacted:
 *   1. `feature<statistic, 16U>` thread: consumes per-port `location` (`received_at` arrival jitter
 *      via one `castle::dsa::t_digest<float, 64U>` per UART port) and `hal_status`, folds atomic
 *      request deltas into `castle::dsa::top_k<data::resource_id, 8U>`, and formats periodic reports.
 *   2. Dedicated `cpu_worker_` (`event_handler<4U>`) thread: samples per-core and per-thread CPU
 *      utilisation (`/proc/stat` + `/proc/self/task/<tid>/stat` on Embedded Linux;
 *      `cpu_load_metric_get` + `k_thread_runtime_stats_all_get` + `k_thread_foreach` on Zephyr)
 *      and publishes results through a lock-free `data_slot`.
 */
#ifndef GNSS_SERVICE_STATISTIC_HPP
#define GNSS_SERVICE_STATISTIC_HPP

#include "gnss/config/service_config.hpp"
#include "gnss/service/feature.hpp"

#include "castle/dsa/array.hpp"
#include "castle/dsa/string.hpp"
#include "castle/dsa/t_digest.hpp"
#include "castle/dsa/top_k.hpp"
#include "castle/dsa/vector.hpp"
#include "castle/events/event_handler.hpp"
#include "castle/sync/atomic.hpp"
#include "castle_ext/data/data_slot.hpp"

#include <stdint.h>

namespace gnss
{
namespace service
{

namespace statistic_types
{

static constexpr castle::size_type max_threads = 24U;
static constexpr castle::size_type max_cores = 16U;
static constexpr castle::size_type jitter_capacity = 64U;
static constexpr castle::size_type top_k_capacity = 8U;
static constexpr castle::size_type top_reported = 3U;

struct thread_cpu_stat
{
    uint32_t thread_id = 0U;
    int16_t priority = 0;
    int16_t cpu_core = -1;
    castle::dsa::string<20U> name{};
    uint64_t execution_units = 0U;   /**< Cumulative jiffies (Linux) or execution cycles (Zephyr). */
    uint64_t window_units = 0U;      /**< Delta over the latest CPU sampling window. */
    float usage_percent = 0.0F;      /**< Thread CPU utilisation [0..100 %]. */
};

struct cpu_summary
{
    gnss::milliseconds sampled_at{0};
    uint32_t online_cores = 0U;
    float system_usage_percent = 0.0F;
    uint64_t total_execution_units = 0U;
    castle::dsa::array<float, max_cores> core_usage_percent{};
    castle::dsa::vector<thread_cpu_stat, max_threads> threads{};
};

struct pvt_jitter_stat
{
    port_index port = control_port;
    uint32_t samples = 0U;
    gnss::milliseconds expected_period{0};
    float min_ms = 0.0F;
    float max_ms = 0.0F;
    float mean_ms = 0.0F;
    float cep50_ms = 0.0F;
    float cep68_ms = 0.0F;
    float cep95_ms = 0.0F;
    float cep99_ms = 0.0F;
    float within_10ms = 0.0F;   /**< Fraction [0..1] of PVT intervals within +/- 10 ms. */
    float within_25ms = 0.0F;   /**< Fraction [0..1] of PVT intervals within +/- 25 ms (u-blox 95% KPI). */
    float within_35ms = 0.0F;   /**< Fraction [0..1] of PVT intervals within +/- 35 ms. */
};

struct resource_usage
{
    data::resource_id id = data::resource_id::store_location;
    uint32_t count = 0U;
    uint32_t guaranteed = 0U;
};

struct report
{
    gnss::milliseconds stamp{0};
    bool enabled = false;
    cpu_summary cpu{};
    pvt_jitter_stat jitter{};                                     /**< Control-port (port 0) summary. */
    castle::dsa::array<pvt_jitter_stat, max_ports> port_jitter{}; /**< Per-UART-port jitter summaries. */
    uint64_t total_requests = 0U;
    castle::dsa::vector<resource_usage, top_reported> top_resources{};
};

} // namespace statistic_types

class statistic final : public feature<statistic, 16U>
{
    friend class feature<statistic, 16U>;

public:
    static constexpr castle::size_type max_threads = statistic_types::max_threads;
    static constexpr castle::size_type max_cores = statistic_types::max_cores;
    static constexpr castle::size_type jitter_capacity = statistic_types::jitter_capacity;
    static constexpr castle::size_type top_k_capacity = statistic_types::top_k_capacity;
    static constexpr castle::size_type top_reported = statistic_types::top_reported;

    using thread_cpu_stat = statistic_types::thread_cpu_stat;
    using cpu_summary = statistic_types::cpu_summary;
    using pvt_jitter_stat = statistic_types::pvt_jitter_stat;
    using resource_usage = statistic_types::resource_usage;
    using report = statistic_types::report;

    statistic(const config::statistic_config& config, data::store& store) noexcept;

    castle::status init() noexcept;
    void update(gnss::milliseconds delta) noexcept;

    /** @brief Dynamically enables telemetry collection and periodic reporting (any thread). */
    castle::status enable() noexcept;

    /** @brief Dynamically disables telemetry collection and periodic reporting (any thread). */
    castle::status disable() noexcept;

    /** @brief Clears accumulated jitter digest, top-k counters, and CPU baselines (any thread). */
    castle::status reset() noexcept;

    bool enabled() const noexcept;

    /** @brief Wait-free zero-copy snapshot of the most recent telemetry report. */
    castle_ext::data::snapshot<report> latest_report() const noexcept;

private:
    using cpu_worker_type = castle::events::event_handler<4U>;
    using digest_type = castle::dsa::t_digest<float, jitter_capacity>;
    using top_k_type = castle::dsa::top_k<data::resource_id, top_k_capacity>;

    struct core_counters
    {
        uint64_t idle = 0U;
        uint64_t total = 0U;
    };

    struct prev_thread_entry
    {
        uint32_t thread_id = 0U;
        uint64_t execution_units = 0U;
    };
    struct port_jitter_state
    {
        digest_type digest{};
        uint32_t last_generation = 0U;
        uint32_t last_open_count = 0U;
        gnss::milliseconds prev_rx{0};
        data::tow_milliseconds prev_itow{0U};
        gnss::milliseconds auto_period{100};
        bool has_prev = false;
    };

    void on_updates(const update_set& changes) noexcept;
    void on_suspend() noexcept;
    void on_resume() noexcept;
    void on_shutdown() noexcept;

    void handle_enable() noexcept;
    void handle_disable() noexcept;
    void handle_reset() noexcept;
    void record_pvt_sample(port_index port_idx) noexcept;
    pvt_jitter_stat summarize_port_jitter(port_index port_idx) noexcept;
    void harvest_resource_requests() noexcept;
    void emit_report() noexcept;
    void reset_feature_session() noexcept;
    void clear_prev_pvt() noexcept;
    void sample_cpu() noexcept;
    void reset_cpu_baseline() noexcept;
    uint64_t lookup_prev_thread(uint32_t thread_id, bool& found) const noexcept;

    const config::statistic_config& config_;

    // Dedicated CPU-usage sampling thread (`gnss_cpu_mon`) + lock-free handoff slot.
    cpu_worker_type cpu_worker_{};
    castle_ext::data::data_slot<cpu_summary, 2U> cpu_slot_{};
    castle_ext::data::data_slot<report, 2U> report_slot_{};

    // CPU-worker thread state.
    castle::dsa::array<core_counters, max_cores> prev_cores_{};
    core_counters prev_total_core_{};
    castle::dsa::vector<prev_thread_entry, max_threads> prev_threads_{};
    uint64_t prev_all_cycles_ = 0U;
    bool cpu_baseline_valid_ = false;

    // Feature-thread state.
    castle::dsa::array<port_jitter_state, max_ports> pvt_ports_{};
    top_k_type resources_{};
    castle::dsa::array<uint32_t, data::resource_count> last_request_counts_{};
    uint32_t last_mode_generation_ = 0U;

    // Cross-thread / tick-thread state.
    castle::atomic<bool> enabled_{false};
    castle::atomic<bool> cpu_sample_posted_{false};
    castle::atomic<bool> report_posted_{false};
    gnss::milliseconds cpu_elapsed_{0};
    gnss::milliseconds report_elapsed_{0};
};

} // namespace service
} // namespace gnss

#endif // GNSS_SERVICE_STATISTIC_HPP
