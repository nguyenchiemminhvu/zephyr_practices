/**
 * @file waypoint_list.hpp
 * @brief Records a waypoint list of pearls: one pearl whenever the vehicle moved >= 50 m.
 *
 * On each valid location (feature thread) the Vincenty distance and heading change to the last
 * pearl are computed on the WGS-84 solution; `should_store()` decides. Pearls live in a
 * fixed-capacity Castle ring buffer (oldest evicted). Periodically, and on suspend/shutdown,
 * the list is copied to a persist buffer and written as CSV by a worker_pool job, so file I/O
 * never runs on the feature thread in steady state.
 */
#ifndef GNSS_SERVICE_WAYPOINT_LIST_HPP
#define GNSS_SERVICE_WAYPOINT_LIST_HPP

#include "gnss/config/service_config.hpp"
#include "gnss/platform/worker_pool.hpp"
#include "gnss/service/feature.hpp"

#include "castle/dsa/array.hpp"
#include "castle/dsa/ring_buffer.hpp"
#include "castle/sync/atomic.hpp"

namespace gnss
{
namespace service
{

class waypoint_list final : public feature<waypoint_list, 16U>
{
    friend class feature<waypoint_list, 16U>;

public:
    static constexpr castle::size_type capacity = static_cast<castle::size_type>(GNSS_CFG_WAYPOINT_CAPACITY);

    struct waypoint
    {
        uint32_t sequence = 0U;
        gnss::milliseconds received_at{0};
        data::utc_timestamp utc{};
        data::geo_position wgs84{};
        data::geo_position position{};
        data::datum coordinate_datum = data::datum::wgs84;
        data::meters_per_second speed{0.0};
        data::degrees heading{0.0};
        data::meters distance{0.0};      /**< From the previous pearl. */
    };

    waypoint_list(const config::waypoint_list_config& config, data::store& store,
                  platform::worker_pool& workers) noexcept;

    castle::status init() noexcept;

    /** @brief Tick thread: requests a persistence pass every `persist_period_ticks`. */
    void update(core::tick_count ticks) noexcept;

    /** @brief Number of pearls recorded since start (thread-safe). */
    uint32_t recorded() const noexcept;

private:
    void on_updates(const update_set& changes) noexcept;
    void on_location_updated() noexcept;
    void on_suspend() noexcept;
    void on_shutdown() noexcept;
    bool should_store(data::meters distance, data::degrees heading_change) const noexcept;
    bool snapshot_for_persist() noexcept;
    void persist_async() noexcept;
    void persist_now() noexcept;
    void write_file() noexcept;

    const config::waypoint_list_config& config_;
    platform::worker_pool& workers_;

    // Feature-thread state.
    castle::dsa::ring_buffer<waypoint, capacity> chain_{};
    bool dirty_ = false;

    // Persist buffer: written by the feature thread while idle, read by the worker job.
    castle::dsa::array<waypoint, capacity> persist_buffer_{};
    castle::size_type persist_count_ = 0U;
    castle::atomic<bool> persist_busy_{false};

    castle::atomic<uint32_t> recorded_{0U};

    // Tick-thread state.
    uint32_t next_persist_tick_ = 0U;
};

} // namespace service
} // namespace gnss

#endif // GNSS_SERVICE_WAYPOINT_LIST_HPP
