#include "gnss/service/statistic.hpp"

#include "gnss/common/log.hpp"

#include "castle/dsa/array_view.hpp"
#include "castle/dsa/string_view.hpp"
#include "castle/math/abs.hpp"
#include "castle/math/clamp.hpp"
#include "castle/utility/string_builder.hpp"

#if CASTLE_USING_ZEPHYR
    #include "castle/utility/bit_cast.hpp"

    #include <zephyr/kernel.h>
    #if defined(CONFIG_CPU_LOAD_METRIC)
        #include <zephyr/sys/cpu_load.h>
    #endif
#elif CASTLE_USING_POSIX_APIS
    #include "castle/utility/bytes.hpp"
    #include "castle_ext/io/fd/descriptor.hpp"
    #include "castle_ext/io/file/file.hpp"

    #include <fcntl.h>
    #include <sys/syscall.h>
    #include <unistd.h>
#endif

namespace gnss
{
namespace service
{

namespace
{

constexpr const char* tag = "statistic";

struct thread_usage_more
{
    bool operator()(const statistic::thread_cpu_stat& lhs,
                    const statistic::thread_cpu_stat& rhs) const noexcept
    {
        if (lhs.window_units != rhs.window_units)
        {
            return lhs.window_units > rhs.window_units;
        }
        return lhs.execution_units > rhs.execution_units;
    }
};

#if CASTLE_USING_POSIX_APIS && !CASTLE_USING_ZEPHYR

using castle::dsa::string_view;

bool is_digit(char ch) noexcept
{
    return (ch >= '0') && (ch <= '9');
}

bool parse_u32_name(string_view text, uint32_t& out) noexcept
{
    if (text.empty() || !is_digit(text[0U]))
    {
        return false;
    }
    uint64_t value = 0U;
    for (castle::size_type i = 0U; i < text.size(); ++i)
    {
        if (!is_digit(text[i]))
        {
            return false;
        }
        value = (value * 10U) + static_cast<uint64_t>(text[i] - '0');
        if (value > 0xFFFFFFFFULL)
        {
            return false;
        }
    }
    out = static_cast<uint32_t>(value);
    return true;
}

castle::size_type skip_spaces(string_view text, castle::size_type pos) noexcept
{
    while ((pos < text.size()) && ((text[pos] == ' ') || (text[pos] == '\t')))
    {
        ++pos;
    }
    return pos;
}

bool next_u64(string_view text, castle::size_type& pos, uint64_t& value) noexcept
{
    pos = skip_spaces(text, pos);
    if ((pos >= text.size()) || !is_digit(text[pos]))
    {
        return false;
    }
    uint64_t acc = 0U;
    while ((pos < text.size()) && is_digit(text[pos]))
    {
        acc = (acc * 10U) + static_cast<uint64_t>(text[pos] - '0');
        ++pos;
    }
    value = acc;
    return true;
}

bool next_i64(string_view text, castle::size_type& pos, int64_t& value) noexcept
{
    pos = skip_spaces(text, pos);
    if (pos >= text.size())
    {
        return false;
    }
    bool neg = false;
    if (text[pos] == '-')
    {
        neg = true;
        ++pos;
    }
    uint64_t mag = 0U;
    if (!next_u64(text, pos, mag))
    {
        return false;
    }
    value = neg ? -static_cast<int64_t>(mag) : static_cast<int64_t>(mag);
    return true;
}

bool skip_token(string_view text, castle::size_type& pos) noexcept
{
    pos = skip_spaces(text, pos);
    if (pos >= text.size())
    {
        return false;
    }
    while ((pos < text.size()) && (text[pos] != ' ') && (text[pos] != '\t') && (text[pos] != '\n'))
    {
        ++pos;
    }
    return true;
}

template <castle::size_type N>
castle::size_type read_small_proc_file(const char* path, castle::dsa::array<char, N>& buffer) noexcept
{
    static_assert(N > 1U, "proc buffer must hold at least 2 bytes");
    castle::io::file::basic_file file;
    if (file.open(castle::io::file::file_config(path, true)) != castle::status::ok)
    {
        buffer[0U] = '\0';
        return 0U;
    }
    castle::size_type total = 0U;
    while (total + 1U < N)
    {
        castle::size_type got = 0U;
        castle::dsa::array_view<char> window(buffer.data(), N);
        castle::dsa::array_view<char> tail = window.subview(total, N - 1U - total);
        const castle::status status = file.read_some(tail.data(), tail.size(), got);
        if ((status != castle::status::ok) || (got == 0U))
        {
            break;
        }
        total += got;
    }
    static_cast<void>(file.close());
    buffer[total] = '\0';
    return total;
}

/**
 * @brief Parses one `cpu` or `cpu<N>` line from `/proc/stat` (matching cpu_utils jiffy formula).
 */
bool parse_proc_stat_cpu_line(string_view line,
                              int32_t& core_id,
                              uint64_t& idle_out,
                              uint64_t& total_out) noexcept
{
    if ((line.size() < 4U) || (line.substr(0U, 3U) != string_view("cpu")))
    {
        return false;
    }
    castle::size_type pos = 3U;
    if (line[pos] == ' ')
    {
        core_id = -1;
    }
    else if (is_digit(line[pos]))
    {
        uint64_t id = 0U;
        if (!next_u64(line, pos, id))
        {
            return false;
        }
        core_id = static_cast<int32_t>(id);
    }
    else
    {
        return false;
    }

    castle::dsa::array<uint64_t, 8U> fields{};
    castle::size_type count = 0U;
    for (; count < fields.size(); ++count)
    {
        if (!next_u64(line, pos, fields[count]))
        {
            break;
        }
    }
    if (count < 4U)
    {
        return false;
    }
    idle_out = fields[3U] + ((count > 4U) ? fields[4U] : 0U);
    total_out = 0U;
    for (castle::size_type i = 0U; i < count; ++i)
    {
        total_out += fields[i];
    }
    return true;
}

/**
 * @brief Parses `/proc/self/task/<tid>/stat`: comm, utime+stime (14,15), priority (18), cpu (39).
 */
bool parse_task_stat(uint32_t tid, statistic::thread_cpu_stat& out) noexcept
{
    castle::string_builder<64U> path;
    path.build("/proc/self/task/", tid, "/stat");
    castle::dsa::array<char, 512U> buf{};
    const castle::size_type len = read_small_proc_file(path.c_str(), buf);
    if (len == 0U)
    {
        return false;
    }

    const string_view content(buf.data(), len);
    castle::size_type open_paren = len;
    castle::size_type close_paren = len;
    for (castle::size_type i = 0U; i < len; ++i)
    {
        if ((content[i] == '(') && (open_paren == len))
        {
            open_paren = i;
        }
        if (content[i] == ')')
        {
            close_paren = i;
        }
    }
    if ((open_paren == len) || (close_paren == len) || (close_paren <= open_paren))
    {
        return false;
    }

    out.thread_id = tid;
    const castle::size_type name_len = close_paren - open_paren - 1U;
    static_cast<void>(out.name.assign(content.substr(open_paren + 1U, name_len)));

    // Field 3 (`state`) starts right after ')'.
    castle::size_type pos = close_paren + 1U;
    uint64_t utime = 0U;
    uint64_t stime = 0U;
    int64_t priority = 0;
    int64_t processor = -1;
    for (uint32_t field = 3U; field <= 39U; ++field)
    {
        if (field == 14U)
        {
            if (!next_u64(content, pos, utime))
            {
                return false;
            }
        }
        else if (field == 15U)
        {
            if (!next_u64(content, pos, stime))
            {
                return false;
            }
        }
        else if (field == 18U)
        {
            if (!next_i64(content, pos, priority))
            {
                return false;
            }
        }
        else if (field == 39U)
        {
            if (!next_i64(content, pos, processor))
            {
                processor = -1;
            }
        }
        else
        {
            if (!skip_token(content, pos))
            {
                if (field < 18U)
                {
                    return false;
                }
                break;
            }
        }
    }

    out.execution_units = utime + stime;
    out.priority = static_cast<int16_t>(priority);
    out.cpu_core = static_cast<int16_t>(processor);
    return true;
}

#endif // CASTLE_USING_POSIX_APIS && !CASTLE_USING_ZEPHYR

#if CASTLE_USING_ZEPHYR && defined(CONFIG_THREAD_MONITOR) && defined(CONFIG_THREAD_RUNTIME_STATS)

struct zephyr_walk_ctx
{
    castle::dsa::vector<statistic::thread_cpu_stat, statistic::max_threads>* out;
};

void collect_zephyr_thread_cb(const struct k_thread* thread, void* user_data) noexcept
{
    zephyr_walk_ctx* ctx = static_cast<zephyr_walk_ctx*>(user_data);
    if ((ctx == nullptr) || (ctx->out == nullptr) || (ctx->out->size() >= statistic::max_threads))
    {
        return;
    }
    const k_tid_t tid = const_cast<k_tid_t>(thread);
    k_thread_runtime_stats_t stats{};
    if (k_thread_runtime_stats_get(tid, &stats) != 0)
    {
        return;
    }
    statistic::thread_cpu_stat entry{};
    entry.thread_id = static_cast<uint32_t>(castle::bit_cast<uintptr_t>(thread) & 0xFFFFFFFFULL);
    entry.priority = static_cast<int16_t>(k_thread_priority_get(tid));
    entry.cpu_core = 0;
    entry.execution_units = stats.execution_cycles;
    #if defined(CONFIG_THREAD_NAME)
    const char* tname = k_thread_name_get(tid);
    if ((tname != nullptr) && (tname[0U] != '\0'))
    {
        static_cast<void>(entry.name.assign(tname));
    }
    else
    {
        static_cast<void>(entry.name.assign("unnamed"));
    }
    #else
    static_cast<void>(entry.name.assign("k_thread"));
    #endif
    static_cast<void>(ctx->out->push_back(entry));
}

#endif // CASTLE_USING_ZEPHYR && CONFIG_THREAD_MONITOR && CONFIG_THREAD_RUNTIME_STATS

} // namespace

statistic::statistic(const config::statistic_config& config, data::store& store) noexcept
    : feature(store, tag)
    , config_(config)
{
}

castle::status statistic::init() noexcept
{
    if (!cpu_worker_.initialized())
    {
        log::error(tag, "CPU monitor thread failed to start");
        return castle::status::system_call_error;
    }
    cpu_worker_.set_thread_name("gnss_cpu_mon");

    if (config_.expected_pvt_period.count() > 0)
    {
        for (port_index idx = 0U; idx < max_ports; ++idx)
        {
            pvt_ports_[idx].auto_period = config_.expected_pvt_period;
        }
    }
    subscribe_all_ports<data::location>();
    subscribe_global<data::hal_status>();
    const castle::status attached = attach();
    if (attached != castle::status::ok)
    {
        return attached;
    }
    handler_type::set_thread_name("gnss_stat");

    if (config_.enabled_on_boot)
    {
        return enable();
    }
    log::info(tag, "ready (disabled; call statistic::enable() at runtime)");
    return castle::status::ok;
}

void statistic::update(gnss::milliseconds delta) noexcept
{
    if (!active() || !enabled_.load(castle::memory_order_acquire))
    {
        cpu_elapsed_ = gnss::milliseconds(0);
        report_elapsed_ = gnss::milliseconds(0);
        return;
    }

    if (config_.cpu_sample_period.count() > 0)
    {
        cpu_elapsed_ += delta;
        if (cpu_elapsed_ >= config_.cpu_sample_period)
        {
            cpu_elapsed_ = gnss::milliseconds(0);
            if (!cpu_sample_posted_.exchange(true, castle::memory_order_acq_rel)
                && (cpu_worker_.post_event([this]() noexcept { sample_cpu(); }) != castle::status::ok))
            {
                cpu_sample_posted_.store(false, castle::memory_order_release);
            }
        }
    }

    if (config_.report_period.count() > 0)
    {
        report_elapsed_ += delta;
        if (report_elapsed_ >= config_.report_period)
        {
            report_elapsed_ = gnss::milliseconds(0);
            if (!report_posted_.exchange(true, castle::memory_order_acq_rel)
                && (post([this]() noexcept { emit_report(); }) != castle::status::ok))
            {
                report_posted_.store(false, castle::memory_order_release);
            }
        }
    }
}

castle::status statistic::enable() noexcept
{
    if (!active() && (this->power() != core::power_state::suspended))
    {
        return castle::status::invalid_state;
    }
    if (enabled_.exchange(true, castle::memory_order_acq_rel))
    {
        return castle::status::ok;
    }
    static_cast<void>(cpu_worker_.post_event([this]() noexcept
    {
        reset_cpu_baseline();
        sample_cpu();
    }));
    return post([this]() noexcept { handle_enable(); });
}

castle::status statistic::disable() noexcept
{
    if (!active() && (this->power() != core::power_state::suspended))
    {
        return castle::status::invalid_state;
    }
    if (!enabled_.exchange(false, castle::memory_order_acq_rel))
    {
        return castle::status::ok;
    }
    return post([this]() noexcept { handle_disable(); });
}

castle::status statistic::reset() noexcept
{
    if (!active() && (this->power() != core::power_state::suspended))
    {
        return castle::status::invalid_state;
    }
    static_cast<void>(cpu_worker_.post_event([this]() noexcept { reset_cpu_baseline(); }));
    return post([this]() noexcept { handle_reset(); });
}

bool statistic::enabled() const noexcept
{
    return enabled_.load(castle::memory_order_acquire);
}

castle_ext::data::snapshot<statistic::report> statistic::latest_report() const noexcept
{
    store_.record_request(data::resource_id::statistic_query);
    return report_slot_.get_snapshot();
}

void statistic::on_updates(const update_set& changes) noexcept
{
    if (!enabled_.load(castle::memory_order_acquire))
    {
        return;
    }
    if (changes.contains<data::hal_status>())
    {
        const data::snapshot<data::hal_status> status = store_.get_snapshot_untracked<data::hal_status>();
        if (status->mode_generation != last_mode_generation_)
        {
            last_mode_generation_ = status->mode_generation;
            clear_prev_pvt();
        }
        for (port_index idx = 0U; idx < max_ports; ++idx)
        {
            const data::port_status& p = status->ports[idx];
            if (!p.open || (p.open_count != pvt_ports_[idx].last_open_count))
            {
                pvt_ports_[idx].last_open_count = p.open_count;
                pvt_ports_[idx].has_prev = false;
            }
        }
    }
    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        if (changes.contains<data::location>(idx))
        {
            record_pvt_sample(idx);
        }
    }
    harvest_resource_requests();
}

void statistic::on_suspend() noexcept
{
    clear_prev_pvt();
}

void statistic::on_resume() noexcept
{
    clear_prev_pvt();
    if (enabled_.load(castle::memory_order_acquire))
    {
        static_cast<void>(cpu_worker_.post_event([this]() noexcept
        {
            reset_cpu_baseline();
            sample_cpu();
        }));
    }
}

void statistic::on_shutdown() noexcept
{
    enabled_.store(false, castle::memory_order_release);
    static_cast<void>(cpu_worker_.shutdown());
}

void statistic::handle_enable() noexcept
{
    reset_feature_session();
    log::info(tag, "enabled (report ", config_.report_period.count(), " ms, cpu ",
              config_.cpu_sample_period.count(), " ms, expected PVT ", config_.expected_pvt_period.count(), " ms)");
}

void statistic::handle_disable() noexcept
{
    harvest_resource_requests();
    emit_report();
    log::info(tag, "disabled");
}

void statistic::handle_reset() noexcept
{
    reset_feature_session();
    log::info(tag, "counters and jitter digest reset");
}

void statistic::clear_prev_pvt() noexcept
{
    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        pvt_ports_[idx].has_prev = false;
    }
}

void statistic::reset_feature_session() noexcept
{
    resources_.clear();
    const data::snapshot<data::hal_status> hal = store_.get_snapshot_untracked<data::hal_status>();
    last_mode_generation_ = hal->mode_generation;
    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        port_jitter_state& state = pvt_ports_[idx];
        state.digest.clear();
        state.has_prev = false;
        state.last_open_count = hal->ports[idx].open_count;
        if (config_.expected_pvt_period.count() > 0)
        {
            state.auto_period = config_.expected_pvt_period;
        }
        const data::snapshot<data::location> pvt = store_.get_snapshot_untracked<data::location>(idx);
        state.last_generation = pvt.generation();
    }
    for (castle::size_type i = 0U; i < data::resource_count; ++i)
    {
        last_request_counts_[i] = store_.request_count(static_cast<data::resource_id>(i));
    }
}

void statistic::record_pvt_sample(port_index port_idx) noexcept
{
    if (port_idx >= max_ports)
    {
        return;
    }
    port_jitter_state& state = pvt_ports_[port_idx];
    const data::snapshot<data::location> pvt = store_.get_snapshot_untracked<data::location>(port_idx);
    const uint32_t gen = pvt.generation();
    if ((gen == 0U) || (gen == state.last_generation))
    {
        return;
    }
    const uint32_t gen_step = (state.last_generation == 0U) ? 1U : (gen - state.last_generation);
    state.last_generation = gen;

    const gnss::milliseconds rx = pvt->received_at;
    const data::tow_milliseconds itow = pvt->gps_time_of_week;
    if (!state.has_prev)
    {
        state.prev_rx = rx;
        state.prev_itow = itow;
        state.has_prev = true;
        return;
    }

    const int64_t interval_ms = (rx - state.prev_rx).count();
    state.prev_rx = rx;

    int64_t expected_ms = config_.expected_pvt_period.count();
    if (expected_ms <= 0)
    {
        if (itow.count() > state.prev_itow.count())
        {
            const uint32_t tow_span = itow.count() - state.prev_itow.count();
            const uint32_t single_epoch = (gen_step > 1U) ? (tow_span / gen_step) : tow_span;
            if ((single_epoch >= 20U) && (single_epoch <= 5000U))
            {
                state.auto_period = gnss::milliseconds(static_cast<int64_t>(single_epoch));
            }
        }
        expected_ms = state.auto_period.count();
    }
    state.prev_itow = itow;

    if (gen_step > 1U)
    {
        // Coalesced publications on this port between wake-ups span `gen_step` nominal epochs.
        expected_ms *= static_cast<int64_t>(gen_step);
    }

    if ((interval_ms < 0) || (expected_ms <= 0))
    {
        return;
    }
    const float jitter_ms = castle::math::abs(static_cast<float>(interval_ms - expected_ms));
    static_cast<void>(state.digest.add(jitter_ms));
}

statistic::pvt_jitter_stat statistic::summarize_port_jitter(port_index port_idx) noexcept
{
    pvt_jitter_stat out{};
    out.port = port_idx;
    if (port_idx >= max_ports)
    {
        return out;
    }
    port_jitter_state& state = pvt_ports_[port_idx];
    out.samples = state.digest.total();
    out.expected_period =
        (config_.expected_pvt_period.count() > 0) ? config_.expected_pvt_period : state.auto_period;
    if (!state.digest.empty())
    {
        out.min_ms = state.digest.min();
        out.max_ms = state.digest.max();
        out.mean_ms = state.digest.mean();
        out.cep50_ms = state.digest.quantile(0.50F);
        out.cep68_ms = state.digest.quantile(0.68F);
        out.cep95_ms = state.digest.quantile(0.95F);
        out.cep99_ms = state.digest.quantile(0.99F);
        out.within_10ms = state.digest.cdf(10.0F);
        out.within_25ms = state.digest.cdf(25.0F);
        out.within_35ms = state.digest.cdf(35.0F);
    }
    return out;
}

void statistic::harvest_resource_requests() noexcept
{
    for (castle::size_type i = 0U; i < data::resource_count; ++i)
    {
        const data::resource_id id = static_cast<data::resource_id>(i);
        const uint32_t current = store_.request_count(id);
        const uint32_t delta = current - last_request_counts_[i];
        last_request_counts_[i] = current;
        if (delta != 0U)
        {
            static_cast<void>(resources_.add(id, delta));
        }
    }
}

void statistic::emit_report() noexcept
{
    report_posted_.store(false, castle::memory_order_release);
    harvest_resource_requests();

    report snap{};
    snap.stamp = monotonic_now();
    snap.enabled = enabled_.load(castle::memory_order_acquire);
    snap.cpu = *cpu_slot_.get_snapshot();

    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        snap.port_jitter[idx] = summarize_port_jitter(idx);
    }
    snap.jitter = snap.port_jitter[control_port];

    snap.total_requests = resources_.total();
    castle::dsa::array<top_k_type::entry_type, top_reported> heaviest{};
    const castle::size_type top_count =
        resources_.top(castle::dsa::array_view<top_k_type::entry_type>(heaviest.data(), top_reported));
    for (castle::size_type i = 0U; i < top_count; ++i)
    {
        resource_usage item{};
        item.id = heaviest[i].key;
        item.count = heaviest[i].count;
        item.guaranteed = heaviest[i].guaranteed();
        static_cast<void>(snap.top_resources.push_back(item));
    }

    static_cast<void>(report_slot_.publish(snap));

    // 1) CPU usage summary + active threads.
    castle::string_builder<480U> line;
    line.append("cpu: cores=").append(snap.cpu.online_cores);
    line.append(" total=").append(static_cast<double>(snap.cpu.system_usage_percent), 2U).append('%');
    line.append(" threads=").append(snap.cpu.threads.size());
    for (castle::size_type i = 0U; (i < snap.cpu.threads.size()) && (i < 6U); ++i)
    {
        const thread_cpu_stat& thr = snap.cpu.threads[i];
        line.append(" | ").append(thr.name).append("(tid=").append(thr.thread_id);
        line.append(",prio=").append(static_cast<int32_t>(thr.priority));
        line.append(")=").append(static_cast<double>(thr.usage_percent), 2U).append('%');
    }
    log::info(tag, line);

    // 2) Incoming PVT arrival jitter summary per UART port (t-digest quantiles + CDF thresholds).
    bool any_samples = false;
    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        if (snap.port_jitter[idx].samples != 0U)
        {
            any_samples = true;
            break;
        }
    }
    for (port_index idx = 0U; idx < max_ports; ++idx)
    {
        const pvt_jitter_stat& jstat = snap.port_jitter[idx];
        if ((jstat.samples == 0U) && (any_samples || (idx != control_port)))
        {
            continue;
        }
        line.clear();
        line.append("pvt_jitter: port=").append(jstat.port);
        line.append(" n=").append(jstat.samples);
        line.append(" period_ms=").append(jstat.expected_period.count());
        if (jstat.samples != 0U)
        {
            line.append(" cep50=").append(static_cast<double>(jstat.cep50_ms), 2U).append("ms");
            line.append(" cep68=").append(static_cast<double>(jstat.cep68_ms), 2U).append("ms");
            line.append(" cep95=").append(static_cast<double>(jstat.cep95_ms), 2U).append("ms");
            line.append(" cep99=").append(static_cast<double>(jstat.cep99_ms), 2U).append("ms");
            line.append(" max=").append(static_cast<double>(jstat.max_ms), 2U).append("ms");
            line.append(" cdf(<=10ms)=").append(static_cast<double>(jstat.within_10ms * 100.0F), 1U).append('%');
            line.append(" cdf(<=25ms)=").append(static_cast<double>(jstat.within_25ms * 100.0F), 1U).append('%');
            line.append(" cdf(<=35ms)=").append(static_cast<double>(jstat.within_35ms * 100.0F), 1U).append('%');
        }
        log::info(tag, line);
    }

    // 3) Top-3 most requested resources / APIs (Space-Saving top_k).
    line.clear();
    line.append("top_resources: total=").append(snap.total_requests);
    for (castle::size_type i = 0U; i < snap.top_resources.size(); ++i)
    {
        const resource_usage& res = snap.top_resources[i];
        line.append(" #").append(i + 1U).append('=').append(data::to_string(res.id));
        line.append('(').append(res.count).append(')');
    }
    log::info(tag, line);
}

void statistic::reset_cpu_baseline() noexcept
{
    cpu_baseline_valid_ = false;
    prev_threads_.clear();
    prev_all_cycles_ = 0U;
    prev_total_core_ = core_counters{};
    for (core_counters& core : prev_cores_)
    {
        core = core_counters{};
    }
}

uint64_t statistic::lookup_prev_thread(uint32_t thread_id, bool& found) const noexcept
{
    for (castle::size_type i = 0U; i < prev_threads_.size(); ++i)
    {
        if (prev_threads_[i].thread_id == thread_id)
        {
            found = true;
            return prev_threads_[i].execution_units;
        }
    }
    found = false;
    return 0U;
}

void statistic::sample_cpu() noexcept
{
    cpu_sample_posted_.store(false, castle::memory_order_release);

    cpu_summary summary{};
    summary.sampled_at = monotonic_now();

#if CASTLE_USING_ZEPHYR
    summary.online_cores = 1U;
    uint64_t all_cycles = 0U;
    #if defined(CONFIG_THREAD_RUNTIME_STATS)
    k_thread_runtime_stats_t total_stats{};
    if (k_thread_runtime_stats_all_get(&total_stats) == 0)
    {
        all_cycles = total_stats.execution_cycles;
    }
    #endif
    summary.total_execution_units = all_cycles;

    #if defined(CONFIG_THREAD_MONITOR) && defined(CONFIG_THREAD_RUNTIME_STATS)
    zephyr_walk_ctx walk{&summary.threads};
    k_thread_foreach(&collect_zephyr_thread_cb, &walk);
    #endif

    const uint64_t window_total =
        (cpu_baseline_valid_ && (all_cycles >= prev_all_cycles_)) ? (all_cycles - prev_all_cycles_) : all_cycles;

    #if defined(CONFIG_CPU_LOAD_METRIC)
    const int load = cpu_load_metric_get(0);
    if (load >= 0)
    {
        summary.system_usage_percent = castle::math::clamp(static_cast<float>(load), 0.0F, 100.0F);
        summary.core_usage_percent[0U] = summary.system_usage_percent;
    }
    #endif

    castle::dsa::vector<prev_thread_entry, max_threads> next_prev{};
    for (castle::size_type i = 0U; i < summary.threads.size(); ++i)
    {
        thread_cpu_stat& thr = summary.threads[i];
        bool found = false;
        const uint64_t prev_units = lookup_prev_thread(thr.thread_id, found);
        thr.window_units = (cpu_baseline_valid_ && found && (thr.execution_units >= prev_units))
                         ? (thr.execution_units - prev_units)
                         : thr.execution_units;
        if (window_total > 0U)
        {
            thr.usage_percent = castle::math::clamp(
                static_cast<float>((static_cast<double>(thr.window_units) * 100.0) / static_cast<double>(window_total)),
                0.0F,
                100.0F);
        }
        prev_thread_entry saved{};
        saved.thread_id = thr.thread_id;
        saved.execution_units = thr.execution_units;
        static_cast<void>(next_prev.push_back(saved));
    }
    prev_threads_ = next_prev;
    prev_all_cycles_ = all_cycles;
    cpu_baseline_valid_ = true;

#elif CASTLE_USING_POSIX_APIS
    const int64_t online = static_cast<int64_t>(::sysconf(_SC_NPROCESSORS_ONLN));
    summary.online_cores = (online > 0) ? static_cast<uint32_t>(online) : 1U;

    castle::dsa::array<char, 4096U> stat_buf{};
    const castle::size_type stat_len = read_small_proc_file("/proc/stat", stat_buf);
    const string_view stat_text(stat_buf.data(), stat_len);
    core_counters cur_total{};
    castle::dsa::array<core_counters, max_cores> cur_cores{};
    uint32_t parsed_cores = 0U;

    castle::size_type line_start = 0U;
    while (line_start < stat_len)
    {
        castle::size_type line_end = line_start;
        while ((line_end < stat_len) && (stat_text[line_end] != '\n'))
        {
            ++line_end;
        }
        int32_t core_id = -1;
        uint64_t idle = 0U;
        uint64_t total = 0U;
        if (parse_proc_stat_cpu_line(stat_text.substr(line_start, line_end - line_start), core_id, idle, total))
        {
            if (core_id < 0)
            {
                cur_total.idle = idle;
                cur_total.total = total;
            }
            else if (static_cast<castle::size_type>(core_id) < max_cores)
            {
                const castle::size_type idx = static_cast<castle::size_type>(core_id);
                cur_cores[idx].idle = idle;
                cur_cores[idx].total = total;
                if ((idx + 1U) > parsed_cores)
                {
                    parsed_cores = static_cast<uint32_t>(idx + 1U);
                }
            }
            else
            {
                // Ignore core indices beyond `max_cores`.
            }
        }
        line_start = (line_end < stat_len) ? (line_end + 1U) : stat_len;
    }

    uint64_t total_jiffies_diff = 0U;
    if (cpu_baseline_valid_ && (cur_total.total > prev_total_core_.total))
    {
        total_jiffies_diff = cur_total.total - prev_total_core_.total;
        const uint64_t idle_diff =
            (cur_total.idle >= prev_total_core_.idle) ? (cur_total.idle - prev_total_core_.idle) : 0U;
        const double busy_ratio = 1.0 - (static_cast<double>(idle_diff) / static_cast<double>(total_jiffies_diff));
        summary.system_usage_percent = castle::math::clamp(static_cast<float>(busy_ratio * 100.0), 0.0F, 100.0F);
    }
    for (castle::size_type i = 0U; (i < parsed_cores) && (i < max_cores); ++i)
    {
        if (cpu_baseline_valid_ && (cur_cores[i].total > prev_cores_[i].total))
        {
            const uint64_t c_total = cur_cores[i].total - prev_cores_[i].total;
            const uint64_t c_idle =
                (cur_cores[i].idle >= prev_cores_[i].idle) ? (cur_cores[i].idle - prev_cores_[i].idle) : 0U;
            const double busy = 1.0 - (static_cast<double>(c_idle) / static_cast<double>(c_total));
            summary.core_usage_percent[i] = castle::math::clamp(static_cast<float>(busy * 100.0), 0.0F, 100.0F);
        }
        prev_cores_[i] = cur_cores[i];
    }
    prev_total_core_ = cur_total;
    summary.total_execution_units = cur_total.total;

    // Enumerate `/proc/self/task` directly via `SYS_getdents64` (zero heap allocation, unlike `opendir`).
    // linux_dirent64 layout: u64 d_ino (0), s64 d_off (8), u16 d_reclen (16), u8 d_type (18), char d_name[] (19).
    castle::io::fd::basic_fd task_dir;
    uint32_t dir_flags = static_cast<uint32_t>(O_RDONLY);
    #if defined(O_DIRECTORY)
    dir_flags |= static_cast<uint32_t>(O_DIRECTORY);
    #endif
    #if defined(O_CLOEXEC)
    dir_flags |= static_cast<uint32_t>(O_CLOEXEC);
    #endif
    if (task_dir.open("/proc/self/task", static_cast<int>(dir_flags), 0) == castle::status::ok)
    {
        alignas(8) castle::dsa::array<uint8_t, 2048U> dents{};
        while (summary.threads.size() < max_threads)
        {
            const auto raw_bytes =
                ::syscall(SYS_getdents64, task_dir.native_handle(), dents.data(), dents.size()); // NOLINT(cppcoreguidelines-pro-type-vararg)
            const auto bytes = static_cast<int64_t>(raw_bytes);
            if (bytes <= 0)
            {
                break;
            }
            const castle::size_type valid_bytes = static_cast<castle::size_type>(bytes);
            castle::size_type offset = 0U;
            while (((offset + 20U) <= valid_bytes) && (summary.threads.size() < max_threads))
            {
                const uint16_t reclen = castle::read_le16(&dents[offset + 16U]);
                if ((reclen < 20U) || ((offset + reclen) > valid_bytes))
                {
                    break;
                }
                const castle::size_type name_start = offset + 19U;
                const castle::size_type name_limit = offset + reclen;
                castle::dsa::string<24U> entry_name{};
                for (castle::size_type pos = name_start; (pos < name_limit) && (dents[pos] != 0U); ++pos)
                {
                    static_cast<void>(entry_name.push_back(static_cast<char>(dents[pos])));
                }
                uint32_t tid = 0U;
                thread_cpu_stat stat{};
                if (parse_u32_name(entry_name.view(), tid) && parse_task_stat(tid, stat))
                {
                    static_cast<void>(summary.threads.push_back(stat));
                }
                offset += reclen;
            }
        }
        static_cast<void>(task_dir.close());
    }

    const uint64_t per_core_jiffies =
        (summary.online_cores > 0U) ? (total_jiffies_diff / summary.online_cores) : total_jiffies_diff;
    castle::dsa::vector<prev_thread_entry, max_threads> next_prev{};
    for (castle::size_type i = 0U; i < summary.threads.size(); ++i)
    {
        thread_cpu_stat& thr = summary.threads[i];
        bool found = false;
        const uint64_t prev_units = lookup_prev_thread(thr.thread_id, found);
        thr.window_units = (cpu_baseline_valid_ && found && (thr.execution_units >= prev_units))
                         ? (thr.execution_units - prev_units)
                         : 0U;
        if (per_core_jiffies > 0U)
        {
            thr.usage_percent = castle::math::clamp(
                static_cast<float>((static_cast<double>(thr.window_units) * 100.0)
                                   / static_cast<double>(per_core_jiffies)),
                0.0F,
                100.0F);
        }
        prev_thread_entry saved{};
        saved.thread_id = thr.thread_id;
        saved.execution_units = thr.execution_units;
        static_cast<void>(next_prev.push_back(saved));
    }
    prev_threads_ = next_prev;
    cpu_baseline_valid_ = true;
#endif

    // Insertion sort by descending window usage (max_threads <= 24, avoids raw pointer arithmetic).
    for (castle::size_type i = 1U; i < summary.threads.size(); ++i)
    {
        const thread_cpu_stat key = summary.threads[i];
        castle::size_type j = i;
        while ((j > 0U) && thread_usage_more{}(key, summary.threads[j - 1U]))
        {
            summary.threads[j] = summary.threads[j - 1U];
            --j;
        }
        summary.threads[j] = key;
    }
    static_cast<void>(cpu_slot_.publish(summary));
}

} // namespace service
} // namespace gnss
