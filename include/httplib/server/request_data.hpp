#pragma once
#include <any>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace httplib::server
{

    /**
     * \brief 请求级类型化数据槽。
     * \details
     * 键由「编译期类型哈希 + tag」组成，不再使用 `typeid(type).name()` 拼字符串。
     * 存取两侧都用 `decay_t<T>`，因此引用 / cv 限定不会造成 miss。
     *
     * \par 线程模型
     * 只在处理该请求的连接所属核执行器上访问，内部不加锁。跨线程使用必须自行
     * `post` / `dispatch` 回该执行器；不要用外部锁绕过这个约定。
     */
    class request_data
    {
      public:
        template <typename T>
        void
        store(T&& val)
        {
            store<T>("", std::forward<T>(val));
        }

        template <typename T>
        void
        store(std::string_view tag, T&& val)
        {
            map_.insert_or_assign(make_key<T>(tag), std::any(std::forward<T>(val)));
        }

        /// \brief 取值；键不存在时返回空 optional，不抛异常。
        ///
        /// 返回 `decay_t<T>`：键里存的就是去修饰后的类型，因此请求 `const int` /
        /// `int&` 也能命中同一个键，返回的仍是那个值类型副本。取值一律拷贝，不会
        /// 把存储里的值搬走。
        template <typename T>
        std::optional<std::decay_t<T>>
        fetch() const
        {
            return fetch<T>("");
        }

        template <typename T>
        std::optional<std::decay_t<T>>
        fetch(std::string_view tag) const
        {
            auto it = map_.find(key_view { type_hash<std::decay_t<T>>(), tag });
            if (it == map_.end())
            {
                return std::nullopt;
            }
            // 键由 decay_t<T> 的编译期哈希构成，命中即说明 any 里正是该类型。
            return std::any_cast<std::decay_t<T>>(it->second);
        }

        /// \brief 判断该类型 / tag 是否已存入；不取值，因此不会拷贝。
        template <typename T>
        bool
        has() const
        {
            return has<T>("");
        }

        template <typename T>
        bool
        has(std::string_view tag) const
        {
            return map_.find(key_view { type_hash<std::decay_t<T>>(), tag }) != map_.end();
        }

        template <typename T>
        void
        erase()
        {
            erase<T>("");
        }

        template <typename T>
        void
        erase(std::string_view tag)
        {
            auto it = map_.find(key_view { type_hash<std::decay_t<T>>(), tag });
            if (it != map_.end())
            {
                map_.erase(it);
            }
        }

        /// 清空本请求存放的数据，但保留桶容量供连接级复用。
        void
        clear() noexcept
        {
            map_.clear();
        }

      private:
        static consteval std::uint64_t
        fnv1a(std::string_view s) noexcept
        {
            std::uint64_t h = 14695981039346656037ull;
            for (char c : s)
            {
                h ^= static_cast<unsigned char>(c);
                h *= 1099511628211ull;
            }
            return h;
        }

        template <typename T>
        static consteval std::uint64_t
        type_hash() noexcept
        {
#if defined(_MSC_VER)
            constexpr std::string_view signature = __FUNCSIG__;
#elif defined(__clang__) || defined(__GNUC__)
            constexpr std::string_view signature = __PRETTY_FUNCTION__;
#else
            constexpr std::string_view signature = __func__;
#endif
            return fnv1a(signature);
        }

        struct key_view
        {
            std::uint64_t type;
            std::string_view tag;
        };

        struct key
        {
            std::uint64_t type;
            std::string tag;

            key(std::uint64_t t, std::string_view tg) : type(t), tag(tg) {}
        };

        struct key_hash
        {
            using is_transparent = void;

            std::size_t
            operator()(key_view k) const noexcept
            {
                auto const a = static_cast<std::size_t>(k.type);
                auto const b = std::hash<std::string_view> {}(k.tag);
                auto const magic = static_cast<std::size_t>(0x9e3779b9U);
                return a ^ (b + magic + (a << 6) + (a >> 2));
            }

            std::size_t
            operator()(key const& k) const noexcept
            {
                return (*this)(key_view { k.type, k.tag });
            }
        };

        struct key_equal
        {
            using is_transparent = void;

            bool
            operator()(key const& a, key const& b) const noexcept
            {
                return a.type == b.type && a.tag == b.tag;
            }

            bool
            operator()(key const& a, key_view b) const noexcept
            {
                return a.type == b.type && a.tag == b.tag;
            }

            bool
            operator()(key_view a, key const& b) const noexcept
            {
                return a.type == b.type && a.tag == b.tag;
            }
        };

        template <typename T>
        static key
        make_key(std::string_view tag)
        {
            return key { type_hash<std::decay_t<T>>(), tag };
        }

        std::unordered_map<key, std::any, key_hash, key_equal> map_;
    };

} // namespace httplib::server
