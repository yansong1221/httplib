#include "httplib/server/middleware/rate_limit.hpp"
#include "beast_alias.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#include "httplib/util/string_hash.hpp"
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace httplib::server::middleware
{

    namespace
    {
        constexpr std::size_t kShardCount = 32;
    }

    class rate_limit_middleware::impl
    {
      public:
        using clock = std::chrono::steady_clock;
        using time_point = clock::time_point;
        using duration = clock::duration;

        struct bucket
        {
            uint32_t count = 0;
            time_point window_start;
            time_point last_seen;
        };

        struct shard
        {
            std::mutex mutex;
            util::string_map<bucket> buckets;
            time_point last_sweep {};
        };

        uint32_t max_requests;
        duration window;
        std::array<shard, kShardCount> shards;
        std::atomic<std::size_t> total_tracked { 0 };

        std::size_t max_tracked = 8192;
        duration idle_expiration;
        capacity_action action = capacity_action::evict_oldest;

        impl(uint32_t max, duration w) : max_requests(max), window(w), idle_expiration(w) {}

        shard&
        shard_for(std::string_view ip) noexcept
        {
            auto const h = util::string_view_hash {}(ip);
            return shards[h & (kShardCount - 1)];
        }

        /// 在已持有 s.mutex 时调用；按 idle_expiration 节流回收空闲桶。
        void
        sweep(shard& s, time_point now)
        {
            if (idle_expiration <= duration::zero())
            {
                return;
            }
            if (s.last_sweep != time_point {} && now - s.last_sweep < idle_expiration)
            {
                return;
            }
            s.last_sweep = now;

            for (auto it = s.buckets.begin(); it != s.buckets.end();)
            {
                if (now - it->second.last_seen > idle_expiration)
                {
                    it = s.buckets.erase(it);
                    total_tracked.fetch_sub(1, std::memory_order_release);
                }
                else
                {
                    ++it;
                }
            }
        }

        /// 全表淘汰最久未访问的桶。调用方不得持有任何 shard mutex。
        bool
        evict_oldest_global()
        {
            std::vector<std::unique_lock<std::mutex>> locks;
            locks.reserve(shards.size());
            for (auto& s : shards)
            {
                locks.emplace_back(s.mutex);
            }

            shard* victim_shard = nullptr;
            util::string_map<bucket>::iterator victim;
            for (auto& s : shards)
            {
                for (auto it = s.buckets.begin(); it != s.buckets.end(); ++it)
                {
                    if (!victim_shard || it->second.last_seen < victim->second.last_seen)
                    {
                        victim_shard = &s;
                        victim = it;
                    }
                }
            }
            if (!victim_shard)
            {
                return false;
            }

            victim_shard->buckets.erase(victim);
            total_tracked.fetch_sub(1, std::memory_order_release);
            return true;
        }
    };

    rate_limit_middleware::rate_limit_middleware(uint32_t max_requests, std::chrono::steady_clock::duration window)
        : impl_(std::make_shared<impl>(max_requests, window))
    {
    }

    rate_limit_middleware::~rate_limit_middleware() = default;

    rate_limit_middleware&
    rate_limit_middleware::max_tracked_clients(std::size_t n)
    {
        impl_->max_tracked = n;
        return *this;
    }

    rate_limit_middleware&
    rate_limit_middleware::idle_expiration(std::chrono::steady_clock::duration d)
    {
        impl_->idle_expiration = d;
        return *this;
    }

    rate_limit_middleware&
    rate_limit_middleware::when_full(capacity_action action)
    {
        impl_->action = action;
        return *this;
    }

    std::size_t
    rate_limit_middleware::tracked_clients() const
    {
        return impl_->total_tracked.load(std::memory_order_acquire);
    }

    bool
    rate_limit_middleware::before(request& req, response& resp)
    {
        auto ip = req.get_client_ip().to_string();
        auto now = std::chrono::steady_clock::now();
        auto& s = impl_->shard_for(ip);
        std::unique_lock lock(s.mutex);
        impl_->sweep(s, now);

        auto iter = s.buckets.find(ip);
        if (iter == s.buckets.end())
        {
            // 先原子预留一个全局名额，命中不同分片的请求不会一起越过 max_tracked。
            for (;;)
            {
                auto count = impl_->total_tracked.load(std::memory_order_acquire);
                if (count < impl_->max_tracked
                    && impl_->total_tracked.compare_exchange_weak(
                           count, count + 1, std::memory_order_acq_rel, std::memory_order_acquire))
                {
                    break;
                }

                if (impl_->action == capacity_action::reject)
                {
                    auto retry_after = std::chrono::duration_cast<std::chrono::seconds>(impl_->window).count();
                    resp.set(std::string_view("Retry-After"), std::to_string(retry_after));
                    resp.set_json_content(
                        {
                            { "error", "rate limit client table is full" }
                    },
                        status::too_many_requests);
                    return false;
                }

                // 腾位而不是放行：否则 IP 轮换的攻击者能完全绕过限流。
                lock.unlock();
                impl_->evict_oldest_global();
                lock.lock();
            }
            iter = s.buckets.emplace(ip, impl::bucket { 0, now, now }).first;
        }

        auto& b = iter->second;
        b.last_seen = now;

        if (now - b.window_start > impl_->window)
        {
            b.window_start = now;
            b.count = 0;
        }

        if (b.count >= impl_->max_requests)
        {
            auto retry_after
                = std::chrono::duration_cast<std::chrono::seconds>((b.window_start + impl_->window) - now).count();
            resp.set(std::string_view("Retry-After"), std::to_string(retry_after));
            resp.set_json_content(
                {
                    { "error", "too many requests" }
            },
                status::too_many_requests);
            return false;
        }

        ++b.count;
        return true;
    }

} // namespace httplib::server::middleware
