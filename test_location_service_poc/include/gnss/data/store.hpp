/**
 * @file store.hpp
 * @brief Central data store: castle_ext::data::data_pool plus a publication lock.
 *
 * `data_slot` accepts one writer at a time per value type. Several threads may legitimately
 * publish the same type (two receiver ports both emitting NAV-PVT, time from PVT and TIMEUTC),
 * so publications are serialized here. Readers never lock: snapshots are wait-free.
 * Observers are notified synchronously inside publish(); they must return quickly (the service
 * features only post an event to their own thread).
 */
#ifndef GNSS_DATA_STORE_HPP
#define GNSS_DATA_STORE_HPP

#include "gnss/common/sync.hpp"
#include "gnss/data/types.hpp"

#include "castle/core/status.hpp"
#include "castle_ext/data/data_pool.hpp"

namespace gnss
{
namespace data
{

/** @brief Maximum observers attached to the store (features, IPC bridges, ...). */
static constexpr castle::size_type max_observers = 8U;

using pool_type = castle_ext::data::data_pool<
    max_observers,
    castle_ext::data::data_slot<location, 4U>,
    castle_ext::data::data_slot<satellites, 2U>,
    castle_ext::data::data_slot<dop, 2U>,
    castle_ext::data::data_slot<timing, 2U>,
    castle_ext::data::data_slot<attitude, 2U>,
    castle_ext::data::data_slot<dead_reckoning, 2U>,
    castle_ext::data::data_slot<dead_reckoning_input, 2U>,
    castle_ext::data::data_slot<raw_measurements, 2U>,
    castle_ext::data::data_slot<rxm_tm, 2U>,
    castle_ext::data::data_slot<monitor, 2U>,
    castle_ext::data::data_slot<security, 2U>,
    castle_ext::data::data_slot<datum_info, 2U>,
    castle_ext::data::data_slot<nmea_data, 2U>,
    castle_ext::data::data_slot<hal_status, 3U>,
    castle_ext::data::data_slot<receiver_info, 2U>,
    castle_ext::data::data_slot<diagnostic_status, 2U>>;

template <typename T>
using snapshot = castle_ext::data::snapshot<T>;

class store
{
public:
    using update_set_type = pool_type::update_set_type;
    using observer_type = pool_type::observer_type;
    using inbox_type = pool_type::inbox_type;
    using dispatcher_type = pool_type::dispatcher_type;

    store() noexcept = default;
    store(const store&) = delete;
    store& operator=(const store&) = delete;

    /** @brief Registers an observer; call during initialization. */
    bool add_observer(observer_type* observer) noexcept
    {
        sync::scoped_lock guard(lock_);
        return pool_.add_observer(observer);
    }

    bool remove_observer(observer_type* observer) noexcept
    {
        sync::scoped_lock guard(lock_);
        return pool_.remove_observer(observer);
    }

    /**
     * @brief Publishes a new value and notifies observers.
     * @return status::full when readers still hold every spare buffer of the slot (value dropped).
     */
    template <typename T>
    castle::status publish(const T& value) noexcept
    {
        sync::scoped_lock guard(lock_);
        const castle::status result = pool_.publish(value);
        if (result != castle::status::ok)
        {
            dropped_.fetch_add(1U, castle::memory_order_relaxed);
        }
        return result;
    }

    /** @brief Zero-copy read of the latest value (default value, generation 0, before any publish). */
    template <typename T>
    snapshot<T> get_snapshot() const noexcept
    {
        return pool_.get_snapshot<T>();
    }

    uint32_t dropped() const noexcept
    {
        return dropped_.load(castle::memory_order_relaxed);
    }

private:
    pool_type pool_{};
    sync::mutex lock_{};
    castle::atomic<uint32_t> dropped_{0U};
};

} // namespace data
} // namespace gnss

#endif // GNSS_DATA_STORE_HPP
