#pragma once
#include "body/body_writer.hpp"
#include "body/boundary.hpp"
#include "body/source.hpp"
#include "http/date.hpp"
#include "httplib/server/response.hpp"
#include "httplib/server/stream_writer.hpp"
#include "httplib/version.hpp"
#include "server/core/exchange.hpp"
#include "util/file_stat.hpp"
#include "util/mime_types.hpp"
#include <ctime>
#include <fmt/format.h>
#include <memory>
#include <memory_resource>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if defined(__linux__)
#include <time.h>
#endif

namespace httplib::server
{
    namespace detail
    {
        inline std::time_t
        current_time_seconds() noexcept
        {
#if defined(__linux__)
            // 粗粒度实时时钟走 vDSO 共享页，比 time() 更便宜；精度到毫秒级，
            // 对只精确到秒的 HTTP Date 足够。
            timespec ts {};
            if (::clock_gettime(CLOCK_REALTIME_COARSE, &ts) == 0)
            {
                return static_cast<std::time_t>(ts.tv_sec);
            }
#endif
            return ::time(nullptr);
        }

        static std::string const&
        get_current_gmt_date()
        {
            static thread_local std::time_t last_time = 0;
            static thread_local std::string cache;

            auto now = current_time_seconds();
            if (last_time != now)
            {
                cache = httplib::http::format_date(now);
                last_time = now;
            }
            return cache;
        }

        inline std::string const&
        get_server_string()
        {
            static std::string const value = std::string("httplib/") + HTTPLIB_VERSION_STRING;
            return value;
        }
    } // namespace detail

    class response::impl : public httplib::detail::body_writer<false, http_exchange>
    {
      public:
        using body_writer_t = httplib::detail::body_writer<false, http_exchange>;

        impl(unsigned int version,
             bool keep_alive,
             std::shared_ptr<http_exchange> conn,
             std::pmr::memory_resource* arena = nullptr)
            : body_writer_t(arena, conn)
            , conn_(std::move(conn))
        {
            attach(conn_.get(), conn_ ? conn_->executor() : net::any_io_executor {});

            this->base().result(httplib::http::status::not_found);
            this->base().version(version);
            this->base().set(httplib::http::field::server, detail::get_server_string());
            this->base().set(httplib::http::field::date, detail::get_current_gmt_date());
            this->keep_alive(keep_alive);
        }

        void
        set_result(httplib::http::status status)
        {
            if (header_sent())
            {
                return;
            }
            this->base().result(status);
        }

        void
        set_empty_content(httplib::http::status status)
        {
            if (header_sent())
            {
                return;
            }
            this->set_empty();
            this->base().result(status);
            this->content_length(0);
        }

        void
        set_error_content(httplib::http::status status)
        {
            auto content = fmt::format(
                R"(<html>
<head><title>{0} {1}</title></head>
<body bgcolor="white">
<center><h1>{0} {1}</h1></center>
<hr><center>{2}</center>
</body>
</html>)",
                (int)status,
                httplib::http::status_reason(status),
                this->base().at(httplib::http::field::server));

            set_string_content(std::move(content), "text/html; charset=utf-8", status);
        }

        void
        set_string_content(std::string_view data,
                           std::string_view content_type,
                           httplib::http::status status = httplib::http::status::ok)
        {
            if (header_sent())
            {
                return;
            }
            this->set_string_view(data, content_type);
            this->base().result(status);
        }
        void
        set_string_content(std::string&& data,
                           std::string_view content_type,
                           httplib::http::status status = httplib::http::status::ok)
        {
            if (header_sent())
            {
                return;
            }
            this->set_string(std::move(data), content_type);
            this->base().result(status);
        }

        void
        set_json_content(boost::json::value const& data, httplib::http::status status = httplib::http::status::ok)
        {
            set_json_content(boost::json::value(data), status);
        }
        void
        set_json_content(boost::json::value&& data, httplib::http::status status = httplib::http::status::ok)
        {
            if (header_sent())
            {
                return;
            }
            this->set_json(std::move(data));
            this->base().result(status);
        }

        void
        set_file_content(fs::path const& path, httplib::headers const& req_header = {})
        {
            set_file_content_variant(path, req_header, {}, {});
        }

        /// 发送 @p path 指向的文件；@p content_encoding 非空时表示该文件已是按此编码
        /// 预压缩好的表示（Content-Type 仍由 @p content_type 或原文件扩展名决定），
        /// 写 body 时原样发送，不再走压缩器。
        void
        set_file_content_variant(fs::path const& path,
                                 httplib::headers const& req_header,
                                 std::string_view content_type,
                                 std::string_view content_encoding)
        {
            if (header_sent())
            {
                return;
            }
            httplib::detail::file_stat meta;
            std::error_code ec;
            if (!httplib::detail::stat_file(path, meta, ec))
            {
                set_error_content(httplib::http::status::not_found);
                return;
            }
            set_file_content_with_stat(path, req_header, content_type, content_encoding, meta);
        }

        /// 以调用方已 stat 得到的 @p meta 发送文件，避免同一路径在一次请求内重复
        /// 取大小与修改时间（静态挂载已 stat 过一次时直接复用）。
        void
        set_file_content_with_stat(fs::path const& path,
                                   httplib::headers const& req_header,
                                   std::string_view content_type,
                                   std::string_view content_encoding,
                                   httplib::detail::file_stat const& meta)
        {
            if (header_sent())
            {
                return;
            }
            auto const file_size = meta.size;
            auto const file_write_time = meta.last_write_time;

            httplib::http::ranges ranges;
            if (!ranges.parse(req_header[httplib::http::field::range], file_size))
            {
                this->base().set(httplib::http::field::content_range, fmt::format("bytes */{}", file_size));
                set_empty_content(httplib::http::status::range_not_satisfiable);
                return;
            }
            // etag
            auto file_etag_str = fmt::format("W/{}-{}", file_size, file_write_time);
            if (req_header[httplib::http::field::if_none_match] == file_etag_str)
            {
                set_empty_content(httplib::http::status::not_modified);
                return;
            }
            // last modified
            auto file_gmt_date_str = httplib::http::format_date(file_write_time);
            if (req_header[httplib::http::field::if_modified_since] == file_gmt_date_str)
            {
                set_empty_content(httplib::http::status::not_modified);
                return;
            }

            httplib::detail::file_reader reader(path);
            boost::system::error_code open_ec;
            if (!reader.open(open_ec))
            {
                set_error_content(httplib::http::status::forbidden);
                return;
            }

            std::string resolved_content_type(content_type.empty() ? util::get_mime_type(path.extension().string())
                                                                   : std::string(content_type));

            this->base().set(httplib::http::field::etag, file_etag_str);
            this->base().set(httplib::http::field::last_modified, file_gmt_date_str);
            this->base().result(ranges.empty() ? httplib::http::status::ok : httplib::http::status::partial_content);
            if (ranges.empty())
            {
                // 预压缩表示暂不支持 Range（调用方需在 Range 请求上回退原始表示），
                // 不对外广告 Accept-Ranges。
                if (content_encoding.empty())
                {
                    this->base().set(httplib::http::field::accept_ranges, "bytes");
                }
            }
            else if (ranges.size() == 1)
            {
                auto const& range = ranges.front();
                this->base().set(httplib::http::field::content_range,
                                 std::format("bytes {}-{}/{}", range.first, range.second, file_size));
            }

            this->set_file(std::move(reader),
                           std::move(resolved_content_type),
                           std::move(ranges),
                           static_cast<std::uint64_t>(file_size));
            if (!content_encoding.empty())
            {
                this->base().set(httplib::http::field::content_encoding, content_encoding);
                this->set_preencoded(true);
            }
        }

        void
        set_form_data_content(std::vector<httplib::form_data::field>&& data)
        {
            if (header_sent())
            {
                return;
            }
            httplib::form_data value;
            value.boundary = httplib::detail::generate_boundary();
            value.fields = std::move(data);
            // 响应里的 file_path 属于调用方，不能随响应对象销毁而删除。
            value.params.remove_uploaded_files = false;
            this->set_form_data(std::move(value));
            this->base().result(httplib::http::status::ok);
        }

        void
        set_redirect(std::string_view url, httplib::http::status status = httplib::http::status::moved_permanently)
        {
            this->base().set(httplib::http::field::location, url);
            set_empty_content(status);
        }

        body_writer_t&
        writer()
        {
            return *this;
        }

        /// 内部接口：流式响应是否已写头但尚未收尾（serializer 未到 done）。
        /// 非流式响应与尚未写头的流式响应都由框架统一收口，不算未完成。
        bool
        stream_incomplete() const
        {
            return stream_writer_ && header_sent() && !body_done();
        }

        std::uint64_t
        epoch() const noexcept
        {
            return epoch_;
        }

        /// 连接级复用：原地重置消息/分帧/序列化器，字段集合只保留 Server/Date 两个默认
        /// 条目（位置与值缓冲容量原样不动，随后的 set() 原地覆盖旧值，稳态零分配），
        /// 其余条目原地析构——上一响应的处理器字段（ETag/X-Custom/Content-Type 等）
        /// 不得随 keep-alive 槽位泄漏进下一响应。递增 epoch 让旧 stream_writer 的弱引用
        /// 失效，不会写进下一条响应。连接对象与写锁在首次构造/attach 时已就绪，
        /// 同连接复用无需每请求重新挂接。
        void
        restart(unsigned int version, bool keep_alive)
        {
            ++epoch_;
            stream_writer_.reset();
            this->discard_body();
            this->reset_header_sent();
            this->base().result(httplib::http::status::not_found);
            this->base().version(version);
            auto& hdr = static_cast<http::fields&>(this->base());
            hdr.retain_only({ httplib::http::field::server, httplib::http::field::date });
            // 两个默认值在连接级复用时通常逐字不变，跳过 set 可避免每请求一次
            // Date 字符串拷贝（29 字节超出 SSO，会触发一次 arena 分配）。
            auto const& server = detail::get_server_string();
            if (hdr[httplib::http::field::server] != server)
            {
                hdr.set(httplib::http::field::server, server);
            }
            auto const& date = detail::get_current_gmt_date();
            if (hdr[httplib::http::field::date] != date)
            {
                hdr.set(httplib::http::field::date, date);
            }
            this->keep_alive(keep_alive);
        }

        static response
        create(unsigned int version,
               bool keep_alive,
               std::shared_ptr<http_exchange> conn,
               std::pmr::memory_resource* arena = nullptr)
        {
            if (arena)
            {
                return response(
                    std::allocate_shared<response::impl>(std::pmr::polymorphic_allocator<response::impl> { arena },
                                                         version,
                                                         keep_alive,
                                                         std::move(conn),
                                                         arena));
            }
            return response(std::make_shared<response::impl>(version, keep_alive, std::move(conn), arena));
        }

        std::shared_ptr<stream_writer> stream_writer_;
        // 交换所有者：提供写流与写超时，作用同 request 的读取端。
        std::shared_ptr<http_exchange> conn_;
        /// 复用代次：每次 restart 递增，旧 stream_writer 持有旧代次并返回 operation_aborted。
        std::uint64_t epoch_ = 1;
    };

} // namespace httplib::server
