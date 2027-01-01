#pragma once
#include "httplib/client/client.hpp"
#include "util/logging.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <spdlog/spdlog.h>
#include <string>

namespace httplib::client
{
    /**
     * @brief 客户端逻辑端点共享的运行期配置。
     *
     * 由 http_client::impl 与协议前端共享同一份不可变语义的原子配置：
     * 低频配置项（logger / ca_cert）以原子快照发布，其余标量直接原子读写，
     * 因此配置接口可从任意线程调用，且前端独立于模板（http_client::impl）
     * 存活时仍可安全读取当前配置。
     */
    struct client_config
    {
        std::atomic<http_client::timeout_policy> timeout_policy { http_client::timeout_policy::overall };
        std::atomic<std::chrono::steady_clock::duration> timeout { std::chrono::seconds(30) };
        std::atomic<bool> verify_ssl { true };
        /// 原子快照：set_ca_cert / copy_settings_from 写，建连读，跨线程安全。
        std::atomic<std::shared_ptr<std::string const>> ca_cert { nullptr };
        std::atomic<std::uint32_t> header_limit { 65536 };
        std::atomic<std::uint64_t> body_limit { 1024ULL * 1024 * 1024 };
        /// Response-body (download) throughput cap in bytes/sec; 0 means unlimited.
        std::atomic<std::uint64_t> download_rate_limit { 0 };
        /// Request-body (upload) throughput cap in bytes/sec; 0 means unlimited.
        std::atomic<std::uint64_t> upload_rate_limit { 0 };
        /// 客户端协议集合（配置期写入；`none` 表示兼容默认 HTTP/1）。
        std::atomic<httplib::http_protocol> protocols { httplib::http_protocol::none };

        client_config() : default_logger_(httplib::detail::make_console_logger("httplib.client")) {}

        client_config(client_config const&) = delete;
        client_config& operator=(client_config const&) = delete;

        std::shared_ptr<spdlog::logger>
        get_logger() const
        {
            auto custom = custom_logger_.load();
            return custom ? custom : default_logger_;
        }

        void
        set_logger(std::shared_ptr<spdlog::logger> logger)
        {
            custom_logger_.store(std::move(logger));
        }

        /// Copy the per-connection policy from `other` onto `*this`. Used when a
        /// redirect spawns a fresh logical endpoint with the same settings.
        void
        copy_settings_from(client_config const& other)
        {
            timeout_policy.store(other.timeout_policy.load());
            timeout.store(other.timeout.load());
            verify_ssl.store(other.verify_ssl.load());
            header_limit.store(other.header_limit.load());
            body_limit.store(other.body_limit.load());
            download_rate_limit.store(other.download_rate_limit.load());
            upload_rate_limit.store(other.upload_rate_limit.load());
            protocols.store(other.protocols.load());
            set_logger(other.get_logger());
            ca_cert.store(other.ca_cert.load());
        }

      private:
        std::shared_ptr<spdlog::logger> default_logger_;
        std::atomic<std::shared_ptr<spdlog::logger>> custom_logger_ { nullptr };
    };
} // namespace httplib::client
