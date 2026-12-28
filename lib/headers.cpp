#include "headers_impl.hpp"
#include "httplib/http/enums.hpp"
#include "httplib/util/string_util.hpp"
#include <iterator>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httplib
{

    namespace
    {
        std::size_t
        field_size(httplib::http::fields const& f) noexcept
        {
            return static_cast<std::size_t>(std::distance(f.begin(), f.end()));
        }

        std::vector<std::string_view>
        field_values(httplib::http::fields const& f, std::string_view name)
        {
            std::vector<std::string_view> out;
            for (auto it = f.begin(), last = f.end(); it != last; ++it)
            {
                if (httplib::util::iequals(it->name_string(), name))
                {
                    out.push_back(it->value());
                }
            }
            return out;
        }
    } // namespace

    // ---- header ----

    // header 只借用一个字段节点指针；拷贝/移动都是指针级操作，没有堆分配。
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

    httplib::http::field
    header::name() const noexcept
    {
        return httplib::http::field_from_name(name_string());
    }

    std::string_view
    header::name_string() const noexcept
    {
        return static_cast<httplib::http::fields::entry const*>(element_)->name_string();
    }

    std::string_view
    header::value() const noexcept
    {
        return static_cast<httplib::http::fields::entry const*>(element_)->value();
    }

    // ---- headers ----

    httplib::http::fields&
    get_fields(headers& self) noexcept
    {
        return headers::impl::fields_of(self);
    }

    httplib::http::fields const&
    get_fields(headers const& self) noexcept
    {
        return headers::impl::fields_of(self);
    }

    headers::headers(borrowed_tag, void* borrowed) noexcept : p_(borrowed), owned_(nullptr)
    {
    }

    headers
    headers::borrow(void* borrowed) noexcept
    {
        return headers(borrowed_tag {}, borrowed);
    }

    headers::headers() : owned_(std::make_unique<impl>())
    {
        p_ = static_cast<httplib::http::fields*>(owned_.get());
    }

    headers::headers(headers const& other)
    {
        if (other.owned_)
        {
            // 自有 -> 自有：深拷贝。
            owned_ = std::make_unique<impl>(*other.owned_);
            p_ = static_cast<httplib::http::fields*>(owned_.get());
        }
        else
        {
            // 借用 -> 借用：仍是同一集合的视图（string_view 语义）。
            p_ = other.p_;
        }
    }

    headers::headers(headers&& other) noexcept : p_(other.p_), owned_(std::move(other.owned_))
    {
        other.p_ = nullptr;
    }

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

    std::string_view
    headers::operator[](httplib::http::field name) const
    {
        return get_fields(*this)[httplib::http::field_name(name)];
    }

    std::string_view
    headers::operator[](std::string_view name) const
    {
        return get_fields(*this)[name];
    }

    std::string_view
    headers::at(httplib::http::field name) const
    {
        return get_fields(*this).at(httplib::http::field_name(name));
    }

    std::string_view
    headers::at(std::string_view name) const
    {
        return get_fields(*this).at(name);
    }

    void
    headers::set(httplib::http::field name, std::string_view value)
    {
        get_fields(*this).set(httplib::http::field_name(name), value);
    }

    void
    headers::set(std::string_view name, std::string_view value)
    {
        get_fields(*this).set(name, value);
    }

    void
    headers::insert(httplib::http::field name, std::string_view value)
    {
        get_fields(*this).insert(httplib::http::field_name(name), value);
    }

    void
    headers::insert(std::string_view name, std::string_view value)
    {
        get_fields(*this).insert(name, value);
    }

    void
    headers::erase(httplib::http::field name)
    {
        get_fields(*this).erase(httplib::http::field_name(name));
    }

    void
    headers::erase(std::string_view name)
    {
        get_fields(*this).erase(name);
    }

    bool
    headers::has(httplib::http::field name) const
    {
        auto const& f = get_fields(*this);
        return f.find(httplib::http::field_name(name)) != f.end();
    }

    bool
    headers::has(std::string_view name) const
    {
        auto const& f = get_fields(*this);
        return f.find(name) != f.end();
    }

    std::size_t
    headers::count(httplib::http::field name) const
    {
        return get_fields(*this).count(httplib::http::field_name(name));
    }

    std::size_t
    headers::count(std::string_view name) const
    {
        return get_fields(*this).count(name);
    }

    std::vector<std::string_view>
    headers::values(httplib::http::field name) const
    {
        return field_values(get_fields(*this), httplib::http::field_name(name));
    }

    std::vector<std::string_view>
    headers::values(std::string_view name) const
    {
        return field_values(get_fields(*this), name);
    }

    // 定义在 .cpp 的协程：帧只存引用与指针，故借用调用方的字段集合。产出
    // header const&，那一个 header 沿链复用。
    std::generator<header const&>
    headers::fields() const
    {
        header h;

        auto const& f = get_fields(*this);
        for (auto it = f.begin(), last = f.end(); it != last; ++it)
        {
            h.rebind(std::addressof(*it));
            co_yield h;
        }
    }

    std::size_t
    headers::size() const
    {
        return field_size(get_fields(*this));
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

        if (static_cast<void const*>(std::addressof(dst)) == static_cast<void const*>(std::addressof(src)))
        {
            // 自合并必须先快照：插入新节点会让遍历再次访问到刚插入的同名字段。
            std::vector<std::pair<std::string, std::string>> snapshot;
            snapshot.reserve(static_cast<std::size_t>(std::distance(src.begin(), src.end())));
            for (auto it = src.begin(), last = src.end(); it != last; ++it)
            {
                snapshot.emplace_back(std::string(it->name_string()), std::string(it->value()));
            }
            for (auto const& [name, value] : snapshot)
            {
                dst.insert(name, value);
            }
            return;
        }

        for (auto it = src.begin(), last = src.end(); it != last; ++it)
        {
            dst.insert(it->name_string(), it->value());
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
