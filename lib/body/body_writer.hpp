#pragma once
#include "body/boundary.hpp"
#include "body/codec.hpp"
#include "body/source.hpp"
#include "body/write_batch.hpp"
#include "compress/compressor.hpp"
#include "http/error.h"
#include "http/message.h"
#include "http/serializer.h"
#include "httplib/forward.hpp"
#include "httplib/http/form_data.hpp"
#include "httplib/http/headers.hpp"
#include "httplib/query/params.hpp"
#include "httplib/util/async_mutex.hpp"
#include <boost/asio/awaitable.hpp>
#include <boost/json/value.hpp>
#include <boost/system/error_code.hpp>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace httplib::detail
{
    /// body_writer 的消息/序列化器按方向选择：请求走 request_message + request_serializer，
    /// 响应走 response_message + response_serializer。
    template <bool IsRequest>
    struct body_writer_traits;

    template <>
    struct body_writer_traits<true>
    {
        using message_type = httplib::http::request_message;
        using serializer_type = httplib::http::request_serializer;
        using header_type = typename message_type::header_type;
    };

    template <>
    struct body_writer_traits<false>
    {
        using message_type = httplib::http::response_message;
        using serializer_type = httplib::http::response_serializer;
        using header_type = typename message_type::header_type;
    };

    /// 请求方向服务端/客户端交换是否提供语义写接口（http_exchange / client_exchange）。
    /// 旧测试 Task 仍走 serializer 形态，不暴露 HTTP/1 序列化器。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_request_writer_v
        = IsRequest && requires(Task& task, httplib::http::request_message& msg, boost::system::error_code& ec) {
              { task.write_request_head(msg, false, ec) };
              { task.write_request_body(net::const_buffer {}, false, ec) };
              task.reset_request_writer();
          };

    /// 响应方向服务端交换是否提供语义写接口（http_exchange）。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_response_writer_v
        = !IsRequest && requires(Task& task, httplib::http::response_message& msg, boost::system::error_code& ec) {
              { task.write_response_head(msg, false, ec) };
              { task.write_response_body(net::const_buffer {}, false, ec) };
              task.reset_response_writer();
          };

    /// 任意方向是否走协议无关语义写路径。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_deferred_response_writer_v
        = semantic_response_writer_v<IsRequest, Task>
          && requires(Task& task, httplib::http::response_message& msg, boost::system::error_code& ec) {
                 { task.write_response_head_deferred(msg, ec) };
             };

    /// 响应方向是否走协议前端的批量 body 写接口（可多段一次分帧/写出）。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_response_batch_writer_v
        = semantic_response_writer_v<IsRequest, Task>
          && requires(Task& task,
                      std::span<httplib::http::body_segment const> segments,
                      boost::system::error_code& ec) {
                 { task.write_response_body_batch(segments, false, ec) };
             };

    /// 请求方向是否走协议前端的批量 body 写接口。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_request_batch_writer_v
        = semantic_request_writer_v<IsRequest, Task>
          && requires(Task& task,
                      std::span<httplib::http::body_segment const> segments,
                      boost::system::error_code& ec) {
                 { task.write_request_body_batch(segments, false, ec) };
             };

    /// 当前方向是否走协议前端的批量 body 写接口。
    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_batch_writer_v
        = semantic_response_batch_writer_v<IsRequest, Task> || semantic_request_batch_writer_v<IsRequest, Task>;

    template <bool IsRequest, typename Task>
    inline constexpr bool semantic_writer_v
        = semantic_request_writer_v<IsRequest, Task> || semantic_response_writer_v<IsRequest, Task>;

    /** 通用 lazy body 写入器（非 CRTP），与 @ref body_reader 对称。

        写方向所有操作收口在这里：
          - 内容注入：set_string / set_json / set_query_params / set_form_data / set_file
            / set_empty / reset；
          - 分帧：整消息写在写出前自动调用一次 prepare_payload，调用方无需重复；
          - 整消息写：write_message()（source_ 驱动序列化器）；
          - 流式写：begin_stream() + write_encoded(data, more) / write_raw(data, more)。

        业务数据由各 source 自持（见 body/source.hpp），本对象只持有 @ref source_ 产出字节。
        HTTP message 由本对象以成员 @ref msg_ 自持；对外只暴露 @ref base()（start-line +
        headers，即 Beast 的 header_type），body 与 serializer 状态保持私有。

        所有 body 字节最终收口于两个写原语：
          - @ref write_raw_locked：无条件原样发送明文块；
          - @ref write_encoded_locked：按 message 配置的 Content-Encoding 自动压缩后再由
            raw 落地，无转换编码时退化为 raw。
        配置了转换编码时字节长度在压缩后才确定，@ref prepare_payload 自动改用 chunked 分帧。
        分帧与 raw/压缩路线的选择属调用方业务，本对象不感知 relay / chunked 等语义。

        数据落地由 attach 注入的 Task 提供（方向仅由 IsRequest 决定）：

            task->write_header(serializer, ec);   // 只写头
            task->write(serializer, ec);          // 驱动到 need_buffer/完成
    */
    template <bool IsRequest, typename Task>
    class body_writer
    {
      public:
        using message_t = typename body_writer_traits<IsRequest>::message_type;
        using serializer_t = typename body_writer_traits<IsRequest>::serializer_type;
        using header_type = typename body_writer_traits<IsRequest>::header_type;

        body_writer() = default;
        /// 以给定 arena 构造消息的字段集合与内部可选分配；\c arena_owner 用于保证 arena
        /// 比字段集合活得更久（字段集合析构时要把内存还给 arena）。
        explicit body_writer(std::pmr::memory_resource* arena, std::shared_ptr<void> arena_owner = {})
            : arena_owner_(std::move(arena_owner))
            , arena_(arena)
            , msg_(make_message(arena))
        {
        }
        body_writer(body_writer const&) = delete;
        body_writer& operator=(body_writer const&) = delete;

        void
        replace_fields(httplib::headers const& headers)
        {
            for (auto const& h : headers.fields())
            {
                msg_.erase(h.name_string());
            }
            for (auto const& h : headers.fields())
            {
                msg_.insert(h.name_string(), h.value());
            }
        }

        /// 发送前绑定协议交换写端（client 的 request 在 send 时才拿到 client_exchange）。
        /// 同时用连接 executor 立即构造写锁：锁必须在任何并发写之前就绪，避免惰性初始化的竞态。
        void
        attach(Task* task, net::any_io_executor ex)
        {
            task_ = task;
            if (!write_mutex_)
            {
                write_mutex_.emplace(std::move(ex), arena_);
            }
        }

        // ---- header / message 元数据访问（body 保持私有） ----

        /// 只读 message（序列化状态检查等）。
        message_t const&
        message() const
        {
            return msg_;
        }

        /// 可写的 start-line + headers。
        header_type&
        base()
        {
            return msg_.base();
        }

        header_type const&
        base() const
        {
            return msg_.base();
        }

        void
        content_length(std::uint64_t value)
        {
            msg_.content_length(value);
        }

        bool
        keep_alive() const
        {
            return msg_.keep_alive();
        }

        void
        keep_alive(bool value)
        {
            msg_.keep_alive(value);
        }

        /// 声明 body 已按 \c Content-Encoding 编码完成：写 body 时原样发送，不再调用压缩器。
        /// 仅影响写路径，不改写 \c Content-Encoding 头；连接复用重置响应时恢复默认（false）。
        void
        set_preencoded(bool value) noexcept
        {
            preencoded_ = value;
        }

        // ---- 内容注入 ----

        void
        set_string(std::string data, std::string_view content_type)
        {
            reset();
            msg_.set(httplib::http::field::content_type, content_type);
            source_.emplace<httplib::detail::string_source>(arena_, std::move(data));
        }

        /// 同 set_string(std::string_view, ...)，但复用连接上的 string_source 缓冲容量，
        /// 避免 keep-alive 请求反复构造/析构 body 字符串。
        void
        set_string_view(std::string_view data, std::string_view content_type)
        {
            if (auto* existing = source_.get_if_string())
            {
                reset_serializer();
                msg_.erase(httplib::http::field::content_length);
                encoder_dirty_ = true;
                msg_.set(httplib::http::field::content_type, content_type);
                existing->assign(data);
                return;
            }
            set_string(std::string(data), content_type);
        }

        void
        set_json(boost::json::value data)
        {
            reset();
            msg_.set(httplib::http::field::content_type, "application/json; charset=utf-8");
            msg_.set(httplib::http::field::cache_control, "no-store");

            source_.emplace<httplib::detail::json_source>(arena_, std::move(data));
        }

        void
        set_query_params(httplib::query::params data)
        {
            reset();
            msg_.set(httplib::http::field::content_type, "application/x-www-form-urlencoded");
            source_.emplace<httplib::detail::query_params_source>(arena_, std::move(data));
        }

        void
        set_form_data(httplib::form_data data)
        {
            reset();
            msg_.set(httplib::http::field::content_type, "multipart/form-data; boundary=" + data.boundary);
            source_.emplace<httplib::detail::form_data_source>(arena_, std::move(data));
        }

        void
        set_file(httplib::detail::file_reader reader,
                 std::string content_type,
                 httplib::http::ranges ranges,
                 std::optional<std::uint64_t> file_size = std::nullopt)
        {
            reset();
            if (ranges.empty() || ranges.size() == 1)
            {
                msg_.set(httplib::http::field::content_type, content_type);
                source_.emplace<httplib::detail::file_source>(arena_,
                                                              std::move(reader),
                                                              std::move(ranges),
                                                              std::move(content_type),
                                                              "",
                                                              file_size);
            }
            else
            {
                std::string boundary = httplib::detail::generate_boundary();
                msg_.set(httplib::http::field::content_type,
                         std::format("multipart/byteranges; boundary={}", boundary));
                source_.emplace<httplib::detail::file_source>(arena_,
                                                              std::move(reader),
                                                              std::move(ranges),
                                                              std::move(content_type),
                                                              std::move(boundary),
                                                              file_size);
            }
        }

        void
        set_empty()
        {
            reset();
            // 空 body 也挂一个 source（长度 0、不产字节），使分帧统一走 source 长度这条路径，
            // 而不是在 prepare_payload() 里再对"无 source"分一种情况。空 source 无状态，直接内联。
            source_.emplace<httplib::detail::empty_source>(arena_);
        }

        /// 丢弃 body payload 与编码器状态，但保留 header（含 Content-Length 及其分帧）。
        ///
        /// 只被 @ref reset() 调用（换新 body）。注意它**不**适用于 HEAD：丢掉 source 之后
        /// @ref prepare_payload 无法按真实 source 重算分帧。HEAD 请用
        /// @ref write_message 的 `headers_only`。
        void
        discard_body()
        {
            reset_serializer();
            source_.reset();
            msg_.body() = {};
            // 保留编码器对象与底层缓冲，下一次编码前按当前 Content-Encoding 就地复位。
            encoder_dirty_ = true;
        }

        /// 准备写入一个新 body：丢掉 body payload 与上一个 body 留下的 Content-Length。
        ///
        /// prepare_payload() 见到已存在的 Content-Length 会直接沿用，"旧长度 + 新 body"会把
        /// 对端挂在那儿等永远不会到达的字节，所以换 body 必须连同它一起丢掉；分帧会在下次
        /// prepare_payload() 按当前 body 重算。要指定 Content-Length（HEAD 回显、multipart 等）
        /// 请在 set_* 之后再设。
        void
        reset()
        {
            discard_body();
            msg_.erase(httplib::http::field::content_length);
        }

        // ---- 分帧 ----

        /// 分帧：优先采用 source 已知长度；source 报不出长度（multipart / 未知）时保留调用方
        /// 显式设的 Content-Length，否则由序列化器分帧；完全没有 source（HEAD 丢 body 后或
        /// 未设过 body）时保留已有 Content-Length，没有才记 CL:0。
        void
        prepare_payload()
        {
            refresh_encoding();
            bool const has_source = static_cast<bool>(source_);
            auto const length = has_source ? source_.content_length() : std::optional<std::uint64_t> {};
            // 转换编码（gzip/br/...）会改写字节长度，明文 Content-Length 不再成立。
            // 分帧由 msg_.prepare_payload() 完成：只在 HTTP/1.1 上选 chunked，
            // 而 HTTP/1.0 没有 chunked 传输编码，只能不写 Content-Length、靠关连接定界 body。
            // 空 body（长度已知为 0）无需编码，交给下面的长度分支记 CL:0。
            // preencoded 或非受支持的 Content-Encoding 只是响应头，不改变已挂 source 的字节。
            if (transforms_encoding() && has_source && (!length || *length != 0))
            {
                msg_.erase(httplib::http::field::content_length);
                msg_.body() = {};
                msg_.prepare_payload();
            }
            else if (has_source)
            {
                if (length)
                {
                    // source 自己知道长度：以它为准，顺带覆盖上一个 body 可能残留的 Content-Length。
                    // content_length() 自身会移除 Transfer-Encoding 尾部的 chunked token。
                    msg_.content_length(*length);
                }
                // source 报不出长度：调用方显式设了 Content-Length 就沿用，否则由序列化器分帧。
                else if (msg_.has_content_length())
                {
                    msg_.chunked(false);
                }
                else
                {
                    msg_.prepare_payload();
                }
            }
            // 无 body：保留调用方显式设的 Content-Length（HEAD 回显 GET 的长度），否则记 CL:0。
            else if (!msg_.has_content_length())
            {
                msg_.chunked(false);
                msg_.content_length(0);
            }

            // 响应在 HTTP/1.0（及更早）没有 chunked，无 Content-Length 时 body 只能靠关闭连接
            // 定界。调用方可能显式 keep_alive(true)（例如异常处理器），但写出这种响应会让对端
            // 无法判断 body 边界，因此这里强制关闭连接。
            if constexpr (!IsRequest)
            {
                if (msg_.version() < 11 && !msg_.chunked() && !msg_.has_content_length())
                {
                    msg_.keep_alive(false);
                }
            }
        }

        void
        chunked(bool value)
        {
            msg_.chunked(value);
        }

        // ---- 状态访问 ----

        serializer_t&
        serializer()
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                // 语义写路径由协议前端持有自己的序列化/分帧状态，不构造 HTTP/1 序列化器。
                static_assert(!semantic_writer_v<IsRequest, Task>,
                              "serializer() is unavailable for semantic exchange writers");
                return *sr_;
            }
            else
            {
                if (!sr_)
                {
                    sr_.emplace(msg_);
                }
                return *sr_;
            }
        }

        void
        reset_serializer()
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if (task_)
                {
                    if constexpr (IsRequest)
                    {
                        task_->reset_request_writer();
                    }
                    else
                    {
                        task_->reset_response_writer();
                    }
                }
                semantic_done_ = false;
            }
            else
            {
                if (sr_)
                {
                    sr_->reset();
                }
            }
        }

        void
        prepare_for_send()
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if (semantic_done_)
                {
                    reset_serializer();
                    encoder_dirty_ = true;
                }
                // 请求对象复用时清除上一次写出的头状态（保留消息头字段）。
                // 重定向的 req.reset() 也会走 reset_serializer() 而不留下 semantic_done_，
                // 因此这里不能只在 semantic_done_ 为真时才清 header_sent_。
                header_sent_ = false;
                transforms_encoding_ = false;
            }
            else
            {
                if (sr_ && sr_->is_done())
                {
                    reset_serializer();
                    encoder_dirty_ = true;
                }
            }
        }

        /// 头部是否已写出（client 死连接重试判定用）。
        bool
        header_done() const
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                return header_sent_;
            }
            else
            {
                return sr_ && sr_->is_header_done();
            }
        }

        /// header 字节是否已实际上线。与 @ref header_done 的区别在于本状态是事实闩锁：
        /// 一旦置位永不回落，不随 body/序列化器被中途重置而丢失。流式场景中 header
        /// 写出后 body 未完，序列化器可能被 discard_body() 重置——"是否已上线"必须
        /// 以已发生的事实为准，重写响应、keep-alive 协议失步判定均以此为准。
        bool
        header_sent() const
        {
            return header_sent_;
        }

        /// 连接级对象复用时清除「头已写出」闩锁；字段集合由调用方按需清理
        /// （response 槽位保留 Server/Date 原地覆盖，client 每次显式 clear）。
        void
        reset_header_sent() noexcept
        {
            header_sent_ = false;
            transforms_encoding_ = false;
            preencoded_ = false;
            semantic_done_ = false;
            encoder_dirty_ = true;
        }

        /// 序列化器是否已驱动到消息结束。整消息写完、或流式最后一块 \c more == false
        /// 成功后为真；流式只写头 / 只写 \c more == true 片段时为假。HEAD 的
        /// headers_only 写会停在 header_done，由调用方排除。
        bool
        body_done() const
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                return semantic_done_;
            }
            else
            {
                return sr_ && sr_->is_done();
            }
        }

        // ---- 整消息写 ----

        /// 整消息写。`headers_only` 为真时只写 header：一个 body 字节都不写，连 chunked 的
        /// "0\r\n\r\n" 终止块也不写。
        ///
        /// HEAD 响应用它。头仍由 @ref prepare_payload 从同一个 source 算出，所以与同一 URL 的
        /// GET 逐字相同（含 Content-Length / Transfer-Encoding），只是没有 body——这正是
        /// RFC 9112 §6.3 对 HEAD 的要求。比"丢掉 source 再走收尾写"干净：那样要么把
        /// Content-Length 覆盖成 0（谎报资源为空），要么凭空压出一个空 body。
        net::awaitable<boost::system::error_code>
        write_message(bool headers_only = false)
        {
            // 直接返回实现协程的 awaitable，省掉一层只做转发的协程帧。
            return write_message_impl(headers_only);
        }

        /// 把一条消息预检并准备成「头 + 单块 body」形态，供协议前端用自己的写原语
        /// 一次性发出（例如 HTTP/1 前端的非阻塞同步 socket 写）。返回的 lease 在存活
        /// 期间持有写锁；调用方需用 complete_ok() / complete_error() / mark_partial()
        /// 收口，或直接析构释放锁。该接口不感知任何线协议或连接类型。
        class prepared_write
        {
            friend class body_writer;

          public:
            enum class state
            {
                fallback, ///< 不满足单块写出条件，尚未写出任何字节
                ready,    ///< msg.body() 已挂好单块 body，可一次性写出
                failed,   ///< source 准备失败，ec 给出原因，连接不可复用
            };

            prepared_write() noexcept = default;
            prepared_write(prepared_write&& other) noexcept = default;
            prepared_write& operator=(prepared_write&& other) noexcept = default;
            prepared_write(prepared_write const&) = delete;
            prepared_write& operator=(prepared_write const&) = delete;

            state
            result() const noexcept
            {
                return state_;
            }

            boost::system::error_code const&
            error() const noexcept
            {
                return ec_;
            }

            message_t&
            message() noexcept
            {
                return writer_->msg_;
            }

            message_t const&
            message() const noexcept
            {
                return writer_->msg_;
            }

            /// 写出成功：记录 header 已上线且整条消息完成。
            void
            complete_ok() noexcept
            {
                if (writer_)
                {
                    writer_->header_sent_ = true;
                    writer_->semantic_done_ = true;
                }
            }

            /// 写出失败：记录 header 已上线事实并关闭 keep-alive。
            void
            complete_error() noexcept
            {
                if (writer_)
                {
                    writer_->header_sent_ = true;
                    writer_->msg_.keep_alive(false);
                }
            }

            /// 已写出部分字节，剩余部分由调用方经 resume_coalesced_write() 异步补完；
            /// 释放写锁且不更新完成状态。
            void
            mark_partial() noexcept
            {
                writer_ = nullptr;
                lock_.reset();
            }

          private:
            prepared_write(body_writer* writer,
                           state result,
                           boost::system::error_code ec,
                           util::async_mutex::guard lock) noexcept
                : writer_(writer)
                , state_(result)
                , ec_(ec)
                , lock_(std::move(lock))
            {
            }

            body_writer* writer_ = nullptr;
            state state_ = state::fallback;
            boost::system::error_code ec_;
            util::async_mutex::guard lock_;
        };

        /// 尝试准备单块合并写；不满足条件（已写头、body 为空或超阈值、写锁被占用等）
        /// 返回 fallback，调用方应回退到通用异步写路径。小 body 即使配置了转换编码也在
        /// 此同步压缩成单块；HEAD 同样走这里预备分帧（body 不上线），保证与 GET 的
        /// Content-Length 分帧一致。仅语义响应写路径支持；其他 Task 形态恒返回 fallback。
        prepared_write
        try_prepare_coalesced_write(bool headers_only, boost::system::error_code& ec)
        {
            ec.clear();
            if constexpr (!semantic_response_writer_v<IsRequest, Task>)
            {
                return prepared_write();
            }
            else
            {
                if (!task_ || !write_mutex_ || header_done())
                {
                    return prepared_write();
                }
                auto lock = write_mutex_->try_lock();
                if (!lock)
                {
                    return prepared_write();
                }
                prepare_payload();
                if (transforms_encoding() && source_ && !source_.requires_async_io())
                {
                    // 小 body 压缩快路径：同步把整个 body 喂进编码器并冲刷，产物改用
                    // Content-Length 分帧后与响应头合并成一次写出，省掉 chunked 分帧
                    // 与逐段异步压缩写。只处理单块形态：已知长度一次取完，未知长度
                    // 预取首块且必须一次产完，多块/超阈值退回通用路径。
                    auto const body_length = source_.content_length();
                    if (body_length && (*body_length == 0 || *body_length > coalesce_limit_))
                    {
                        return prepared_write();
                    }
                    if (!body_length && !source_.can_prefetch_single_chunk())
                    {
                        return prepared_write();
                    }

                    boost::system::error_code enc_ec = prepare_encoder();
                    if (enc_ec)
                    {
                        msg_.keep_alive(false);
                        return prepared_write(this, prepared_write::state::failed, enc_ec, std::move(lock));
                    }

                    net::const_buffer plain {};
                    if (body_length)
                    {
                        auto chunk = source_.next(ec);
                        if (ec || !chunk || chunk->more)
                        {
                            msg_.keep_alive(false);
                            ec = ec ? ec : invalid_argument();
                            return prepared_write(this, prepared_write::state::failed, ec, std::move(lock));
                        }
                        plain = chunk->data;
                    }
                    else
                    {
                        auto prefetched = source_.next(ec);
                        if (ec)
                        {
                            msg_.keep_alive(false);
                            return prepared_write(this, prepared_write::state::failed, ec, std::move(lock));
                        }
                        if (!prefetched || prefetched->more || prefetched->data.size() == 0
                            || prefetched->data.size() > coalesce_limit_)
                        {
                            // 未喂入任何字节，编码器保持干净；首块放回后走通用路径。
                            if (prefetched)
                            {
                                source_.prepend_chunk(*prefetched);
                            }
                            return prepared_write();
                        }
                        plain = prefetched->data;
                    }

                    encoder_->feed(plain, false, enc_ec);
                    if (!enc_ec)
                    {
                        encoder_->flush(enc_ec);
                    }
                    if (enc_ec)
                    {
                        msg_.keep_alive(false);
                        return prepared_write(this, prepared_write::state::failed, enc_ec, std::move(lock));
                    }

                    auto const out = encoder_->buffer();
                    msg_.content_length(out.size());
                    if (headers_only)
                    {
                        // HEAD 只发头：分帧（Content-Length）与 GET 保持一致，body 不上线。
                        msg_.body() = {};
                    }
                    else
                    {
                        msg_.body().data = out.size() > 0 ? const_cast<void*>(out.data()) : nullptr;
                        msg_.body().size = out.size();
                        msg_.body().more = false;
                        msg_.body().parts = {};
                    }
                    reset_serializer();
                    return prepared_write(this, prepared_write::state::ready, {}, std::move(lock));
                }
                if (transforms_encoding() || !source_ || source_.requires_async_io())
                {
                    return prepared_write();
                }
                auto const body_length = source_.content_length();
                if (!body_length)
                {
                    // 长度未知的纯内存 source：先同步预序列化首块，一次产出完整且不超
                    // 阈值时改设 Content-Length 并合并写；否则把首块放回并退回通用路径。
                    if (!msg_.chunked() || !source_.can_prefetch_single_chunk())
                    {
                        return prepared_write();
                    }
                    auto prefetched = source_.next(ec);
                    if (ec)
                    {
                        msg_.keep_alive(false);
                        return prepared_write(this, prepared_write::state::failed, ec, std::move(lock));
                    }
                    if (!prefetched || prefetched->more || prefetched->data.size() == 0
                        || prefetched->data.size() > coalesce_limit_)
                    {
                        if (prefetched)
                        {
                            source_.prepend_chunk(*prefetched);
                        }
                        return prepared_write();
                    }
                    msg_.content_length(prefetched->data.size());
                    if (headers_only)
                    {
                        // HEAD 只发头：分帧与 GET 一致，body 不上线。
                        msg_.body() = {};
                    }
                    else
                    {
                        msg_.body().data = const_cast<void*>(prefetched->data.data());
                        msg_.body().size = prefetched->data.size();
                        msg_.body().more = false;
                        msg_.body().parts = {};
                    }
                    reset_serializer();
                    return prepared_write(this, prepared_write::state::ready, {}, std::move(lock));
                }
                if (msg_.chunked() || *body_length == 0 || *body_length > coalesce_limit_)
                {
                    return prepared_write();
                }
                auto chunk = source_.next(ec);
                if (ec || !chunk || chunk->more)
                {
                    msg_.keep_alive(false);
                    ec = ec ? ec : invalid_argument();
                    return prepared_write(this, prepared_write::state::failed, ec, std::move(lock));
                }
                if (headers_only)
                {
                    // HEAD 只发头：分帧与 GET 一致，body 不上线。
                    msg_.body() = {};
                }
                else
                {
                    msg_.body().data = const_cast<void*>(chunk->data.data());
                    msg_.body().size = chunk->data.size();
                    msg_.body().more = false;
                    msg_.body().parts = {};
                }
                reset_serializer();
                return prepared_write(this, prepared_write::state::ready, {}, std::move(lock));
            }
        }

        /// 接续 prepared_write::mark_partial() 之后的部分写出：在写锁内执行
        /// resume_fn（返回 awaitable<error_code>，由协议前端驱动自己的写原语），
        /// 并按结果收口 header_sent / body_done / keep_alive 状态。
        template <typename ResumeFn>
        net::awaitable<boost::system::error_code>
        resume_coalesced_write(ResumeFn&& resume_fn)
        {
            static_assert(semantic_response_writer_v<IsRequest, Task>,
                          "resume_coalesced_write requires a semantic response exchange task");
            util::async_mutex::guard lock;
            if (write_mutex_)
            {
                lock = co_await write_mutex_->lock();
                if (!lock)
                {
                    co_return aborted();
                }
            }
            auto ec = co_await resume_fn();
            header_sent_ = true;
            if (ec == httplib::http::error::need_buffer)
            {
                ec = {};
            }
            else if (ec)
            {
                msg_.keep_alive(false);
            }
            else
            {
                semantic_done_ = true;
            }
            co_return ec;
        }

        // ---- 流式写 ----

        /// 写出 header 并进入流式写模式。分帧（chunked / content-length）由调用方在
        /// @ref base() 上自行配置；本对象不感知 relay / chunked 等业务语义。
        net::awaitable<boost::system::error_code>
        begin_stream()
        {
            auto lock = co_await lock_write();
            if (!lock)
            {
                co_return aborted();
            }
            co_return co_await begin_stream_locked();
        }

        /// 流式写一块 body，驱动到该块全部写完才返回：按 Content-Encoding 自动压缩
        /// （无转换编码时退化为 raw）。
        net::awaitable<boost::system::error_code>
        write_encoded(net::const_buffer const& data, bool more)
        {
            auto lock = co_await lock_write();
            if (!lock)
            {
                co_return aborted();
            }
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if (!header_sent_ || semantic_done_)
                {
                    co_return invalid_argument();
                }
            }
            else
            {
                if (!sr_ || !sr_->is_header_done() || sr_->is_done())
                {
                    co_return invalid_argument();
                }
            }
            co_return co_await write_encoded_locked(data, more);
        }

        /// 流式写一块 body：无条件原样透传（relay 等调用方指定的直通场景）。
        net::awaitable<boost::system::error_code>
        write_raw(net::const_buffer const& data, bool more)
        {
            auto lock = co_await lock_write();
            if (!lock)
            {
                co_return aborted();
            }
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if (!header_sent_ || semantic_done_)
                {
                    co_return invalid_argument();
                }
            }
            else
            {
                if (!sr_ || !sr_->is_header_done() || sr_->is_done())
                {
                    co_return invalid_argument();
                }
            }
            co_return co_await write_raw_locked(data, more);
        }

      private:
        /// 合并写允许的最大 body 字节数；超过则回退两步写以保留 header 写完的超时刷新点。
        /// 以 file_source 单块大小作为上界，保证有长度的 source 一次 next() 产出全部 body。
        static constexpr std::size_t coalesce_limit_ = file_source_chunk_size;

        /// 旧 serializer Task 的内联同步写能力（客户端/旧测试）；语义响应写路径的
        /// 同步快路径由协议前端自行实现，不在此探测。
        static constexpr bool has_sync_write_v = []() constexpr
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                return false;
            }
            else
            {
                return requires(Task& task, serializer_t& sr, boost::system::error_code& ec) {
                    { task.try_write(sr, ec) } -> std::convertible_to<bool>;
                };
            }
        }();
        static constexpr bool has_sync_write_header_v = []() constexpr
        {
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                return false;
            }
            else
            {
                return requires(Task& task, serializer_t& sr, boost::system::error_code& ec) {
                    { task.try_write_header(sr, ec) } -> std::convertible_to<bool>;
                };
            }
        }();

        static message_t
        make_message(std::pmr::memory_resource* arena)
        {
            return message_t(typename message_t::allocator_type { arena });
        }

        net::awaitable<util::async_mutex::guard>
        lock_write()
        {
            if (!write_mutex_)
            {
                co_return util::async_mutex::guard {};
            }
            co_return co_await write_mutex_->lock();
        }

        net::awaitable<boost::system::error_code>
        write_message_impl(bool headers_only)
        {
            // 无竞争（绝大多数请求）时同步 try_lock 拿锁，跳过多层 async_mutex 协程帧；
            // 只有确实被占用时才走异步等待。
            util::async_mutex::guard lock;
            if (write_mutex_)
            {
                lock = write_mutex_->try_lock();
                if (!lock)
                {
                    lock = co_await write_mutex_->lock();
                }
            }
            if (!lock)
            {
                co_return aborted();
            }
            if (header_done())
            {
                co_return invalid_argument();
            }
            prepare_payload();
            // 语义响应写路径由 deferred head + write_response_body_batch 在协议前端内
            // 把响应头与整批 body 段组合成同一次写出。
            co_return co_await write_message_locked(headers_only);
        }

        net::awaitable<boost::system::error_code>
        write_message_locked(bool headers_only)
        {
            boost::system::error_code ec;
            if (header_done())
            {
                co_return invalid_argument();
            }

            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if constexpr (IsRequest)
                {
                    if (headers_only)
                    {
                        co_await task_->write_request_head(msg_, true, ec);
                    }
                    else
                    {
                        co_await task_->write_request_head_deferred(msg_, ec);
                    }
                }
                else if (headers_only)
                {
                    // HEAD/1xx 等只发头的响应必须立即刷新，不能等待后续 body。
                    co_await task_->write_response_head(msg_, true, ec);
                }
                else if constexpr (semantic_deferred_response_writer_v<IsRequest, Task>)
                {
                    co_await task_->write_response_head_deferred(msg_, ec);
                }
                else
                {
                    co_await task_->write_response_head(msg_, false, ec);
                }
                if (ec)
                {
                    if constexpr (!IsRequest)
                    {
                        msg_.keep_alive(false);
                    }
                    co_return ec;
                }
                header_sent_ = true;
                if (headers_only)
                {
                    co_return ec;
                }
                if (!source_ || source_.content_length() == 0)
                {
                    co_return co_await write_raw_locked(net::const_buffer {}, false);
                }
                if constexpr (semantic_batch_writer_v<IsRequest, Task>)
                {
                    httplib::detail::write_batch batch;
                    if (!transforms_encoding())
                    {
                        for (;;)
                        {
                            auto chunk = co_await source_.async_next(ec);
                            if (ec)
                            {
                                batch.clear();
                                co_return ec;
                            }
                            if (!chunk)
                            {
                                co_return co_await write_raw_batch_locked(batch, false);
                            }
                            bool const last = !chunk->more;
                            if (!batch.append(chunk->data, chunk->keep_alive))
                            {
                                ec = co_await write_raw_batch_locked(batch, true);
                                if (ec)
                                {
                                    co_return ec;
                                }
                                bool const appended = batch.append(chunk->data, chunk->keep_alive);
                                (void)appended;
                                assert(appended);
                            }
                            if (last)
                            {
                                co_return co_await write_raw_batch_locked(batch, false);
                            }
                        }
                    }
                    // 动态压缩：明文按有界批次喂入编码器，每批产物经同一批量写接口落地；
                    // 分段租约只在喂入期间需要，压缩产物写出前由编码器内部缓冲持有。
                    for (;;)
                    {
                        auto chunk = co_await source_.async_next(ec);
                        if (ec)
                        {
                            batch.clear();
                            co_return ec;
                        }
                        if (!chunk)
                        {
                            co_return co_await write_encoded_batch_locked(batch, true);
                        }
                        bool const last = !chunk->more;
                        if (!batch.append(chunk->data, chunk->keep_alive))
                        {
                            ec = co_await write_encoded_batch_locked(batch, false);
                            if (ec)
                            {
                                co_return ec;
                            }
                            bool const appended = batch.append(chunk->data, chunk->keep_alive);
                            (void)appended;
                            assert(appended);
                        }
                        if (last)
                        {
                            co_return co_await write_encoded_batch_locked(batch, true);
                        }
                    }
                }
                for (;;)
                {
                    httplib::detail::source_chunk_t chunk;
                    if (source_)
                    {
                        chunk = co_await source_.async_next(ec);
                        if (ec)
                        {
                            co_return ec;
                        }
                    }
                    if (chunk)
                    {
                        ec = co_await write_encoded_locked(chunk->data, chunk->more);
                        if (ec)
                        {
                            co_return ec;
                        }
                        if (!chunk->more)
                        {
                            co_return boost::system::error_code {};
                        }
                        continue;
                    }
                    co_return co_await write_encoded_locked(net::const_buffer {}, false);
                }
            }
            else
            {

                // 序列化器惰性就绪：统一经 serializer() 这一处构造；
                // 分帧已由 write_message 在锁内调用一次 prepare_payload。
                auto& sr = serializer();

                // 先只写头：失败时 source_ 尚未被消费，调用方（如 client 死连接重试）
                // 可 reset_serializer() 后安全重发，不会丢 body。
                if constexpr (has_sync_write_header_v)
                {
                    if (!task_->try_write_header(sr, ec))
                    {
                        co_await task_->write_header(sr, ec);
                    }
                }
                else
                {
                    co_await task_->write_header(sr, ec);
                }
                if (ec)
                {
                    msg_.keep_alive(false);
                    co_return ec;
                }
                header_sent_ = true;

                // HEAD：头已写完就收工。body 留在 source_ 里不消费，序列化器停在 header_done——
                // 服务端不依赖 is_done()（只有客户端复用请求对象时才依赖，见 prepare_for_send()），
                // 所以这样即可，不必也不能走下面的收尾写：chunked 会写出 "0\r\n\r\n" 终止块，
                // 那几字节就是 body。
                if (headers_only)
                {
                    co_return ec;
                }

                // body 为空时，prepare_payload() 记的是 CL:0 + chunked(false)，线上不该有任何 body
                // 字节。但仍要把序列化器驱动到 done（客户端复用请求对象靠这个判定，见
                // prepare_for_send()），所以照常写一个空 body——只是必须走 write_raw_locked，绝不能走
                // write_encoded_locked：后者会冲刷编码器，产出一个 20 字节的空载荷 gzip 流
                // （RFC 1952）并写下去，与 CL:0 矛盾。对端按 CL:0 读 0 字节，剩下的流字节被当成下一个
                // 响应的开头（实测 beast.http:14 "bad version"），这条 keep-alive 连接就废了。
                //
                // "空"有两种形态，两个分支都得判：
                //   - source_ 为空指针：discard_body() 之后的状态，是有意保留的（HEAD 靠它保住显式
                //     Content-Length，见 prepare_payload 与 discard_body 的注释），此时压根没有
                //     content_length() 可问。实测「只设 Content-Type、不设 body」就会走到这里。
                //   - 挂了 source 但长度为 0：empty_source（set_empty() 用它代表无内容）与
                //     string_source("") 之类。empty_source::content_length() 就返回 0。
                // Content-Encoding 不影响这个判断：空 body 照样可能带它（server/http1/http1_session.cpp 协商时不看 body
                // 是否为空），而正因为没有字节可编码，才更不能凭空造出一个压缩流。
                // 注意不能靠 sr.is_done() 判断——实测头写完后它仍是 false，还需再 consume 一次
                // 才认到 body 结束。
                if (!source_ || source_.content_length() == 0)
                {
                    co_return co_await write_raw_locked(net::const_buffer {}, false);
                }

                // 逐块拉取 source，经统一原语落地；source 读尽后以空 body + more=false 收尾
                // （压缩时正是这一步冲刷编码器并写出 chunked 终止块）。这一步同时把序列化器驱动到
                // is_done()——请求对象要靠这个判定重置序列化器后复用（见 prepare_for_send()），
                // 所以不能因为"没有 body"就整个跳过。
                for (;;)
                {
                    httplib::detail::source_chunk_t chunk;
                    if (source_)
                    {
                        chunk = co_await source_.async_next(ec);
                        if (ec)
                        {
                            co_return ec;
                        }
                    }

                    if (chunk)
                    {
                        ec = co_await write_encoded_locked(chunk->data, chunk->more);
                        if (ec)
                        {
                            co_return ec;
                        }
                        if (!chunk->more)
                        {
                            co_return boost::system::error_code {};
                        }
                        continue;
                    }

                    co_return co_await write_encoded_locked(net::const_buffer {}, false);
                }
            }
        }

        net::awaitable<boost::system::error_code>
        begin_stream_locked()
        {
            boost::system::error_code ec;
            if (header_done())
            {
                co_return invalid_argument();
            }

            // 只重置 body 与编码器状态；chunked / content-length 由调用方事先在 base() 上配置
            // （relay 透传上游头、chunked 由调用方置位），故这里不能动 header。
            discard_body();
            (void)refresh_encoding();
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if constexpr (IsRequest)
                {
                    co_await task_->write_request_head(msg_, false, ec);
                }
                else
                {
                    co_await task_->write_response_head(msg_, false, ec);
                }
            }
            else
            {
                auto& sr = serializer();
                if constexpr (has_sync_write_header_v)
                {
                    if (!task_->try_write_header(sr, ec))
                    {
                        co_await task_->write_header(sr, ec);
                    }
                }
                else
                {
                    co_await task_->write_header(sr, ec);
                }
            }
            if (ec)
            {
                if constexpr (!(semantic_writer_v<IsRequest, Task> && IsRequest))
                {
                    msg_.keep_alive(false);
                }
                co_return ec;
            }
            header_sent_ = true;
            co_return ec;
        }

        /// 当前 message 是否配置了转换编码（gzip/br/...）；identity / 未设置时为否。
        bool
        transforms_encoding() const noexcept
        {
            return transforms_encoding_;
        }

        /// 在分帧/开始流式写时刷新缓存，避免逐块查压缩工厂；返回 Content-Encoding 原值
        /// 供调用方复用，省掉同一次分帧里的第二次字段查找。
        std::string_view
        refresh_encoding()
        {
            auto const encoding = msg_[httplib::http::field::content_encoding];
            transforms_encoding_ = !preencoded_ && !encoding.empty()
                                   && compress::compressor_factory::instance().is_supported_encoding(encoding);
            return encoding;
        }

        // ---- body 写原语（所有 body 字节最终由这两个函数落到序列化器）----

        /// 原始批量写：把一批有序段一次交给协议前端；more == false 结束本次消息。
        /// 段内的 keep_alive 租约在调用返回后释放（异步帧队列需在返回前自行持有）。
        net::awaitable<boost::system::error_code>
        write_raw_batch_locked(httplib::detail::write_batch& batch, bool more)
        {
            boost::system::error_code ec;
            if constexpr (semantic_batch_writer_v<IsRequest, Task>)
            {
                if constexpr (IsRequest)
                {
                    co_await task_->write_request_body_batch(batch.segments(), more, ec);
                }
                else
                {
                    co_await task_->write_response_body_batch(batch.segments(), more, ec);
                }
                batch.clear();
                if (ec)
                {
                    if constexpr (!IsRequest)
                    {
                        msg_.keep_alive(false);
                    }
                }
                else if (!more)
                {
                    semantic_done_ = true;
                }
                co_return ec;
            }
            else
            {
                for (auto const& segment : batch.segments())
                {
                    ec = co_await write_raw_locked(segment.data, more || &segment != &batch.segments().back());
                    if (ec)
                    {
                        batch.clear();
                        co_return ec;
                    }
                }
                if (batch.segments().empty())
                {
                    ec = co_await write_raw_locked(net::const_buffer {}, more);
                }
                batch.clear();
                co_return ec;
            }
        }

        /// 原始写：data 作为 body 字节直接交给序列化器，无条件不压缩（relay 透传 / identity）。
        net::awaitable<boost::system::error_code>
        write_raw_locked(net::const_buffer data, bool more)
        {
            boost::system::error_code ec;
            if constexpr (semantic_writer_v<IsRequest, Task>)
            {
                if constexpr (IsRequest)
                {
                    co_await task_->write_request_body(data, more, ec);
                }
                else
                {
                    co_await task_->write_response_body(data, more, ec);
                }
                if (ec)
                {
                    if constexpr (!IsRequest)
                    {
                        msg_.keep_alive(false);
                    }
                }
                else if (!more)
                {
                    semantic_done_ = true;
                }
                co_return ec;
            }
            else
            {
                msg_.body().data = data.size() > 0 ? const_cast<void*>(data.data()) : nullptr;
                msg_.body().size = data.size();
                msg_.body().more = more;

                // 统一经 serializer() 取序列化器：所有调用方（write_raw / write_encoded /
                // write_message_locked）都已写过 header，sr_ 必非空，这里只是不依赖调用顺序。
                if constexpr (has_sync_write_v)
                {
                    if (!task_->try_write(serializer(), ec))
                    {
                        co_await task_->write(serializer(), ec);
                    }
                }
                else
                {
                    co_await task_->write(serializer(), ec);
                }
                if (ec == httplib::http::error::need_buffer)
                {
                    ec = {};
                }
                else if (ec)
                {
                    msg_.keep_alive(false);
                }
                co_return ec;
            }
        }

        /// 复位编码器：新 body 按当前 Content-Encoding 就地复位（同编码复用 compressor），
        /// 同一 body 的后续块只消费上一轮产物。
        boost::system::error_code
        prepare_encoder()
        {
            if (!encoder_)
            {
                encoder_ = std::make_unique<httplib::detail::stream_encoder>();
            }
            if (encoder_dirty_)
            {
                encoder_dirty_ = false;
                boost::system::error_code ec;
                encoder_->reset(msg_[httplib::http::field::content_encoding], ec);
                return ec;
            }
            encoder_->consume_all();
            return {};
        }

        /// 动态压缩批次写：把一批明文段喂入编码器，产物经统一批量写接口一次落地。
        /// final 为真表示这是最后一批：关闭并冲刷编码器，且即使产物为空也写出结束块。
        net::awaitable<boost::system::error_code>
        write_encoded_batch_locked(httplib::detail::write_batch& batch, bool final)
        {
            boost::system::error_code ec = prepare_encoder();
            if (ec)
            {
                batch.clear();
                msg_.keep_alive(false);
                co_return ec;
            }
            auto const segments = batch.segments();
            for (std::size_t i = 0; i < segments.size(); ++i)
            {
                bool const more = !(final && i + 1 == segments.size());
                encoder_->feed(segments[i].data, more, ec);
                if (ec)
                {
                    batch.clear();
                    msg_.keep_alive(false);
                    co_return ec;
                }
            }
            if (final)
            {
                if (segments.empty())
                {
                    encoder_->feed(net::const_buffer {}, false, ec);
                    if (ec)
                    {
                        batch.clear();
                        msg_.keep_alive(false);
                        co_return ec;
                    }
                }
                encoder_->flush(ec);
                if (ec)
                {
                    batch.clear();
                    msg_.keep_alive(false);
                    co_return ec;
                }
            }
            batch.clear();
            auto const out = encoder_->buffer();
            if (out.size() == 0 && !final)
            {
                // 编码器仍在缓冲（尚未产出）：本轮无数据可发，等下一批明文。
                co_return boost::system::error_code {};
            }
            httplib::detail::write_batch out_batch;
            bool const appended = out_batch.append(out);
            (void)appended;
            assert(appended);
            co_return co_await write_raw_batch_locked(out_batch, !final);
        }

        /// 压缩写：按 message 配置的 Content-Encoding 自动压缩；非转换编码时退化为
        /// @ref write_raw_locked。data 明文喂入编码器，产物经 raw 落地；`more == false`
        /// 表示明文结束，冲刷编码器。编码器按需懒初始化。
        net::awaitable<boost::system::error_code>
        write_encoded_locked(net::const_buffer data, bool more)
        {
            if (!transforms_encoding())
            {
                co_return co_await write_raw_locked(data, more);
            }

            boost::system::error_code ec = prepare_encoder();
            if (ec)
            {
                msg_.keep_alive(false);
                co_return ec;
            }
            encoder_->feed(data, more, ec);
            if (ec)
            {
                msg_.keep_alive(false);
                co_return ec;
            }
            if (!more)
            {
                encoder_->flush(ec);
                if (ec)
                {
                    msg_.keep_alive(false);
                    co_return ec;
                }
            }

            auto out = encoder_->buffer();
            if (out.size() == 0 && more)
            {
                // 编码器仍在缓冲（尚未产出）：本轮无数据可发，等下一次 feed。
                co_return boost::system::error_code {};
            }
            co_return co_await write_raw_locked(out, more);
        }

        static boost::system::error_code
        aborted()
        {
            return net::error::make_error_code(net::error::operation_aborted);
        }

        static boost::system::error_code
        invalid_argument()
        {
            return boost::system::errc::make_error_code(boost::system::errc::invalid_argument);
        }

        // 声明在 msg_ 之前：msg_ 的字段集合可能分配自请求 arena，必须先把
        // msg_ 析构掉，再释放对 arena 所有者的引用。
        std::shared_ptr<void> arena_owner_;
        std::pmr::memory_resource* arena_ = nullptr;
        message_t msg_;
        Task* task_ = nullptr;
        // 服务端路径的内部状态从请求 arena 分配，guard / waiter 必须在 arena reset 前销毁。
        std::optional<util::async_mutex> write_mutex_;

        httplib::detail::source_variant source_;

        /// header 写出成功事实闩锁，见 @ref header_sent。
        bool header_sent_ = false;
        /// 语义写路径下响应是否已写完（等价 legacy 路径的 serializer::is_done()）。
        bool semantic_done_ = false;
        /// Content-Encoding 是否为受支持的转换编码，见 @ref refresh_encoding。
        bool transforms_encoding_ = false;
        /// body 是否已按 Content-Encoding 预编码（true 时原样发送，不再压缩）。
        bool preencoded_ = false;

        // 序列化器的 is_header_done() / is_done() 不是 const 成员，但
        // header_done() / body_done() 要作为只读查询使用；与原先 unique_ptr 在
        // const 成员函数里返回非 const 指针的语义保持一致。
        mutable std::optional<serializer_t> sr_;
        /// Content-Encoding 编码器，按连接复用；仅在需要压缩时才分配，避免每个
        /// 请求/响应槽位常驻编码器状态。
        std::unique_ptr<httplib::detail::stream_encoder> encoder_;
        /// 下一个 body 开始前需按当前 Content-Encoding 复位编码器。
        bool encoder_dirty_ = true;
    };
} // namespace httplib::detail
