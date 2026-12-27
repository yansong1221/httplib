#include "beast_alias.hpp"
#include "enum_conv.hpp"
#include "headers_impl.hpp"
#include <boost/algorithm/string/predicate.hpp>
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
        template <typename V>
        std::string_view
        to_sv(V const& v) noexcept
        {
            return std::string_view(v.data(), v.size());
        }

        beast::string_view
        to_bsv(std::string_view v) noexcept
        {
            return beast::string_view(v.data(), v.size());
        }

        template <typename F>
        constexpr bool is_own_fields_v = std::is_same_v<std::decay_t<F>, detail::fields>;

        template <typename F>
        std::string_view
        field_get(F const& f, std::string_view name)
        {
            if constexpr (is_own_fields_v<F>)
            {
                return f[name];
            }
            else
            {
                return to_sv(f[to_bsv(name)]);
            }
        }

        template <typename F>
        std::string_view
        field_at(F const& f, std::string_view name)
        {
            if constexpr (is_own_fields_v<F>)
            {
                return f.at(name);
            }
            else
            {
                return to_sv(f.at(to_bsv(name)));
            }
        }

        template <typename F>
        void
        field_set(F& f, std::string_view name, std::string_view value)
        {
            if constexpr (is_own_fields_v<F>)
            {
                f.set(name, value);
            }
            else
            {
                f.set(to_bsv(name), to_bsv(value));
            }
        }

        template <typename F>
        void
        field_insert(F& f, std::string_view name, std::string_view value)
        {
            if constexpr (is_own_fields_v<F>)
            {
                f.insert(name, value);
            }
            else
            {
                f.insert(to_bsv(name), to_bsv(value));
            }
        }

        template <typename F>
        void
        field_erase(F& f, std::string_view name)
        {
            if constexpr (is_own_fields_v<F>)
            {
                f.erase(name);
            }
            else
            {
                f.erase(to_bsv(name));
            }
        }

        template <typename F>
        bool
        field_has(F const& f, std::string_view name)
        {
            if constexpr (is_own_fields_v<F>)
            {
                return f.find(name) != f.end();
            }
            else
            {
                return f.find(to_bsv(name)) != f.end();
            }
        }

        template <typename F>
        std::size_t
        field_count(F const& f, std::string_view name)
        {
            if constexpr (is_own_fields_v<F>)
            {
                return f.count(name);
            }
            else
            {
                return f.count(to_bsv(name));
            }
        }

        template <typename F>
        std::size_t
        field_size(F const& f)
        {
            return static_cast<std::size_t>(std::distance(f.begin(), f.end()));
        }

        template <typename F>
        std::vector<std::string_view>
        field_values(F const& f, std::string_view name)
        {
            std::vector<std::string_view> out;
            for (auto it = f.begin(), last = f.end(); it != last; ++it)
            {
                if (boost::algorithm::iequals(to_sv(it->name_string()), name))
                {
                    out.push_back(to_sv(it->value()));
                }
            }
            return out;
        }

        template <typename Dst, typename Src>
        void
        merge_from(Dst& dst, Src const& src)
        {
            if (static_cast<void const*>(std::addressof(dst)) == static_cast<void const*>(std::addressof(src)))
            {
                // 自合并必须先快照：插入新节点会让遍历再次访问到刚插入的同名字段。
                std::vector<std::pair<std::string, std::string>> snapshot;
                snapshot.reserve(static_cast<std::size_t>(std::distance(src.begin(), src.end())));
                for (auto it = src.begin(), last = src.end(); it != last; ++it)
                {
                    snapshot.emplace_back(to_sv(it->name_string()), to_sv(it->value()));
                }
                for (auto const& [name, value] : snapshot)
                {
                    field_insert(dst, name, value);
                }
                return;
            }

            for (auto it = src.begin(), last = src.end(); it != last; ++it)
            {
                auto const name = to_sv(it->name_string());
                auto const value = to_sv(it->value());
                field_insert(dst, name, value);
            }
        }
    } // namespace

    // ---- header ----

    // header 只借用一个字段节点指针；拷贝/移动都是指针级操作，没有堆分配。
    namespace
    {
        using beast_element = std::remove_cv_t<
            std::remove_reference_t<decltype(*std::declval<detail::beast_fields::const_iterator>())>>;

        detail::fields::entry const*
        own_element_of(void const* p) noexcept
        {
            return static_cast<detail::fields::entry const*>(p);
        }

        beast_element const*
        beast_element_of(void const* p) noexcept
        {
            return static_cast<beast_element const*>(p);
        }
    } // namespace

    header::header(header const& other) = default;

    header::header(header&& other) noexcept = default;

    header& header::operator=(header const& other) = default;

    header& header::operator=(header&& other) noexcept = default;

    header::~header() = default;

    void
    header::rebind(void const* element, bool beast) noexcept
    {
        element_ = element;
        beast_ = beast;
    }

    field
    header::name() const noexcept
    {
        return httplib::detail::field_from_name(name_string());
    }

    std::string_view
    header::name_string() const noexcept
    {
        if (beast_)
        {
            return to_sv(beast_element_of(element_)->name_string());
        }
        return own_element_of(element_)->name_string();
    }

    std::string_view
    header::value() const noexcept
    {
        if (beast_)
        {
            return to_sv(beast_element_of(element_)->value());
        }
        return own_element_of(element_)->value();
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

    namespace
    {
        template <typename Fn>
        auto
        with_const_fields(headers const& h, Fn&& fn) -> decltype(fn(std::declval<detail::fields const&>()))
        {
            if (headers::impl::is_beast(h))
            {
                return fn(headers::impl::beast_fields_of(h));
            }
            return fn(get_fields(h));
        }

        template <typename Fn>
        void
        with_mutable_fields(headers& h, Fn&& fn)
        {
            if (headers::impl::is_beast(h))
            {
                fn(headers::impl::beast_fields_of(h));
                return;
            }
            fn(get_fields(h));
        }
    } // namespace

    headers::headers(borrowed_tag, void* borrowed, bool beast_backed) noexcept
        : p_(borrowed)
        , owned_(nullptr)
        , beast_backed_(beast_backed)
    {
    }

    headers
    headers::borrow(void* borrowed, bool beast_backed) noexcept
    {
        return headers(borrowed_tag {}, borrowed, beast_backed);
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
            beast_backed_ = other.beast_backed_;
        }
    }

    headers::headers(headers&& other) noexcept
        : p_(other.p_)
        , owned_(std::move(other.owned_))
        , beast_backed_(other.beast_backed_)
    {
        other.p_ = nullptr;
        other.beast_backed_ = false;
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
            beast_backed_ = other.beast_backed_;
            other.p_ = nullptr;
            other.beast_backed_ = false;
        }
        return *this;
    }

    headers::~headers() = default;

    void
    headers::clear()
    {
        with_mutable_fields(*this, [](auto& f) { f.clear(); });
    }

    std::string_view
    headers::operator[](field name) const
    {
        auto const n = httplib::detail::field_name(name);
        return with_const_fields(*this, [&](auto const& f) -> std::string_view { return field_get(f, n); });
    }

    std::string_view
    headers::operator[](std::string_view name) const
    {
        return with_const_fields(*this, [&](auto const& f) -> std::string_view { return field_get(f, name); });
    }

    std::string_view
    headers::at(field name) const
    {
        auto const n = httplib::detail::field_name(name);
        return with_const_fields(*this, [&](auto const& f) -> std::string_view { return field_at(f, n); });
    }

    std::string_view
    headers::at(std::string_view name) const
    {
        return with_const_fields(*this, [&](auto const& f) -> std::string_view { return field_at(f, name); });
    }

    void
    headers::set(field name, std::string_view value)
    {
        auto const n = httplib::detail::field_name(name);
        with_mutable_fields(*this, [&](auto& f) { field_set(f, n, value); });
    }

    void
    headers::set(std::string_view name, std::string_view value)
    {
        with_mutable_fields(*this, [&](auto& f) { field_set(f, name, value); });
    }

    void
    headers::insert(field name, std::string_view value)
    {
        auto const n = httplib::detail::field_name(name);
        with_mutable_fields(*this, [&](auto& f) { field_insert(f, n, value); });
    }

    void
    headers::insert(std::string_view name, std::string_view value)
    {
        with_mutable_fields(*this, [&](auto& f) { field_insert(f, name, value); });
    }

    void
    headers::erase(field name)
    {
        auto const n = httplib::detail::field_name(name);
        with_mutable_fields(*this, [&](auto& f) { field_erase(f, n); });
    }

    void
    headers::erase(std::string_view name)
    {
        with_mutable_fields(*this, [&](auto& f) { field_erase(f, name); });
    }

    bool
    headers::has(field name) const
    {
        auto const n = httplib::detail::field_name(name);
        return with_const_fields(*this, [&](auto const& f) -> bool { return field_has(f, n); });
    }

    bool
    headers::has(std::string_view name) const
    {
        return with_const_fields(*this, [&](auto const& f) -> bool { return field_has(f, name); });
    }

    std::size_t
    headers::count(field name) const
    {
        auto const n = httplib::detail::field_name(name);
        return with_const_fields(*this, [&](auto const& f) -> std::size_t { return field_count(f, n); });
    }

    std::size_t
    headers::count(std::string_view name) const
    {
        return with_const_fields(*this, [&](auto const& f) -> std::size_t { return field_count(f, name); });
    }

    std::vector<std::string_view>
    headers::values(field name) const
    {
        auto const n = httplib::detail::field_name(name);
        return with_const_fields(*this,
                                 [&](auto const& f) -> std::vector<std::string_view> { return field_values(f, n); });
    }

    std::vector<std::string_view>
    headers::values(std::string_view name) const
    {
        return with_const_fields(*this,
                                 [&](auto const& f) -> std::vector<std::string_view> { return field_values(f, name); });
    }

    // 定义在 .cpp 的协程：帧在此实例化，公共头里就看不到任何 Boost 类型。帧只存引用
    // 与指针，故借用调用方的字段集合。产出 header const&，那一个 header 沿链复用。
    std::generator<header const&>
    headers::fields() const
    {
        header h;

        if (headers::impl::is_beast(*this))
        {
            auto const& f = headers::impl::beast_fields_of(*this);
            for (auto it = f.begin(), last = f.end(); it != last; ++it)
            {
                h.rebind(std::addressof(*it), true);
                co_yield h;
            }
            co_return;
        }

        auto const& f = get_fields(*this);
        for (auto it = f.begin(), last = f.end(); it != last; ++it)
        {
            h.rebind(std::addressof(*it), false);
            co_yield h;
        }
    }

    std::size_t
    headers::size() const
    {
        return with_const_fields(*this, [](auto const& f) -> std::size_t { return field_size(f); });
    }

    bool
    headers::empty() const
    {
        return size() == 0;
    }

    void
    headers::merge(headers const& other)
    {
        with_mutable_fields(*this,
                            [&](auto& dst)
                            {
                                if (headers::impl::is_beast(other))
                                {
                                    merge_from(dst, headers::impl::beast_fields_of(other));
                                    return;
                                }
                                merge_from(dst, get_fields(other));
                            });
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
