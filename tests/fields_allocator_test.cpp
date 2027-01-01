#include "http/fields.h"
#include "http/request_parser.h"
#include "httplib/http/enums.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <iterator>
#include <memory_resource>
#include <string>

namespace
{
    /// 记录分配/释放字节数的自定义 memory_resource，用来确认字段集合的全部
    /// 分配与释放都落在指定 arena 上，而不是悄悄退回默认堆。
    class counting_resource : public std::pmr::memory_resource
    {
      public:
        std::size_t allocated = 0;
        std::size_t deallocated = 0;

      private:
        void*
        do_allocate(std::size_t bytes, std::size_t alignment) override
        {
            allocated += bytes;
            return std::pmr::new_delete_resource()->allocate(bytes, alignment);
        }

        void
        do_deallocate(void* p, std::size_t bytes, std::size_t alignment) override
        {
            deallocated += bytes;
            std::pmr::new_delete_resource()->deallocate(p, bytes, alignment);
        }

        bool
        do_is_equal(std::pmr::memory_resource const& other) const noexcept override
        {
            return this == &other;
        }
    };
} // namespace

TEST_CASE("httplib::http::allocator: copy preserves the memory resource", "[fields-allocator]")
{
    counting_resource res;
    httplib::http::allocator<char> alloc(&res);

    auto copied = alloc.select_on_container_copy_construction();
    CHECK(copied.resource() == &res);

    {
        httplib::http::fields f(httplib::http::allocator<char> { &res });
        f.set("X-Test", "value");
        REQUIRE(res.allocated > 0);

        httplib::http::fields clone(f);
        CHECK(clone.get_allocator().resource() == &res);
        CHECK(clone["X-Test"] == "value");
        CHECK(res.allocated > 0);

        // 拷贝赋值同样不传播 allocator：目标保留自己的 resource。
        httplib::http::fields assigned(httplib::http::allocator<char> { &res });
        assigned = clone;
        CHECK(assigned["X-Test"] == "value");
        CHECK(assigned.get_allocator().resource() == &res);
    }

    // 所有字段集合析构后，字节全部归还到同一个 resource。
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("httplib::http::allocator: move assignment across resources does not propagate", "[fields-allocator]")
{
    counting_resource source_res;
    counting_resource target_res;

    httplib::http::fields source(httplib::http::allocator<char> { &source_res });
    source.set("X-From", "source");

    httplib::http::fields target(httplib::http::allocator<char> { &target_res });
    target = std::move(source);

    CHECK(target["X-From"] == "source");
    CHECK(target.get_allocator().resource() == &target_res);
    CHECK(source.get_allocator().resource() == &source_res);
    CHECK(target_res.allocated > 0);
}

TEST_CASE("httplib::http::fields: entries own copied names and values", "[fields-allocator]")
{
    httplib::http::fields f;
    std::string name = "X-Owned";
    std::string value = "payload";
    f.insert(name, value);
    name[0] = 'Y';
    value[0] = 'w';

    REQUIRE(f.size() == 1);
    CHECK(f.begin()->field_ == httplib::http::field::unknown);
    CHECK(f.begin()->name_string() == "X-Owned");
    CHECK(f.begin()->value() == "payload");

    std::string standard_value = "10";
    f.set(httplib::http::field::content_length, standard_value);
    standard_value = "99";
    CHECK(f["Content-Length"] == "10");
}

TEST_CASE("httplib::http::fields: streaming header keeps grouping and static standard names", "[fields-allocator]")
{
    counting_resource res;
    {
        httplib::http::fields f(httplib::http::allocator<char> { &res });

        // 标准头名归一到 HTTPLIB_FIELD_TABLE 的静态字面量（大小写不敏感），不为名字分配。
        auto* content_type = f.begin_header("cOnTeNt-TyPe");
        content_type->append("text/plain");
        auto const static_name = httplib::http::field_name(httplib::http::field::content_type);
        REQUIRE(f.size() == 1);
        CHECK(f.begin()->name_string() == static_name);
        CHECK(f.begin()->name_string().data() == static_name.data());

        // 交错出现的重复头仍按同名相邻归组，equal_range 覆盖全部值。
        auto* x_a = f.begin_header("X-Dup");
        x_a->append("1");
        auto* accept = f.begin_header("Accept");
        accept->append("*/*");
        auto* x_b = f.begin_header("x-dup");
        x_b->append("2");

        auto const range = f.equal_range("X-DUP");
        REQUIRE(std::distance(range.first, range.second) == 2);
        CHECK(range.first->value() == "1");
        CHECK(std::next(range.first)->value() == "2");
        CHECK(std::next(range.first)->name_string() == "x-dup");
        CHECK(f["Accept"] == "*/*");
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("httplib::http::fields: view block stays valid across move and materializes on write", "[fields-allocator]")
{
    counting_resource res;
    {
        httplib::http::fields f(httplib::http::allocator<char> { &res });
        constexpr std::string_view head = "GET /x HTTP/1.1\r\n"
                                          "Host: example.com\r\n"
                                          "X-Dup: one\r\n"
                                          "Accept: */*\r\n"
                                          "x-dup: two\r\n"
                                          "\r\n";
        char const* const base = f.begin_view_block(head.data(), head.size(), 4);
        auto slice = [base, head](std::string_view needle) -> std::string_view
        {
            auto const pos = head.find(needle);
            return std::string_view(base + pos, needle.size());
        };

        f.insert_view(httplib::http::field::host, slice("Host"), slice("example.com"));
        f.insert_view(httplib::http::field::unknown, slice("X-Dup"), slice("one"));
        f.insert_view(httplib::http::field::accept, slice("Accept"), slice("*/*"));
        f.insert_view(httplib::http::field::unknown, slice("x-dup"), slice("two"));

        CHECK(f["Host"] == "example.com");
        CHECK(f.count("X-Dup") == 2);
        auto const range = f.equal_range("X-DUP");
        REQUIRE(std::distance(range.first, range.second) == 2);
        CHECK(range.first->value() == "one");
        CHECK(std::next(range.first)->value() == "two");

        // move 后视图仍指向稳定块地址。
        httplib::http::fields moved(std::move(f));
        CHECK(moved["Host"] == "example.com");
        CHECK(moved["X-Dup"] == "one");
        CHECK(moved.begin()->value().data() >= base);

        // 首次写入把视图物化为自有字符串，地址不再依赖块。
        auto const old_value = moved["Host"];
        moved.set("Host", "changed.example");
        CHECK(moved["Host"] == "changed.example");
        CHECK(moved["Host"].data() != old_value.data());
        moved.set("X-Dup", "single");
        CHECK(moved.count("X-Dup") == 1);
        CHECK(moved["X-Dup"] == "single");
        CHECK(moved["Accept"] == "*/*");
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("httplib::http::request_parser: parsed head is view-backed and survives move", "[fields-allocator]")
{
    counting_resource res;
    {
        httplib::http::request_parser parser(&res, 65536, 1024 * 1024);
        std::string wire = "BREW /tea?x=1 HTTP/1.1\r\n"
                           "Host: example.org\r\n"
                           "X-Dup: a\r\n"
                           "X-Dup: b\r\n"
                           "\r\n";
        boost::system::error_code ec;
        auto const n = parser.feed_head(wire.data(), wire.size(), ec);
        REQUIRE_FALSE(ec);
        CHECK(n == wire.size());

        auto& msg = parser.get();
        CHECK(msg.method_string() == "BREW");
        CHECK(msg.target() == "/tea?x=1");
        CHECK(msg.count("X-Dup") == 2);
        CHECK(msg["Host"] == "example.org");

        // 输入缓冲被改写后视图仍有效：名字/值来自消息自己的头部块。
        wire.assign(wire.size(), 'x');
        CHECK(msg.method_string() == "BREW");
        CHECK(msg.target() == "/tea?x=1");
        CHECK(msg["Host"] == "example.org");

        // move 后起始行与字段视图仍指向随消息转移的块。
        httplib::http::request_message moved(std::move(msg));
        CHECK(moved.method_string() == "BREW");
        CHECK(moved.target() == "/tea?x=1");
        CHECK(moved["Host"] == "example.org");
        CHECK(moved["X-Dup"] == "a");
        auto const range = moved.equal_range("X-Dup");
        REQUIRE(std::distance(range.first, range.second) == 2);
        CHECK(std::next(range.first)->value() == "b");

        // 首次写入物化全部视图条目。
        auto const old_host = moved["Host"];
        moved.set("Host", "changed.org");
        CHECK(moved["Host"] == "changed.org");
        auto host_entry = moved.find("Host");
        REQUIRE(host_entry != moved.end());
        CHECK(host_entry->value().data() != old_host.data());
        CHECK(moved["X-Dup"] == "a");
    }
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("httplib::http::request_message: cross-resource move materializes start line", "[fields-allocator]")
{
    counting_resource source_res;
    counting_resource target_res;
    {
        httplib::http::request_message source(httplib::http::allocator<char> { &source_res });
        constexpr std::string_view head = "BREW /tea HTTP/1.1\r\nHost: source.example\r\n\r\n";
        char const* const base = source.begin_view_block(head.data(), head.size(), 1);
        auto slice = [base, head](std::string_view needle) -> std::string_view
        {
            auto const pos = head.find(needle);
            return std::string_view(base + pos, needle.size());
        };
        source.insert_view(httplib::http::field::host, slice("Host"), slice("source.example"));
        source.assign_parsed_line(httplib::http::method::unknown, slice("BREW"), slice("/tea"));

        httplib::http::request_message target(httplib::http::allocator<char> { &target_res });
        target = std::move(source);

        CHECK(target.method_string() == "BREW");
        CHECK(target.target() == "/tea");
        CHECK(target["Host"] == "source.example");
        CHECK(target.get_allocator().resource() == &target_res);
    }
    CHECK(source_res.deallocated == source_res.allocated);
    CHECK(target_res.deallocated == target_res.allocated);
}

TEST_CASE("httplib::http::fields: view move assignment across resources keeps views alive", "[fields-allocator]")
{
    counting_resource source_res;
    counting_resource target_res;
    {
        httplib::http::fields source(httplib::http::allocator<char> { &source_res });
        constexpr std::string_view head = "Host: source.example\r\nX-Own: v\r\n\r\n";
        char const* const base = source.begin_view_block(head.data(), head.size(), 2);
        source.insert_view(httplib::http::field::host,
                           std::string_view(base + head.find("Host"), 4),
                           std::string_view(base + head.find("source.example"), 14));
        source.insert_view(httplib::http::field::unknown,
                           std::string_view(base + head.find("X-Own"), 5),
                           std::string_view(base + head.find("v"), 1));

        httplib::http::fields target(httplib::http::allocator<char> { &target_res });
        target = std::move(source);

        CHECK(target["Host"] == "source.example");
        CHECK(target["X-Own"] == "v");
        CHECK(target.get_allocator().resource() == &target_res);
    }
    CHECK(source_res.deallocated == source_res.allocated);
    CHECK(target_res.deallocated == target_res.allocated);
}
