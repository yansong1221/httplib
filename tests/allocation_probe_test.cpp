#include "common.hpp"
#include "httplib/server/response.hpp"
#include <atomic>
#include <boost/asio/ip/tcp.hpp>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <future>
#include <new>
#include <string_view>
#include <thread>

// ---------------------------------------------------------------------------
// 全局 operator new 计数探针。
//
// 运行时按开关记录本进程内所有线程的堆分配次数（线程可用 thread_local 屏蔽，
// 例如测量客户端自身）。探针只在静态链接配置下有意义：shared 构建中库在 DLL
// 内使用自己的 CRT，exe 的 operator new 覆盖不到。
// ---------------------------------------------------------------------------

namespace
{
    std::atomic<std::uint64_t> g_alloc_count { 0 };
    std::atomic<bool> g_alloc_enabled { false };
    thread_local bool tls_ignore_allocs = false;

    inline void*
    probe_alloc(std::size_t n, std::size_t align)
    {
        if (g_alloc_enabled.load(std::memory_order_relaxed) && !tls_ignore_allocs)
        {
            g_alloc_count.fetch_add(1, std::memory_order_relaxed);
        }
        if (n == 0)
        {
            n = 1;
        }
#ifdef _WIN32
        if (align > alignof(std::max_align_t))
        {
            return _aligned_malloc(n, align);
        }
        return std::malloc(n);
#else
        if (align > alignof(std::max_align_t))
        {
            auto const rounded = (n + align - 1) / align * align;
            return std::aligned_alloc(align, rounded);
        }
        return std::malloc(n);
#endif
    }

    inline void
    probe_free(void* p, std::size_t align) noexcept
    {
        if (!p)
        {
            return;
        }
#ifdef _WIN32
        if (align > alignof(std::max_align_t))
        {
            _aligned_free(p);
            return;
        }
        (void)align;
#endif
        std::free(p);
    }

    /// 在固定容量缓冲中读取一条 Content-Length 定界的 keep-alive 响应。
    bool
    read_one_response(net::ip::tcp::socket& sock, char* buf, std::size_t cap, boost::system::error_code& ec)
    {
        std::size_t used = 0;
        std::size_t header_end = std::string_view::npos;
        std::size_t body_len = 0;
        bool have_len = false;
        for (;;)
        {
            if (header_end == std::string_view::npos)
            {
                auto const view = std::string_view(buf, used);
                auto const pos = view.find("\r\n\r\n");
                if (pos != std::string_view::npos)
                {
                    header_end = pos + 4;
                    // 解析 Content-Length。
                    std::size_t line = 0;
                    while (line < pos)
                    {
                        auto eol = view.find("\r\n", line);
                        if (eol == std::string_view::npos || eol > pos)
                        {
                            break;
                        }
                        auto const ln = view.substr(line, eol - line);
                        auto const colon = ln.find(':');
                        if (colon != std::string_view::npos)
                        {
                            std::string_view key = ln.substr(0, colon);
                            if (key.size() == 14)
                            {
                                bool match = true;
                                char const* needle = "content-length";
                                for (std::size_t i = 0; i < key.size(); ++i)
                                {
                                    auto const c = static_cast<char>(
                                        std::tolower(static_cast<unsigned char>(key[i])));
                                    if (c != needle[i])
                                    {
                                        match = false;
                                        break;
                                    }
                                }
                                if (match)
                                {
                                    auto val = ln.substr(colon + 1);
                                    std::size_t n = 0;
                                    for (char c : val)
                                    {
                                        if (c >= '0' && c <= '9')
                                        {
                                            n = n * 10 + static_cast<std::size_t>(c - '0');
                                        }
                                        else if (n != 0)
                                        {
                                            break;
                                        }
                                    }
                                    body_len = n;
                                    have_len = true;
                                }
                            }
                        }
                        line = eol + 2;
                    }
                }
            }
            if (header_end != std::string_view::npos && have_len && used >= header_end + body_len)
            {
                return true;
            }
            if (used == cap)
            {
                ec = boost::system::errc::make_error_code(boost::system::errc::message_size);
                return false;
            }
            auto const n = sock.read_some(net::buffer(buf + used, cap - used), ec);
            if (ec)
            {
                return false;
            }
            used += n;
        }
    }
} // namespace

// 全局 operator new / delete 覆盖：所有变体都走同一探针与 malloc/free。
void*
operator new(std::size_t n)
{
    auto* p = probe_alloc(n, alignof(std::max_align_t));
    if (!p)
    {
        throw std::bad_alloc {};
    }
    return p;
}

void*
operator new[](std::size_t n)
{
    auto* p = probe_alloc(n, alignof(std::max_align_t));
    if (!p)
    {
        throw std::bad_alloc {};
    }
    return p;
}

void*
operator new(std::size_t n, std::nothrow_t const&) noexcept
{
    return probe_alloc(n, alignof(std::max_align_t));
}

void*
operator new[](std::size_t n, std::nothrow_t const&) noexcept
{
    return probe_alloc(n, alignof(std::max_align_t));
}

void*
operator new(std::size_t n, std::align_val_t align)
{
    auto const a = static_cast<std::size_t>(align);
    auto* p = probe_alloc(n, a);
    if (!p)
    {
        throw std::bad_alloc {};
    }
    return p;
}

void*
operator new[](std::size_t n, std::align_val_t align)
{
    auto const a = static_cast<std::size_t>(align);
    auto* p = probe_alloc(n, a);
    if (!p)
    {
        throw std::bad_alloc {};
    }
    return p;
}

void*
operator new(std::size_t n, std::align_val_t align, std::nothrow_t const&) noexcept
{
    return probe_alloc(n, static_cast<std::size_t>(align));
}

void*
operator new[](std::size_t n, std::align_val_t align, std::nothrow_t const&) noexcept
{
    return probe_alloc(n, static_cast<std::size_t>(align));
}

void
operator delete(void* p) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete[](void* p) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete(void* p, std::size_t) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete[](void* p, std::size_t) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete(void* p, std::nothrow_t const&) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete[](void* p, std::nothrow_t const&) noexcept
{
    probe_free(p, alignof(std::max_align_t));
}

void
operator delete(void* p, std::align_val_t align) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

void
operator delete[](void* p, std::align_val_t align) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

void
operator delete(void* p, std::size_t, std::align_val_t align) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

void
operator delete[](void* p, std::size_t, std::align_val_t align) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

void
operator delete(void* p, std::align_val_t align, std::nothrow_t const&) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

void
operator delete[](void* p, std::align_val_t align, std::nothrow_t const&) noexcept
{
    probe_free(p, static_cast<std::size_t>(align));
}

namespace
{
    constexpr bool kProbeSupported =
#ifdef HTTPLIB_TEST_STATIC_BUILD
        true;
#else
        false;
#endif

    /// 服务端单次 keep-alive 请求的分配次数。仅作当前基线的粗略护栏，主要价值是
    /// 打印数值，供优化前后对比。
    TEST_CASE("allocation probe: keep-alive GET per-request allocations", "[server][allocation]")
    {
        if (!kProbeSupported)
        {
            SKIP("allocation probe requires a static-library build");
        }

        net::thread_pool pool { 2 };
        httplib::server::http_server server(pool.get_executor());
        {
            auto null_sink = std::make_shared<spdlog::sinks::null_sink_mt>();
            auto lg = std::make_shared<spdlog::logger>("alloc_probe", null_sink);
            lg->set_level(spdlog::level::off);
            server.set_logger(lg);
        }
        server.router().template set_http_handler<httplib::http::method::get>(
            "/ping",
            [](httplib::server::request const&, httplib::server::response& res)
            { res.set_string_content(std::string("ok"), "text/plain"); });
        server.listen("127.0.0.1", 0);
        auto const ep = server.local_endpoint();
        auto run_future = server.run();

        // 主线程只做裸 socket 客户端，屏蔽客户端侧分配计数。
        tls_ignore_allocs = true;

        net::io_context ioc;
        net::ip::tcp::socket sock(ioc);
        boost::system::error_code ec;
        sock.connect(ep, ec);
        REQUIRE_FALSE(ec);

        std::string const request = "GET /ping HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n";
        char read_buf[4096];

        // 预热：建立连接态、槽位、模板等一次性开销。
        auto const warmup_written = net::write(sock, net::buffer(request), ec);
        REQUIRE_FALSE(ec);
        REQUIRE(warmup_written == request.size());
        REQUIRE(read_one_response(sock, read_buf, sizeof(read_buf), ec));
        REQUIRE_FALSE(ec);

        constexpr int kIterations = 200;
        g_alloc_count.store(0, std::memory_order_relaxed);
        g_alloc_enabled.store(true, std::memory_order_relaxed);
        for (int i = 0; i < kIterations; ++i)
        {
            auto const written = net::write(sock, net::buffer(request), ec);
            if (ec || written != request.size())
            {
                break;
            }
            if (!read_one_response(sock, read_buf, sizeof(read_buf), ec))
            {
                break;
            }
        }
        g_alloc_enabled.store(false, std::memory_order_relaxed);
        REQUIRE_FALSE(ec);

        auto const total = g_alloc_count.load(std::memory_order_relaxed);
        auto const per_request = static_cast<double>(total) / kIterations;
        INFO("keep-alive GET allocations: total=" << total << " per_request=" << per_request);
        WARN("keep-alive GET allocations per request: " << per_request);

        sock.close(ec);
        server.stop();
        run_future.wait();
        pool.join();
        // 基线护栏：阈值留足余量，首要作用是防止异常膨胀。
        REQUIRE(per_request < 500.0);
    }
} // namespace
