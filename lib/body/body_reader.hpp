#pragma once
#include "body/body_state.hpp"
#include "body/codec.hpp"
#include "body/sink.hpp"
#include "http/error.h"
#include "httplib/fs.hpp"
#include "httplib/http/body.hpp"
#include "httplib/util/async_mutex.hpp"
#include <array>
#include <boost/asio/error.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <concepts>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <utility>

namespace httplib::detail
{
    /** 通用 lazy body 读取器（非 CRTP）。

        线上固定用 `buffer_body` 逐块读取：每次给 parser 挂上暂存缓冲，
        读到的字节喂给 `httplib::detail::stream_decoder`（自写解压），解压结果再喂给 sink。业务结果
        写入 @ref body_state，是读方向的唯一入口。

        所有读取任务都收在这里：
          - 流式读取：`read_some_raw` / `read_some_decoded`；
          - 物化：`read_body()`（按 Content-Type 自动分发 sink）或 `read_body(sink)`（强制类型）；
          - 类型化读取：`read_string` / `read_json` / `read_form_urlencoded` / `read_form_data`
            / `read_to_file`。

        方向仅由 IsRequest 决定；数据来源由构造期注入的 Source 提供：

            template <typename Parser>
            net::awaitable<void> read_some(Parser& parser, boost::system::error_code& ec);

        body 读取完成后写入本对象的 body_state；派生方如需副作用（如 client 释放响应读槽位），
        在构造时传入 on_stored 回调。
    */
    template <bool IsRequest, typename Source, typename RawParser>
    class body_reader
    {
      public:
        using raw_parser_t = RawParser;
        using state_t = httplib::detail::body_state;

        static constexpr std::size_t staging_size = 64 * 1024;

        /// HeaderParser 是客户端或服务端自己的解析器（httplib::http::response_parser / request_parser），
        /// 直接移动构造 raw_parser_。
        template <typename HeaderParser>
        body_reader(net::any_io_executor executor,
                    Source* source,
                    HeaderParser&& header_parser,
                    std::uint64_t body_limit,
                    std::function<void()> on_stored = {},
                    std::pmr::memory_resource* arena = nullptr,
                    std::shared_ptr<void> arena_owner = {})
            : arena_owner_(std::move(arena_owner))
            , source_(source)
            , read_mutex_(std::move(executor), arena)
            , raw_parser_(std::move(header_parser))
            , body_limit_(body_limit)
            , on_stored_(std::move(on_stored))
            , arena_(arena)
        {
        }
        body_reader(body_reader&&) noexcept = default;
        body_reader& operator=(body_reader&&) noexcept = default;

        raw_parser_t&
        raw_parser() noexcept
        {
            return raw_parser_;
        }

        auto&
        get()
        {
            return raw_parser_.get();
        }
        auto&
        get() const
        {
            return raw_parser_.get();
        }

        auto
        content_length() const
        {
            return raw_parser_.content_length();
        }

        /// 预设自动分发时 form_data sink 的解析参数（服务端由 router 配置注入）。
        /// 只保存指针：配置由 server 的不可变快照持有至 server 析构，避免每个请求
        /// 都复制一份含 fs::path 的配置。
        void
        set_form_data_params(httplib::form_data::param const* params)
        {
            form_params_ = params;
        }

        /// 连接级复用：原地重启底层解析器（保留字段集合容量），并清空上一请求的读取状态。
        template <typename... Args>
        void
        restart_parser(Args&&... args)
        {
            raw_parser_.restart(std::forward<Args>(args)...);
        }

        void
        reset_for_reuse(std::uint64_t body_limit,
                        std::pmr::memory_resource* arena,
                        httplib::form_data::param const* form_params)
        {
            stream_started_ = false;
            decoder_checked_ = false;
            stream_decoder_.reset();
            body_limit_ = body_limit;
            arena_ = arena;
            form_params_ = form_params;
            state_ = state_t {};
        }

        /// 物化后的 body（方向无关的访问器）。
        state_t&
        state()
        {
            return state_;
        }

        state_t const&
        state() const
        {
            return state_;
        }

        /// body 是否已读完。state_ / raw_parser_ / stream_decoder_ 只在持有 read_mutex_
        /// 时被改写，而本接口是同步 const 的（可被 SSE/NDJSON 轮询，也可从 io_context
        /// 之外的线程调用），因此必须 try_lock 后再读：拿不到锁说明有读协程正在改写它们，
        /// 此时一律返回 false。所有调用方都是按"没读完就继续读"用的，报 false 最多多走一次
        /// 会正常加锁的 read_some_*，而误报 true 会让调用方提前收手、直接丢掉 body 数据。
        bool
        is_body_done() const
        {
            auto lock = read_mutex_.try_lock();
            if (!lock)
            {
                return false;
            }
            return body_done_locked();
        }

        /// 流式读取原始（未解压）body。
        net::awaitable<std::size_t>
        read_some_raw(net::mutable_buffer const& buf, boost::system::error_code& ec)
        {
            auto lock = co_await read_mutex_.lock();
            if (!lock)
            {
                ec = aborted();
                co_return 0;
            }
            co_return co_await read_some_raw_locked(buf, ec);
        }

        /// 流式读取解压后的 body。
        net::awaitable<std::size_t>
        read_some_decoded(net::mutable_buffer const& buf, boost::system::error_code& ec)
        {
            auto lock = co_await read_mutex_.lock();
            if (!lock)
            {
                ec = aborted();
                co_return 0;
            }
            co_return co_await read_some_decoded_locked(buf, ec);
        }

        /// 读剩余 body，按 Content-Type 自动分发 sink（无 body 时记为 empty）。
        /// 若消息已无 body 可读，直接写入与 read_body() 相同的空状态，避免
        /// 无 body 请求（GET/HEAD 等）为免分配的常见路径付出协程帧与异步互斥锁。
        /// 调用方必须保证当前没有并发的 body 读取（服务端在连接所属核执行器上刚解析完
        /// header、尚未把 request 暴露给 handler 时调用）。
        bool
        try_store_empty_body()
        {
            if (state_.has())
            {
                return true;
            }
            if (stream_started_ || !raw_parser_.is_done())
            {
                return false;
            }
            state_.set<httplib::detail::empty_tag>();
            if (on_stored_)
            {
                on_stored_();
            }
            return true;
        }

        net::awaitable<boost::system::error_code>
        read_body()
        {
            co_return co_await read_body_impl(httplib::detail::sink_variant {});
        }

        /// 读剩余 body 进指定 sink 并物化（强制类型，即使无 body 也产出该类型）。
        net::awaitable<boost::system::error_code>
        read_body(httplib::detail::sink_variant sink)
        {
            co_return co_await read_body_impl(std::move(sink));
        }

        net::awaitable<boost::system::result<std::string>>
        read_string()
        {
            auto ec = co_await read_body_impl(httplib::detail::make_sink<httplib::detail::string_sink>(arena_));
            if (ec)
            {
                co_return ec;
            }
            co_return take_materialized<std::string>();
        }

        net::awaitable<boost::system::result<boost::json::value>>
        read_json()
        {
            auto ec = co_await read_body_impl(httplib::detail::make_sink<httplib::detail::json_sink>(arena_));
            if (ec)
            {
                co_return ec;
            }
            co_return take_materialized<boost::json::value>();
        }

        net::awaitable<boost::system::result<httplib::query::params>>
        read_form_urlencoded()
        {
            auto ec
                = co_await read_body_impl(httplib::detail::make_sink<httplib::detail::form_urlencoded_sink>(arena_));
            if (ec)
            {
                co_return ec;
            }
            co_return take_materialized<httplib::query::params>();
        }

        net::awaitable<boost::system::result<httplib::form_data>>
        read_form_data(httplib::form_data::param params = {})
        {
            std::string content_type(raw_parser_.get()["Content-Type"]);
            auto ec = co_await read_body_impl(
                httplib::detail::make_sink<httplib::detail::form_data_sink>(arena_,
                                                                            std::move(content_type),
                                                                            std::move(params)));
            if (ec)
            {
                co_return ec;
            }
            co_return take_materialized<httplib::form_data>();
        }

        net::awaitable<boost::system::error_code>
        read_to_file(fs::path path)
        {
            co_return co_await read_body_impl(
                httplib::detail::make_sink<httplib::detail::file_sink>(arena_, std::move(path)));
        }

      private:
        bool
        body_done_locked() const
        {
            if (state_.has())
            {
                return true;
            }
            if (!raw_parser_.is_done())
            {
                return false;
            }
            if (stream_decoder_)
            {
                return stream_decoder_->buffered() == 0;
            }
            return true;
        }

        /// 取回已物化的指定类型。read_body() 成功并不保证 state_ 里就是 T：body 可能已被
        /// 流式消费，或已按 Content-Type 自动分发成别的类型（如无 body 记为 empty 后再
        /// read_json()）。这里显式校验分支类型，绝不让 std::get 抛 std::bad_variant_access
        /// 逃出协程 —— 这些接口的契约是返回 result，而不是抛异常。
        template <class T>
        boost::system::result<T>
        take_materialized()
        {
            if (!state_.holds<T>())
            {
                return type_mismatch();
            }
            return state_.take<T>();
        }

        net::awaitable<boost::system::error_code>
        read_body_impl(httplib::detail::sink_variant sink)
        {
            // body 已经物化。
            if (state_.has())
            {
                co_return boost::system::error_code {};
            }

            // 已转流式读取则一律拒绝物化：原始字节已被调用方逐块取走，state_ 里不可能
            // 再有对应结果。此处必须报错而不是"成功"——否则 read_json() 等类型化读取会
            // 拿到一个空 state_，随后 std::get 抛 std::bad_variant_access。
            if (stream_started_)
            {
                co_return already_streamed();
            }

            auto lock = co_await read_mutex_.lock();
            if (!lock)
            {
                co_return aborted();
            }
            // 加锁后再确认一次，避免并发 read_body 重复物化。
            if (state_.has())
            {
                co_return boost::system::error_code {};
            }
            if (stream_started_)
            {
                co_return already_streamed();
            }

            std::optional<std::uint64_t> content_length;
            if (auto len = raw_parser_.content_length())
            {
                content_length = *len;
            }
            // 无 sink（自动分发）：无 body 时记为 empty（与旧 any_body 行为一致）。
            if (!sink && raw_parser_.is_done())
            {
                state_.set<httplib::detail::empty_tag>();
                if (on_stored_)
                {
                    on_stored_();
                }
                co_return boost::system::error_code {};
            }

            if (!sink)
            {
                auto content_type = raw_parser_.get()["Content-Type"];
                sink = httplib::detail::make_sink_for(content_type, form_params_, arena_);
            }

            boost::system::error_code ec;
            sink.init(content_length, ec);
            if (ec)
            {
                co_return ec;
            }

            auto const encoding = raw_parser_.get()["Content-Encoding"];
            auto direct = is_identity_encoding(encoding) ? sink.direct_buffer(content_length) : net::mutable_buffer {};
            if (direct.size() > 0)
            {
                // 明文且已知长度：直接写入 sink 提供的缓冲，省掉 staging 拷贝与 64KB 协程帧。
                auto const n = co_await read_direct_locked(direct, ec);
                sink.commit_direct(n);
            }
            else
            {
                ec = co_await read_to_sink_locked(sink);
            }
            if (ec)
            {
                co_return ec;
            }
            co_return finish_materialized_locked(sink);
        }

        boost::system::error_code
        finish_materialized_locked(httplib::detail::sink_variant& target)
        {
            boost::system::error_code ec;
            target.finish(ec);
            if (ec)
            {
                return ec;
            }
            httplib::detail::body_state out;
            target.commit(out);
            state_ = std::move(out);
            if (on_stored_)
            {
                on_stored_();
            }
            return {};
        }

        // 直接写入 sink 提供的缓冲，返回实际写入字节数。
        net::awaitable<std::size_t>
        read_direct_locked(net::mutable_buffer const& buf, boost::system::error_code& ec)
        {
            std::size_t offset = 0;
            while (!raw_parser_.is_done() && offset < buf.size())
            {
                auto const n = co_await read_some_raw_locked(
                    net::buffer(static_cast<char*>(buf.data()) + offset, buf.size() - offset),
                    ec);
                if (ec || n == 0)
                {
                    break;
                }
                offset += n;
            }
            co_return offset;
        }

        // 通用路径：逐块取解压结果喂给 sink。64KB 暂存数组放在独立协程帧里，
        // 只有真正走 staging 的 body 才承担这份栈帧分配。
        net::awaitable<boost::system::error_code>
        read_to_sink_locked(httplib::detail::sink_variant& target)
        {
            boost::system::error_code ec;
            std::array<char, staging_size> out_buf;
            for (;;)
            {
                auto const n = co_await read_some_decoded_locked(net::buffer(out_buf), ec);
                if (ec)
                {
                    co_return ec;
                }
                if (n == 0)
                {
                    break;
                }
                target.put(net::buffer(out_buf.data(), n), ec);
                if (ec)
                {
                    co_return ec;
                }
            }
            co_return boost::system::error_code {};
        }

        /// 流式读取原始（未解压）body：把 header_parser 转成 buffer_body 解析器。
        net::awaitable<std::size_t>
        read_some_raw_locked(net::mutable_buffer const& buf, boost::system::error_code& ec)
        {
            // 零长缓冲没有任何字节可交给 parser，parser 只会一直 need_buffer，而下面 consumed
            // 恒为 0 —— 于是每轮都从 source 再拉一次，把整个 body 堆进 parser 内部缓冲，直到
            // body 收完才返回 0。调用方传空缓冲（经内部 read_some_raw 可达）时应当
            // 立刻交白卷，和 read_some_decoded_locked 的处理一致。
            if (buf.size() == 0)
            {
                ec = {};
                co_return 0;
            }
            constexpr bool semantic_source_v = []() constexpr
            {
                if constexpr (IsRequest)
                {
                    return requires(Source& source, net::mutable_buffer buffer, boost::system::error_code& error) {
                        { source.read_request_body(buffer, error) } -> std::convertible_to<net::awaitable<std::size_t>>;
                    };
                }
                else
                {
                    return requires(Source& source, net::mutable_buffer buffer, boost::system::error_code& error) {
                        {
                            source.read_response_body(buffer, error)
                        } -> std::convertible_to<net::awaitable<std::size_t>>;
                    };
                }
            }();
            for (;;)
            {
                if (raw_parser_.is_done())
                {
                    ec = {};
                    co_return 0;
                }
                stream_started_ = true;

                if constexpr (semantic_source_v)
                {
                    std::size_t n = 0;
                    if constexpr (IsRequest)
                    {
                        n = co_await source_->read_request_body(buf, ec);
                    }
                    else
                    {
                        n = co_await source_->read_response_body(buf, ec);
                    }
                    if (ec == httplib::http::error::need_buffer)
                    {
                        ec = {};
                    }
                    if (n > 0)
                    {
                        co_return n;
                    }
                    if (ec)
                    {
                        co_return 0;
                    }
                    // 语义契约：返回 0 表示 body 结束（无需再探测）。
                    ec = {};
                    co_return 0;
                }
                else
                {
                    auto& body = raw_parser_.get().body();
                    body.data = buf.data();
                    body.size = buf.size();

                    co_await source_->read_some(raw_parser_, ec);
                    if (ec == httplib::http::error::need_buffer)
                    {
                        ec = {};
                    }

                    auto consumed = buf.size() - body.size;
                    if (consumed > 0)
                    {
                        co_return consumed;
                    }
                    if (ec)
                    {
                        co_return 0;
                    }
                }
            }
        }

        /// 流式读取解压后的 body：复用 read_some_raw_locked 逐块读原始字节到调用方 buf，
        /// feed 同步消费掉后再 drain 把解压结果写回同一 buf —— 解压多少就取走多少，
        /// 每轮解压量受调用方缓冲大小约束；内部缓冲只兜住单个 buf 装不下的产出。
        net::awaitable<std::size_t>
        read_some_decoded_locked(net::mutable_buffer const& buf, boost::system::error_code& ec)
        {
            if (buf.size() == 0)
            {
                ec = {};
                co_return 0;
            }
            stream_started_ = true;
            if (!decoder_checked_)
            {
                decoder_checked_ = true;
                auto const encoding = raw_parser_.get()["Content-Encoding"];
                if (!is_identity_encoding(encoding))
                {
                    stream_decoder_ = std::make_unique<httplib::detail::stream_decoder>();
                    // 线上压缩字节的额度由 raw_parser_ 自己管（它带同一个 body_limit），这里只管
                    // 解压产出，所以不必也不该再把 Content-Length 传进去复查一遍。
                    stream_decoder_->reset(encoding, body_limit_, ec);
                    if (ec)
                    {
                        co_return 0;
                    }
                }
            }
            // 无 Content-Encoding：线上字节就是 body，直接读进调用方缓冲，
            // 省掉 stream_decoder 的 append + drain 两次拷贝。
            if (!stream_decoder_)
            {
                co_return co_await read_some_raw_locked(buf, ec);
            }

            for (;;)
            {
                // 先把上一轮没取走的解压结果交给调用方。
                if (stream_decoder_->buffered() > 0)
                {
                    ec = {};
                    co_return stream_decoder_->drain(buf, ec);
                }

                // 读一块原始字节进 buf；feed 会立即把 raw 消费进内部缓冲，
                // 循环回到顶部再把解压结果 drain 写回 buf。
                auto const n = co_await read_some_raw_locked(buf, ec);
                if (ec)
                {
                    co_return 0;
                }
                if (n > 0)
                {
                    stream_decoder_->feed(net::buffer(buf.data(), n), ec);
                    if (ec)
                    {
                        co_return 0;
                    }
                }

                // 原始 body 读尽就冲刷解压器（幂等，内部 finished_ 保证只生效一次）：
                // 必须在本轮也读到数据（n>0 且 parser 恰好完成）时同样触发，否则
                // is_body_done() 会在 flush 前先返回 true，调用方丢掉 flush 出的尾部数据。
                if (!raw_parser_.is_done())
                {
                    continue;
                }
                stream_decoder_->flush(ec);
                if (ec)
                {
                    co_return 0;
                }
                if (stream_decoder_->buffered() == 0)
                {
                    ec = {};
                    co_return 0;
                }
                // 有 flush 出的残余，回到顶部 drain 交给调用方。
            }
        }

        static boost::system::error_code
        aborted()
        {
            return net::error::make_error_code(net::error::operation_aborted);
        }

        static boost::system::error_code
        already_streamed()
        {
            return make_error_code(body_error::already_streamed);
        }

        static boost::system::error_code
        type_mismatch()
        {
            return make_error_code(body_error::type_mismatch);
        }

        // 声明在所有 arena-backed 成员之前：parser 的字段集合与读锁内部状态都可能
        // 分配自请求 arena，必须先析构它们，再释放对 arena 所有者的引用。
        std::shared_ptr<void> arena_owner_;
        Source* source_ = nullptr;
        // is_body_done() 是 const 同步接口，内部要 try_lock，故此处为 mutable。
        // 服务端路径的内部状态从请求 arena 分配，guard / waiter 必须在 arena reset 前销毁。
        mutable util::async_mutex read_mutex_;
        raw_parser_t raw_parser_;
        bool stream_started_ = false;
        bool decoder_checked_ = false;

        std::unique_ptr<httplib::detail::stream_decoder> stream_decoder_;
        std::uint64_t body_limit_ = 0;
        std::function<void()> on_stored_;
        std::pmr::memory_resource* arena_ = nullptr;
        httplib::form_data::param const* form_params_ = nullptr;
        state_t state_;
    };
} // namespace httplib::detail
