#pragma once

#include "httplib/db/error.hpp"
#include "httplib/db/value/result.hpp"
#include <boost/json/value.hpp>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::db
{

    /**
     * \brief 提取声明（into）：一次性、无状态的输出绑定。
     * \details
     * `into(...)` 返回一个提取器，作为参数传给 \ref session::query 或 \ref prepared_statement::execute，
     * 执行成功后把结果写到用户变量；执行完即弃、不持久。
     * \n
     * 支持三种列寻址：下标 `into(v, 0)`、列名 `into(v, "name")`、位置 `into(v)`（按声明顺序对应第 N 列，
     * SOCI 风格）。
     * \n
     * 目标变量支持三种形态：`std::optional<T>`（NULL → nullopt）、`std::vector<T>`（全部行；含 NULL 抛异常）、
     * 裸标量 `T`（仅第一行；NULL 抛异常）。
     * \n
     * 另有一组成员映射形式：`std::vector<DTO>` 配 \ref columns 映射表可整批读成 DTO，
     * 单行则用 \ref row::to；这条路径遇到 NULL 不抛异常。
     * \n
     * 多个提取器同时使用时，先统一解析各目标列，再一次性遍历结果集，避免每个提取器各自遍历一遍。
     * \warning 提取器持有目标变量的引用，须保证目标变量在 `query`/`execute` 返回前有效。
     */

    namespace detail
    {
        template <typename T>
        inline constexpr bool is_vector_into_type_v
            = std::is_same_v<T, int64_t> || std::is_same_v<T, uint64_t> || std::is_same_v<T, int>
              || std::is_same_v<T, unsigned> || std::is_same_v<T, short> || std::is_same_v<T, unsigned short>
              || std::is_same_v<T, double> || std::is_same_v<T, float> || std::is_same_v<T, bool>
              || std::is_same_v<T, std::string> || std::is_same_v<T, text> || std::is_same_v<T, blob>
              || std::is_same_v<T, date> || std::is_same_v<T, datetime> || std::is_same_v<T, time>
              || std::is_same_v<T, timestamp> || std::is_same_v<T, boost::json::value>;

        template <typename T>
        inline constexpr bool is_optional_into_type_v
            = is_vector_into_type_v<T> || std::is_same_v<T, std::span<std::byte const>>
              || std::is_same_v<T, std::string_view>;

        template <typename T>
        inline constexpr bool is_scalar_into_type_v = is_optional_into_type_v<T>;

        /**
         * \brief 列寻址方式：下标 / 列名 / 按声明顺序（位置式）。
         * \details 三种写法只在 resolve 阶段有区别，之后统一按列号取值。
         *          列名必须在这里解析一次——extractor::apply 只拿到行，逐行查名会退化成
         *          每行一次字符串查找。
         */
        struct column_ref
        {
            enum class kind
            {
                index,     ///< 显式列号
                named,     ///< 列名，resolve 时解析成列号
                sequential ///< 按提取器声明顺序取下一列
            };

            kind how = kind::sequential;
            std::size_t index = 0;
            /// 列名（named 时使用）；按值持有，避免调用方临时量在 execute 前析构。
            std::string name;

            column_ref() = default;

            /// 整数按列号、字符串按列名；两者只差一个参数位置，故用同一个转换构造收口。
            template <typename A>
                requires std::integral<std::decay_t<A>> || std::constructible_from<std::string_view, A&&>
            column_ref(A&& a)
            {
                if constexpr (std::integral<std::decay_t<A>>)
                {
                    how = kind::index;
                    index = static_cast<std::size_t>(a);
                }
                else
                {
                    how = kind::named;
                    name = std::string(std::string_view(std::forward<A>(a)));
                }
            }
        };

        /// 把寻址方式解析成具体列号；列名不存在时由 result::column_index 抛 column_not_found。
        inline std::size_t
        resolve_column(column_ref const& ref, result const& res, std::size_t& next_col)
        {
            switch (ref.how)
            {
                case column_ref::kind::index:
                    return ref.index;
                case column_ref::kind::named:
                    return res.column_index(ref.name);
                case column_ref::kind::sequential:
                    return next_col++;
            }
            return next_col++;
        }

        /**
         * \brief 提取器：先解析目标列，再按行填充。
         * \details 多提取器场景下由 apply_extractors 先统一 resolve 所有列，再一次性遍历结果集，
         * 每个提取器只处理当前行的目标列。
         */
        struct extractor
        {
            /// 解析目标列：index/named 忽略 next_col，sequential 取下一个。
            std::function<std::size_t(result const&, std::size_t& next_col)> resolve_col;
            size_t col = 0; ///< 解析出的列号，供 apply 使用。
            std::function<void(row const&, size_t col, size_t row_count)> apply;
            std::function<void()> on_empty; ///< 结果集为空时回调（如 vector 提取清空已有数据）。
        };

        template <typename E>
        void
        resolve_one(result const& res, size_t& next_col, E&& e)
        {
            if constexpr (std::is_same_v<std::decay_t<E>, extractor>)
            {
                e.col = e.resolve_col(res, next_col);
            }
        }

        template <typename E>
        void
        apply_one(row const& r, size_t row_count, E&& e)
        {
            if constexpr (std::is_same_v<std::decay_t<E>, extractor>)
            {
                e.apply(r, e.col, row_count);
            }
        }

        template <typename E>
        void
        on_empty_one(E&& e)
        {
            if constexpr (std::is_same_v<std::decay_t<E>, extractor>)
            {
                if (e.on_empty)
                {
                    e.on_empty();
                }
            }
        }

        template <typename... Ex>
        void
        apply_extractors(result const& res, Ex&&... ex)
        {
            size_t const n = res.row_count();
            size_t next_col = 0;
            (static_cast<void>(resolve_one(res, next_col, std::forward<Ex>(ex))), ...);
            if (n == 0)
            {
                // 空结果：仍要让 vector 提取器清空已有数据，避免残留上一批结果。
                (static_cast<void>(on_empty_one(std::forward<Ex>(ex))), ...);
                return;
            }
            for (size_t i = 0; i < n; ++i)
            {
                row r = res[i];
                (static_cast<void>(apply_one(r, n, std::forward<Ex>(ex))), ...);
            }
        }
    } // namespace detail

    /// 把第一行指定列提取到 optional（NULL → nullopt）；列由 \ref detail::column_ref 指定。
    template <typename T>
    detail::extractor
    into(std::optional<T>& v, detail::column_ref ref = {})
    {
        static_assert(detail::is_optional_into_type_v<T>, "db: unsupported type for into(std::optional)");
        return { [ref](result const& res, size_t& next_col) { return detail::resolve_column(ref, res, next_col); },
                 0,
                 [&v, first = true](row const& r, size_t c, size_t) mutable
                 {
                     if (first)
                     {
                         v = r.get<T>(c);
                         first = false;
                     }
                 } };
    }

    /// 把所有行指定列提取到 vector（先 clear；含 NULL 抛异常）；列由 \ref detail::column_ref 指定。
    template <typename T>
    detail::extractor
    into(std::vector<T>& v, detail::column_ref ref = {})
    {
        static_assert(detail::is_vector_into_type_v<T>, "db: unsupported type for into(std::vector)");
        return { [ref](result const& res, size_t& next_col) { return detail::resolve_column(ref, res, next_col); },
                 0,
                 [&v, first = true](row const& r, size_t c, size_t row_count) mutable
                 {
                     if (first)
                     {
                         v.clear();
                         v.reserve(row_count);
                         first = false;
                     }
                     auto val = r.get<T>(c);
                     if (!val)
                     {
                         throw db_exception(make_error_code(error::null_value),
                                            "db: NULL value when extracting into vector");
                     }
                     v.push_back(std::move(*val));
                 },
                 [&v] { v.clear(); } };
    }

    /// 把第一行指定列提取到裸标量（NULL 抛异常）；列由 \ref detail::column_ref 指定。
    template <typename T>
    detail::extractor
    into(T& v, detail::column_ref ref = {})
    {
        static_assert(detail::is_scalar_into_type_v<T>, "db: unsupported type for into(scalar)");
        return { [ref](result const& res, size_t& next_col) { return detail::resolve_column(ref, res, next_col); },
                 0,
                 [&v, first = true](row const& r, size_t c, size_t) mutable
                 {
                     if (first)
                     {
                         auto val = r.get<T>(c);
                         if (!val)
                         {
                             throw db_exception(make_error_code(error::null_value),
                                                "db: NULL value when extracting into scalar");
                         }
                         v = std::move(*val);
                         first = false;
                     }
                 } };
    }

    /**
     * \brief 把所有行按成员映射读成 DTO 追加到 vector（先 clear）。
     * \details \c cols 由 \ref columns 组合 \ref column 得到；每行的 NULL 语义与 \ref row::to 一致
     *          （optional 成员 → nullopt，普通成员 → 保留默认值），遇到 NULL 不抛异常。
     *          列名在 resolve 阶段统一解析，拼错的列名在空结果上也能报出 \ref error::column_not_found。
     */
    template <typename T, typename... Cols>
    detail::extractor
    into(std::vector<T>& v, std::tuple<Cols...> const& cols)
    {
        static_assert(sizeof...(Cols) > 0, "db: into requires at least one column mapping");
        return { [cols](result const& res, size_t&)
                 {
                     std::apply([&res](auto const&... c) { (static_cast<void>(res.column_index(c.name)), ...); }, cols);
                     return size_t { 0 };
                 },
                 0,
                 [&v, cols, first = true](row const& r, size_t, size_t row_count) mutable
                 {
                     if (first)
                     {
                         v.clear();
                         v.reserve(row_count);
                         first = false;
                     }
                     v.push_back(detail::read_object<T>(r, cols));
                 },
                 [&v] { v.clear(); } };
    }

} // namespace httplib::db
