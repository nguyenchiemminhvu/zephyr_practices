/**
 * @file feature.hpp
 * @brief CRTP base of service-layer features: own event-handler thread + data-store subscription.
 *
 * Notification path (never blocks the publisher):
 *
 *   store.publish(T) --> dispatcher_ (only subscribed types are bound)
 *                    --> pending_ inbox (coalesces; wakes once per empty->pending transition)
 *                    --> post drain() to this feature's castle::events::event_handler
 *   feature thread:  drain() -> Derived::on_updates(changes) -> read snapshots from the store
 *
 * The publisher thread only sets bits and, at most once per batch, posts one event, so a slow
 * feature never delays a receiver or another feature, and the event queue cannot overflow from
 * data updates. Power events run the Derived hooks on the feature thread and wait for them, so
 * suspend()/shutdown() return once the feature has flushed.
 *
 * Derived requirements: `void on_updates(const update_set&) noexcept` and, optionally,
 * `on_suspend()`, `on_resume()`, `on_shutdown()`; declare `friend class feature<Derived, N>`.
 */
#ifndef GNSS_SERVICE_FEATURE_HPP
#define GNSS_SERVICE_FEATURE_HPP

#include "gnss/common/log.hpp"
#include "gnss/common/sync.hpp"
#include "gnss/core/component.hpp"
#include "gnss/data/store.hpp"

#include "castle/core/status.hpp"
#include "castle/events/event_handler.hpp"
#include "castle/sync/atomic.hpp"
#include "castle/utility/forward.hpp"

#include <stdint.h>

namespace gnss
{
namespace service
{

template <typename Derived, castle::size_type EventCapacity = 16U>
class feature : public core::component<Derived>, protected castle::events::event_handler<EventCapacity>
{
public:
    castle::status suspend() noexcept
    {
        if (!this->lifecycle_.suspend())
        {
            return castle::status::ok;
        }
        return run_hook(hook::suspend);
    }

    /** @brief Only effective after suspend(); then processes the updates accumulated meanwhile. */
    castle::status resume() noexcept
    {
        if (!this->lifecycle_.resume())
        {
            return castle::status::ok;
        }
        const castle::status result = run_hook(hook::resume);
        static_cast<void>(post([this]() noexcept { drain(); }));
        return result;
    }

    castle::status shutdown() noexcept
    {
        if (!this->lifecycle_.stop())
        {
            return castle::status::ok;
        }
        if (attached_)
        {
            static_cast<void>(store_.remove_observer(&dispatcher_));
            attached_ = false;
        }
        const castle::status flushed = run_hook(hook::shutdown);
        const castle::status joined = handler_type::shutdown();
        return (flushed != castle::status::ok) ? flushed : joined;
    }

protected:
    using handler_type = castle::events::event_handler<EventCapacity>;
    using update_set = data::store::update_set_type;

    feature(data::store& store, const char* name) noexcept
        : store_(store)
        , name_(name)
    {
        pending_.set_wake([this]() noexcept { static_cast<void>(post([this]() noexcept { drain(); })); });
    }

    ~feature() = default;

    /** @brief Binds the data types this feature reacts to (call before attach()). */
    template <typename... Ts>
    void subscribe() noexcept
    {
        (dispatcher_.template bind<Ts>([this]() noexcept { pending_.notify(update_set::template of<Ts>()); }), ...);
    }

    /** @brief Registers with the store and marks the feature active (call from Derived::init()). */
    castle::status attach() noexcept
    {
        if (!handler_type::initialized())
        {
            log::error(name_, "event handler thread failed to start");
            return castle::status::system_call_error;
        }
        static_cast<void>(this->lifecycle_.activate());
        if (!store_.add_observer(&dispatcher_))
        {
            log::error(name_, "data store observer capacity exhausted");
            return castle::status::full;
        }
        attached_ = true;
        return castle::status::ok;
    }

    /** @brief Posts work to this feature's own thread. */
    template <typename Callable>
    castle::status post(Callable&& callable) noexcept
    {
        return handler_type::post_event(CASTLE_FORWARD<Callable>(callable));
    }

    bool active() const noexcept
    {
        return this->lifecycle_.is_active();
    }

    // Default hooks; Derived hides them when it needs to flush or re-initialise.
    void on_suspend() noexcept
    {
    }

    void on_resume() noexcept
    {
    }

    void on_shutdown() noexcept
    {
    }

    data::store& store_;
    const char* name_;

private:
    enum class hook : uint8_t
    {
        suspend,
        resume,
        shutdown
    };

    static constexpr gnss::milliseconds hook_timeout{1000};

    void drain() noexcept
    {
        if (!active())
        {
            // Leave the bits pending: no further wake-ups until resume() drains them.
            return;
        }
        const update_set changes = pending_.take();
        if (!changes.empty())
        {
            derived().on_updates(changes);
        }
    }

    castle::status run_hook(hook which) noexcept
    {
        const uint32_t ticket = hook_requested_.fetch_add(1U, castle::memory_order_acq_rel) + 1U;
        const castle::status posted = post([this, which, ticket]() noexcept
        {
            switch (which)
            {
                case hook::suspend:
                {
                    derived().on_suspend();
                    break;
                }
                case hook::resume:
                {
                    derived().on_resume();
                    break;
                }
                case hook::shutdown:
                {
                    derived().on_shutdown();
                    break;
                }
            }
            hook_completed_.store(ticket, castle::memory_order_release);
        });
        if (posted != castle::status::ok)
        {
            return posted;
        }
        const bool done = sync::wait_until([this, ticket]() noexcept
        {
            return hook_completed_.load(castle::memory_order_acquire) >= ticket;
        }, hook_timeout);
        if (!done)
        {
            log::warning(name_, "power hook did not complete within ", hook_timeout.count(), " ms");
            return castle::status::time_out;
        }
        return castle::status::ok;
    }

    Derived& derived() noexcept
    {
        return static_cast<Derived&>(*this);
    }

    data::store::dispatcher_type dispatcher_{};
    data::store::inbox_type pending_{};
    bool attached_ = false;
    castle::atomic<uint32_t> hook_requested_{0U};
    castle::atomic<uint32_t> hook_completed_{0U};
};

} // namespace service
} // namespace gnss

#endif // GNSS_SERVICE_FEATURE_HPP
