#include "body/body_reader.hpp"
#include "body/sink.hpp"
#include "http/response_parser.h"
#include "httplib/http/body.hpp"
#include "httplib/util/async_event.hpp"
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace net = httplib::net;

namespace
{
    /// 假数据源：把预置字节直接经 response_parser::feed_head / feed_body 喂给 parser。
    /// 与 body_reader 仅通过 read_some(parser, ec) 交互 —— 无需真实 socket。
    class memory_source
    {
      public:
        memory_source(net::any_io_executor const&, std::string data) : data_(std::move(data)) {}

        template <typename Parser>
        void
        read_header(Parser& parser, boost::system::error_code& ec)
        {
            ec.clear();
            auto const n = parser.feed_head(data_.data(), data_.size(), ec);
            pos_ = n;
        }

        template <typename Parser>
        net::awaitable<void>
        read_some(Parser& parser, boost::system::error_code& ec)
        {
            ++read_calls_;
            // 可选读取次数上限：把"读不完就再来一轮"的死循环变成有界的确定性失败，
            // 否则防护一旦回归，测试是挂死而不是报错。
            if (max_reads_ != 0 && read_calls_ > max_reads_)
            {
                ec = net::error::operation_aborted;
                co_return;
            }
            ec.clear();
            if (pos_ >= data_.size())
            {
                parser.finish_eof(ec);
                co_return;
            }
            auto const n = parser.feed_body(data_.data() + pos_, data_.size() - pos_, ec);
            pos_ += n;
            if (!ec && n == 0 && parser.body_remaining() > 0)
            {
                ec = net::error::operation_aborted;
            }
        }

        std::size_t
        read_calls() const
        {
            return read_calls_;
        }

        void
        set_max_reads(std::size_t n)
        {
            max_reads_ = n;
        }

      private:
        std::string data_;
        std::size_t pos_ = 0;
        std::size_t read_calls_ = 0;
        std::size_t max_reads_ = 0; // 0 = 不限
    };

    std::string
    make_response(std::string const& body, std::string const& extra_headers = "")
    {
        return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + extra_headers + "\r\n"
               + body;
    }

    using response_reader = httplib::detail::body_reader<false, memory_source, httplib::detail::response_parser>;

    /// 在「读到 body 末尾」的那一刻把读协程挂住：此时 read_mutex_ 仍被持有，但 parser
    /// 已经 is_done()。用来复现 is_body_done() 的数据竞争 —— 锁外直读 parser 会给出
    /// "已读完"，而实际上还有数据没交给调用方。
    class hold_at_end_source
    {
      public:
        hold_at_end_source(net::any_io_executor const&,
                           std::string data,
                           std::promise<void>& reached,
                           httplib::util::async_event& release)
            : data_(std::move(data))
            , reached_(reached)
            , release_(release)
        {
        }

        template <typename Parser>
        void
        read_header(Parser& parser, boost::system::error_code& ec)
        {
            ec.clear();
            auto const n = parser.feed_head(data_.data(), data_.size(), ec);
            pos_ = n;
        }

        template <typename Parser>
        net::awaitable<void>
        read_some(Parser& parser, boost::system::error_code& ec)
        {
            ec.clear();
            if (pos_ < data_.size())
            {
                auto const n = parser.feed_body(data_.data() + pos_, data_.size() - pos_, ec);
                pos_ += n;
            }
            else
            {
                parser.finish_eof(ec);
            }
            if (hold_ && !ec && parser.is_done())
            {
                hold_ = false;
                reached_.set_value();
                co_await release_.wait();
            }
        }

      private:
        std::string data_;
        std::size_t pos_ = 0;
        std::promise<void>& reached_;
        httplib::util::async_event& release_;
        bool hold_ = true;
    };

    response_reader
    make_reader(std::unique_ptr<memory_source> const& source,
                std::unique_ptr<httplib::detail::response_parser> header_parser,
                std::uint64_t body_limit,
                net::any_io_executor ex)
    {
        return response_reader(ex, source.get(), std::move(*header_parser), body_limit);
    }
} // namespace

TEST_CASE("body_reader: materialize string body via fake source", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    auto source = std::make_unique<memory_source>(ex, make_response("hello world"));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 64 * 1024, ex);

    boost::system::error_code read_ec;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        { read_ec = co_await reader.read_body(httplib::detail::make_sink<httplib::detail::string_sink>(nullptr)); },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(read_ec);
    REQUIRE(reader.state().type() == httplib::detail::body_state::kind::string);
    REQUIRE(reader.state().as<std::string>() == "hello world");
    REQUIRE(reader.is_body_done());
}

TEST_CASE("body_reader: stream raw body via fake source", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    std::string body(10000, 'x');
    auto source = std::make_unique<memory_source>(ex, make_response(body));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);

    std::string got;
    boost::system::error_code read_ec;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            std::array<char, 512> buf {};
            for (;;)
            {
                auto n = co_await reader.read_some_raw(net::buffer(buf), read_ec);
                if (read_ec || n == 0)
                {
                    break;
                }
                got.append(buf.data(), n);
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(read_ec);
    REQUIRE(got == body);
    REQUIRE(reader.is_body_done());
}

// 回归：零长缓冲必须立刻返回 0，且不能去动 source。
//
// read_some_raw_locked 过去没有这道防护：body.size=0 时 parser 只会一直 need_buffer，
// consumed 恒为 0，于是 for 循环每轮都从 source 再拉一次。整个 body 会被堆进 parser 的
// 内部缓冲，直到 body 收完才返回 0 —— 一次本该立即返回的调用变成了"把整个 body 读进内存"。
// body_reader::read_some_raw 直接把调用方的 buffer 传进来，空缓冲即可触发。
// 解压路径 read_some_decoded_locked 早有同样的防护，这里一并锁住。
TEST_CASE("body_reader: zero-length buffer returns 0 without touching the source", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    std::string body(10000, 'x');
    auto source = std::make_unique<memory_source>(ex, make_response(body));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);
    // 兜底：防护若回归，空转会一直读到撞上这个上限报错，测试失败而不是挂死。
    // 200 远大于下文正常读所需（10000 字节 / 512 缓冲，约 20 轮）。
    source->set_max_reads(200);

    boost::system::error_code raw_ec;
    boost::system::error_code dec_ec;
    std::string got;
    std::size_t calls_after_blank = 0;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            auto raw_n = co_await reader.read_some_raw(net::mutable_buffer {}, raw_ec);
            REQUIRE(raw_n == 0);
            auto dec_n = co_await reader.read_some_decoded(net::mutable_buffer {}, dec_ec);
            REQUIRE(dec_n == 0);
            // 在后续正常读之前取样：交白卷时不该碰过 source。
            calls_after_blank = source->read_calls();

            // 交白卷不等于 body 读完：后续正常读仍应拿到全部数据。
            std::array<char, 512> buf {};
            for (;;)
            {
                auto n = co_await reader.read_some_raw(net::buffer(buf), raw_ec);
                if (raw_ec || n == 0)
                {
                    break;
                }
                got.append(buf.data(), n);
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(raw_ec);
    REQUIRE_FALSE(dec_ec);
    // 关键断言：交白卷时一次都没去读 source —— 既没有空转，也没有把 body 读进来。
    REQUIRE(calls_after_blank == 0);
    // 兜底确实生效（正常读之后计数增长了）。
    REQUIRE(source->read_calls() > 0);
    REQUIRE(got == body);
    REQUIRE(reader.is_body_done());
}

TEST_CASE("body_reader: stream decompressed body via fake source", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    std::string body(4096, 'y');
    auto source = std::make_unique<memory_source>(ex, make_response(body));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);

    std::string got;
    boost::system::error_code read_ec;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            std::array<char, 256> buf {};
            for (;;)
            {
                auto n = co_await reader.read_some_decoded(net::buffer(buf), read_ec);
                if (read_ec || n == 0)
                {
                    break;
                }
                got.append(buf.data(), n);
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(read_ec);
    REQUIRE(got == body);
    REQUIRE(reader.is_body_done());
}

// 回归：as_*() 返回 body_state 内部引用；read_body() 必须幂等（已物化时直接成功、
// 不覆盖 state_），否则调用方在 handler 内先取引用再 read_body() 会让引用悬垂。
TEST_CASE("body_reader: read_body is idempotent and keeps materialized references stable", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    auto source = std::make_unique<memory_source>(ex, make_response("{\"n\":42}"));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 64 * 1024, ex);

    boost::system::error_code ec1;
    boost::system::error_code ec2;
    bool stable = false;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            ec1 = co_await reader.read_body(httplib::detail::make_sink<httplib::detail::json_sink>(nullptr));
            REQUIRE_FALSE(ec1);
            auto const& body = reader.state().as<boost::json::value>();
            auto const* addr = &body;

            // 再次 read_body()：必须幂等、不覆盖 state_，引用地址与内容不变。
            ec2 = co_await reader.read_body();
            REQUIRE_FALSE(ec2);
            stable = (&reader.state().as<boost::json::value>() == addr) && (body.at("n").as_int64() == 42);
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(ec1);
    REQUIRE_FALSE(ec2);
    REQUIRE(stable);
}

// 回归：body 被流式读完之后，原始字节已在调用方手里，state_ 里不会再有物化结果。
// 旧实现此时让 read_body() 返回"成功"，随后 read_json() 的 take<json::value>() 会对
// 空 state_ 抛 std::bad_variant_access —— 协程里抛异常直接逃出接口，契约被破坏。
TEST_CASE("body_reader: typed read after streaming returns error instead of throwing", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    auto source = std::make_unique<memory_source>(ex, make_response("{\"a\":1}"));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);

    boost::system::error_code read_ec;
    bool has_value = false;
    bool has_error = false;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            // 先把 body 全部流式读走。
            std::array<char, 64> buf {};
            for (;;)
            {
                auto n = co_await reader.read_some_decoded(net::buffer(buf), read_ec);
                if (read_ec || n == 0)
                {
                    break;
                }
            }
            REQUIRE_FALSE(read_ec);
            REQUIRE(reader.is_body_done());

            // 再要求物化：必须返回错误，且不得抛异常。read_body() 自身也不能再"假成功"。
            auto drain_ec = co_await reader.read_body();
            REQUIRE(drain_ec == httplib::make_error_code(httplib::body_error::already_streamed));

            auto result = co_await reader.read_json();
            has_value = result.has_value();
            has_error = result.has_error();
            if (has_error)
            {
                REQUIRE(result.error() == httplib::make_error_code(httplib::body_error::already_streamed));
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE(has_value == false);
    REQUIRE(has_error);
}

TEST_CASE("body_reader: typed read after mismatched materialize returns error", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    auto source = std::make_unique<memory_source>(ex, make_response(""));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);

    boost::system::error_code read_ec;
    bool has_value = false;
    bool has_error = false;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            // 自动分发：无 body 时记为 empty。
            read_ec = co_await reader.read_body();
            REQUIRE_FALSE(read_ec);
            REQUIRE(reader.state().is_empty());

            // 再按 json 取：分支类型不匹配，必须返回错误而非抛 std::bad_variant_access。
            auto result = co_await reader.read_json();
            has_value = result.has_value();
            has_error = result.has_error();
            if (has_error)
            {
                REQUIRE(result.error() == httplib::make_error_code(httplib::body_error::type_mismatch));
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE(has_value == false);
    REQUIRE(has_error);
}

// 回归：is_body_done() 锁外直读 state_ / parser / decoder，而这三个字段只在对端持
// read_mutex_ 读取时才被改写。SSE/NDJSON/downloader 的 "while (!is_body_done())" 轮询
// 跨线程调用时就是数据竞争；更糟的是读协程已把 parser 读到末尾、却还没把数据交给调用方
// 时，锁外会误报 "已读完"，调用方据此收手就丢数据。
TEST_CASE("body_reader: is_body_done() is race-free while a read is in flight", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    std::string body(2048, 'z');
    std::promise<void> reached;
    auto reached_future = reached.get_future();
    httplib::util::async_event release(ex);

    auto source = std::make_unique<hold_at_end_source>(ex, make_response(body), reached, release);
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    using hold_reader = httplib::detail::body_reader<false, hold_at_end_source, httplib::detail::response_parser>;
    hold_reader reader(ex, source.get(), std::move(*hp), 1 << 20);

    std::string got;
    boost::system::error_code read_ec;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            std::array<char, 256> buf {};
            for (;;)
            {
                auto n = co_await reader.read_some_raw(net::buffer(buf), read_ec);
                if (read_ec || n == 0)
                {
                    break;
                }
                got.append(buf.data(), n);
            }
        },
        net::use_future);

    // 驱动 io_context 的线程独立于测试线程：is_body_done() 必须在读协程持锁期间被调用。
    std::thread th([&] { ioc.run(); });

    reached_future.wait();

    // 读协程正挂在 source 里，read_mutex_ 被持有，而 parser 已经读完。
    // 锁外直读会在这里误报 true。
    REQUIRE_FALSE(reader.is_body_done());

    release.notify_all();
    th.join();
    fut.get();

    REQUIRE_FALSE(read_ec);
    // 保守报 false 没有丢数据：body 仍然完整。
    REQUIRE(got == body);
    REQUIRE(reader.is_body_done());
}

#ifdef HTTPLIB_ENABLED_COMPRESS
// 回归：SSE/NDJSON reader 会先判 is_body_done() 再读。若实现让 is_body_done() 在解压器
// flush 之前就变 true，调用方会提前退出并丢掉 flush 才吐出的尾部解压数据。
TEST_CASE("body_reader: is_body_done() does not preempt decoder flush", "[body-reader]")
{
    net::io_context ioc;
    auto ex = ioc.get_executor();

    std::string body;
    for (int i = 0; i < 20000; ++i)
    {
        body += "payload-" + std::to_string(i) + "-abcdefghijklmnop\n";
    }

    auto wire = httplib::detail::encode(body, "gzip");
    REQUIRE(wire.has_value());

    auto source = std::make_unique<memory_source>(ex, make_response(*wire, "Content-Encoding: gzip\r\n"));
    auto hp = std::make_unique<httplib::detail::response_parser>();
    boost::system::error_code hec;
    source->read_header(*hp, hec);
    REQUIRE_FALSE(hec);

    auto reader = make_reader(source, std::move(hp), 1 << 20, ex);

    // 整段压缩数据一次读完（buf 远大于 wire），复现"最后一块原始数据读到即完成"的场景。
    std::string got;
    boost::system::error_code read_ec;
    auto fut = net::co_spawn(
        ioc,
        [&]() -> net::awaitable<void>
        {
            std::array<char, 1 << 16> buf {};
            while (!reader.is_body_done())
            {
                auto n = co_await reader.read_some_decoded(net::buffer(buf), read_ec);
                if (read_ec || n == 0)
                {
                    break;
                }
                got.append(buf.data(), n);
            }
        },
        net::use_future);
    ioc.run();
    fut.get();

    REQUIRE_FALSE(read_ec);
    REQUIRE(got == body);
    REQUIRE(reader.is_body_done());
}
#endif

TEST_CASE("body_state: as throws body_error", "[body-reader]")
{
    httplib::detail::body_state state;
    auto error_of = [](auto const& fn)
    {
        try
        {
            fn();
        }
        catch (boost::system::system_error const& e)
        {
            return e.code();
        }
        return boost::system::error_code {};
    };

    REQUIRE(error_of([&] { (void)state.as<std::string>(); })
            == httplib::make_error_code(httplib::body_error::not_read));

    state.set<std::string>("hello");
    REQUIRE(state.as<std::string>() == "hello");
    REQUIRE(error_of([&] { (void)state.as<boost::json::value>(); })
            == httplib::make_error_code(httplib::body_error::type_mismatch));

    state.set<httplib::detail::empty_tag>();
    REQUIRE(state.as<std::string>().empty());
}
