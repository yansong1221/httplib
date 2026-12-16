#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "headers_impl.hpp"
#include <iterator>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib
{

    namespace
    {
        // beast::string_view 与 std::string_view 在不同 Boost 配置下可能是同一类型，
        // 也可能是两个类，故双向显式转换，不依赖任何一种假设。
        std::string_view
        to_sv(beast::string_view v) noexcept
        {
            return std::string_view(v.data(), v.size());
        }

        beast::string_view
        to_bsv(std::string_view v) noexcept
        {
            return beast::string_view(v.data(), v.size());
        }
        // 同一个名字的全部值，顺序即线上顺序。http::field 查表，string_view 走
        // beast 的大小写不敏感查找，故按 Key 分派。
        template <typename Key>
        std::vector<std::string_view>
        collect(detail::fields const& f, Key name)
        {
            std::vector<std::string_view> out;
            auto const r = f.equal_range(name);
            for (auto it = r.first; it != r.second; ++it)
            {
                out.push_back(to_sv(it->value()));
            }
            return out;
        }
    } // namespace

    // ---- header ----

    // header 只借用一个字段节点指针；拷贝/移动都是指针级操作，没有堆分配。
    namespace
    {
        using field_element = std::remove_reference_t<decltype(*std::declval<detail::fields::const_iterator>())>;

        field_element const*
        element_of(void const* p) noexcept
        {
            return static_cast<field_element const*>(p);
        }
    } // namespace

    header::header(header const& other) = default;

    header::header(header&& other) noexcept = default;

    header& header::operator=(header const& other) = default;

    header& header::operator=(header&& other) noexcept = default;

    header::~header() = default;

    void
    header::rebind(void const* element) noexcept
    {
        element_ = element;
    }

    field
    header::name() const noexcept
    {
        return httplib::detail::field_from_name(name_string());
    }

    std::string_view
    header::name_string() const noexcept
    {
        return to_sv(element_of(element_)->name_string());
    }

    std::string_view
    header::value() const noexcept
    {
        return to_sv(element_of(element_)->value());
    }

    // ---- headers ----

    detail::fields&
    get_fields(headers& self) noexcept
    {
        return headers::impl::fields_of(self);
    }

    detail::fields const&
    get_fields(headers const& self) noexcept
    {
        return headers::impl::fields_of(self);
    }

    headers::headers(borrowed_tag, void* borrowed) noexcept : p_(borrowed), owned_(nullptr) {}

    headers
    headers::borrow(void* borrowed) noexcept
    {
        return headers(borrowed_tag {}, borrowed);
    }

    headers::headers() : owned_(std::make_unique<impl>())
    {
        p_ = static_cast<detail::fields*>(owned_.get());
    }

    headers::headers(headers const& other)
    {
        if (other.owned_)
        {
            // 自有 -> 自有：深拷贝。
            owned_ = std::make_unique<impl>(*other.owned_);
            p_ = static_cast<detail::fields*>(owned_.get());
        }
        else
        {
            // 借用 -> 借用：仍是同一集合的视图（string_view 语义）。
            p_ = other.p_;
        }
    }

    headers::headers(headers&& other) noexcept : owned_(std::move(other.owned_)), p_(other.p_) { other.p_ = nullptr; }

    headers&
    headers::operator=(headers const& other)
    {
        if (this != &other)
        {
            headers tmp(other);
            *this = std::move(tmp);
        }
        return *this;
    }

    headers&
    headers::operator=(headers&& other) noexcept
    {
        if (this != &other)
        {
            owned_ = std::move(other.owned_);
            p_ = other.p_;
            other.p_ = nullptr;
        }
        return *this;
    }

    headers::~headers() = default;

    void
    headers::clear()
    {
        get_fields(*this).clear();
    }

    // 两个 operator[] 直接转发给 beast：其 const 重载恰是「find → 无则空 view →
    // 否则第一个匹配值」，与本库语义逐字一致，不必再包一层。
    std::string_view
    headers::operator[](field name) const
    {
        return to_sv(get_fields(*this)[httplib::detail::field_name(name)]);
    }

    std::string_view
    headers::operator[](std::string_view name) const
    {
        return to_sv(get_fields(*this)[name]);
    }

    std::string_view
    headers::at(field name) const
    {
        return to_sv(get_fields(*this).at(httplib::detail::field_name(name)));
    }

    std::string_view
    headers::at(std::string_view name) const
    {
        return to_sv(get_fields(*this).at(name));
    }

    void
    headers::set(field name, std::string_view value)
    {
        get_fields(*this).set(httplib::detail::field_name(name), to_bsv(value));
    }

    void
    headers::set(std::string_view name, std::string_view value)
    {
        get_fields(*this).set(name, to_bsv(value));
    }

    void
    headers::insert(field name, std::string_view value)
    {
        get_fields(*this).insert(httplib::detail::field_name(name), to_bsv(value));
    }

    void
    headers::insert(std::string_view name, std::string_view value)
    {
        get_fields(*this).insert(name, to_bsv(value));
    }

    void
    headers::erase(field name)
    {
        get_fields(*this).erase(httplib::detail::field_name(name));
    }

    void
    headers::erase(std::string_view name)
    {
        get_fields(*this).erase(name);
    }

    bool
    headers::has(field name) const
    {
        auto const& f = get_fields(*this);
        return f.find(httplib::detail::field_name(name)) != f.end();
    }

    bool
    headers::has(std::string_view name) const
    {
        auto const& f = get_fields(*this);
        return f.find(name) != f.end();
    }

    std::size_t
    headers::count(field name) const
    {
        return get_fields(*this).count(httplib::detail::field_name(name));
    }

    std::size_t
    headers::count(std::string_view name) const
    {
        return get_fields(*this).count(name);
    }

    std::vector<std::string_view>
    headers::values(field name) const
    {
        return collect(get_fields(*this), httplib::detail::field_name(name));
    }

    std::vector<std::string_view>
    headers::values(std::string_view name) const
    {
        return collect(get_fields(*this), name);
    }

    // 定义在 .cpp 的协程：帧在此实例化，公共头里就看不到任何 Boost 类型。帧只存引用
    // 与指针，故借用调用方的字段集合。产出 header const&，那一个 header 沿链复用。
    std::generator<header const&>
    headers::fields() const
    {
        auto const& f = get_fields(*this);

        header h;
        for (auto it = f.begin(), last = f.end(); it != last; ++it)
        {
            h.rebind(std::addressof(*it));
            co_yield h;
        }
    }

    std::size_t
    headers::size() const
    {
        auto const& f = get_fields(*this);
        return static_cast<std::size_t>(std::distance(f.begin(), f.end()));
    }

    bool
    headers::empty() const
    {
        return size() == 0;
    }

    void
    headers::merge(headers const& other)
    {
        auto& dst = get_fields(*this);
        auto const& src = get_fields(other);

        // 自合并必须先快照：beast 的 insert 追加在 end 之前，遍历时 ++it 会再次走到
        // 刚插入的节点，边遍历边追加会无限循环。
        if (&dst == &src)
        {
            std::vector<std::pair<std::string, std::string>> snapshot;
            snapshot.reserve(static_cast<std::size_t>(std::distance(src.begin(), src.end())));
            for (auto it = src.begin(), last = src.end(); it != last; ++it)
            {
                snapshot.emplace_back(to_sv(it->name_string()), to_sv(it->value()));
            }
            for (auto const& [name, value] : snapshot)
            {
                dst.insert(name, value);
            }
            return;
        }

        for (auto it = src.begin(), last = src.end(); it != last; ++it)
        {
            // 必须用 name_string()：非标准头的 name() 是 field::unknown，传给
            // insert(field, ...) 会被 beast 拒绝；标准头的 name_string() 就是该枚举的
            // 规范拼写，故结果与 insert(field, ...) 一致。
            dst.insert(to_sv(it->name_string()), to_sv(it->value()));
        }
    }

    // ---- headers_view ----
    // 查询/遍历实现全部复用 headers；私有继承只隐藏 mutator，public 区用 using
    // 重新暴露只读成员，避免为每个查询接口写一遍转发样板。

    headers_view::headers_view() = default;

    headers_view::headers_view(headers const& source) : headers(source) {}

    headers_view::headers_view(headers_view const&) = default;

    headers_view::headers_view(headers_view&&) noexcept = default;

    headers_view& headers_view::operator=(headers_view const&) = default;

    headers_view& headers_view::operator=(headers_view&&) noexcept = default;

    headers_view::~headers_view() = default;

    headers const&
    headers_view::as_headers() const noexcept
    {
        return static_cast<headers const&>(*this);
    }

} // namespace httplib
