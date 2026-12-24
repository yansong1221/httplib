#include "http/fields.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cstddef>
#include <memory_resource>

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

TEST_CASE("fields_allocator: copy preserves the memory resource", "[fields-allocator]")
{
    counting_resource res;
    httplib::detail::fields_allocator<char> alloc(&res);

    auto copied = alloc.select_on_container_copy_construction();
    CHECK(copied.resource() == &res);

    {
        httplib::detail::fields f(httplib::detail::fields_allocator<char> {&res});
        f.set("X-Test", "value");
        REQUIRE(res.allocated > 0);

        httplib::detail::fields clone(f);
        CHECK(clone.get_allocator().resource() == &res);
        CHECK(clone["X-Test"] == "value");
        CHECK(res.allocated > 0);

        // 拷贝赋值同样不传播 allocator：目标保留自己的 resource。
        httplib::detail::fields assigned(httplib::detail::fields_allocator<char> {&res});
        assigned = clone;
        CHECK(assigned["X-Test"] == "value");
        CHECK(assigned.get_allocator().resource() == &res);
    }

    // 所有字段集合析构后，字节全部归还到同一个 resource。
    CHECK(res.deallocated == res.allocated);
}

TEST_CASE("fields_allocator: move assignment across resources does not propagate", "[fields-allocator]")
{
    counting_resource source_res;
    counting_resource target_res;

    httplib::detail::fields source(httplib::detail::fields_allocator<char> {&source_res});
    source.set("X-From", "source");

    httplib::detail::fields target(httplib::detail::fields_allocator<char> {&target_res});
    target = std::move(source);

    CHECK(target["X-From"] == "source");
    CHECK(target.get_allocator().resource() == &target_res);
    CHECK(source.get_allocator().resource() == &source_res);
    CHECK(target_res.allocated > 0);
}
