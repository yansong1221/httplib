#pragma once
#include "server/core/stream_exchange_base.hpp"
#include <string_view>

namespace httplib::server
{
    /**
     * @brief 多路复用会话（http2_session / http3_session）请求流回调的共用编排。
     *
     * HTTP/2 与 HTTP/3 会话从各自的桥接器回调驱动请求流时走同一套流程：
     * HEADERS 开始（trailers 转发到已有流，否则创建交换并登记到流表）、
     * 单个头转发（跳过已关闭流）、HEADERS 完成（限额与畸形校验后按状态码拒绝
     * 或启动交换）。本混入承载这套编排（此前在两个会话中各写一份）；会话差异
     * （流 ID 类型、交换类型、传输层死亡判定）由模板参数与派生类钩子表达。
     *
     * 派生类（会话）须提供（可均为 private，混入经 friend 访问）：
     *   - `transport_dead()`  传输层是否已失效（h2：transport_closed_；h3 还含
     *                         连接级 closed_）；
     *   - `find_stream(StreamId)` / `start_stream(std::shared_ptr<Exchange>)` /
     *     `reject_stream(StreamId, unsigned int)`；
     *   - `server_impl_->header_limit()` / `server_impl_->body_limit()`；
     *   - `streams_`（StreamId → weak_ptr<Exchange> 流表）。
     *
     * 所有方法只在会话的核线程上调用（与桥接器回调一致）。
     *
     * @tparam Derived   会话类型。
     * @tparam Exchange  会话创建的交换类型（http2_exchange / http3_exchange）。
     * @tparam StreamId  流 ID 类型（std::int32_t / std::int64_t）。
     */
    template <typename Derived, typename Exchange, typename StreamId>
    class session_stream_callbacks
    {
      public:
        /// @brief 桥接器 on_headers_begin 回调的共用实现。
        ///
        /// trailers 转发到已有流；非 trailers 时以 server 限额创建新交换、
        /// 开启头收集并登记到流表。传输层已失效时直接丢弃。
        void
        stream_headers_begin(StreamId stream_id, bool trailers)
        {
            auto& self = derived();
            if (self.transport_dead())
            {
                return;
            }
            if (trailers)
            {
                if (auto* ex = self.find_stream(stream_id))
                {
                    ex->begin_headers(true);
                }
                return;
            }
            auto exchange = std::make_shared<Exchange>(self,
                                                       *self.server_impl_,
                                                       stream_id,
                                                       self.server_impl_->header_limit(),
                                                       self.server_impl_->body_limit());
            exchange->begin_headers(false);
            self.streams_.emplace(stream_id, std::move(exchange));
        }

        /// @brief 桥接器 on_header 回调的共用实现：跳过已关闭流后转发。
        void
        stream_header(StreamId stream_id, std::string_view name, std::string_view value, bool trailers)
        {
            auto& self = derived();
            auto* ex = self.find_stream(stream_id);
            if (!ex || ex->is_closed())
            {
                return;
            }
            ex->on_header(name, value, trailers);
        }

        /// @brief 桥接器 on_headers_complete 回调的共用实现。
        ///
        /// 完成头收集后按 exchange 标记的结果处理：头超限 431、体超限 413、
        /// 畸形 400；否则从流表取出交换并启动请求协程。
        void
        stream_headers_complete(StreamId stream_id, bool trailers, bool end_stream)
        {
            auto& self = derived();
            auto* ex = self.find_stream(stream_id);
            if (!ex || ex->is_closed())
            {
                return;
            }
            ex->finish_headers(trailers, end_stream);
            if (trailers)
            {
                return;
            }
            if (ex->header_too_large())
            {
                self.reject_stream(stream_id, 431);
                return;
            }
            if (ex->body_too_large())
            {
                self.reject_stream(stream_id, 413);
                return;
            }
            if (ex->malformed())
            {
                self.reject_stream(stream_id, 400);
                return;
            }
            auto it = self.streams_.find(stream_id);
            if (it == self.streams_.end())
            {
                return;
            }
            self.start_stream(it->second);
        }

      private:
        Derived&
        derived() noexcept
        {
            return static_cast<Derived&>(*this);
        }
    };
} // namespace httplib::server
