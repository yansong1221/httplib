#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/intrusive/list_hook.hpp>
#include <chrono>
#include <cstddef>

namespace httplib::server
{
    /**
     * @brief 服务端连接前端的公共基类。
     *
     * 只保存所属核索引与活跃连接链表节点，并暴露核线程调用的生命周期入口。
     * 接口刻意不出现 `tcp::socket` 或 `http_stream`，使 HTTP/1、HTTP/2 以及后续
     * HTTP/3（QUIC/UDP）连接可以并列继承同一个基类，不需要改动连接生命周期管理。
     */
    class server_connection
    {
      public:
        explicit server_connection(std::size_t core_index = 0) noexcept : core_index_(core_index) {}
        virtual ~server_connection() = default;

        /// 在所属核线程上驱动整条连接直到结束。
        virtual net::awaitable<void> run() = 0;

        /// 中止本连接；必须在所属核线程上调用。
        virtual void abort() = 0;

        /// 由所属核的空闲扫描器调用：等待读期间超过读超时则关闭底层连接。
        virtual void check_read_idle(std::chrono::steady_clock::time_point now) noexcept = 0;

        /// 所属核索引；构造后不再改变。
        std::size_t core_index_ = 0;

        /// 用于挂入所属核活跃连接侵入式链表的节点；链表只在该核线程访问，无锁。
        boost::intrusive::list_member_hook<> sessions_hook_;
    };
} // namespace httplib::server
