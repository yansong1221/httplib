#include "httplib/db/prepared_statement.hpp"
#include "bind_utils.hpp"
#include "httplib/db/session.hpp"
#include "render.hpp"
#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace httplib::db
{

    struct prepared_statement::impl
    {
        session* owner = nullptr;
        std::string original_sql;                           ///< 原始 `:name` SQL（日志与渲染用）
        std::vector<detail::binder> presets;                ///< stmt(sql_fragment) 的预置参数，reset() 保留
        std::vector<detail::binder> defaults;               ///< bind() 追加的默认参数，reset() 清空
        std::vector<detail::identifier_arg> identifiers;    ///< stmt(sql_fragment) 的标识符绑定，reset() 保留
        std::vector<detail::identifier_arg> ident_defaults; ///< bind_ident*() 追加的标识符默认值，reset() 清空
    };

    prepared_statement::prepared_statement(session& sess, std::string sql) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        impl_->original_sql = std::move(sql);
    }

    prepared_statement::prepared_statement(session& sess, sql_fragment const& q) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        impl_->original_sql = std::string(q.text());
        impl_->presets.assign(q.binds().begin(), q.binds().end());
        impl_->identifiers.assign(q.idents_.begin(), q.idents_.end());
    }

    prepared_statement::prepared_statement(session& sess, sql_fragment&& q) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        impl_->original_sql = std::move(q.text_);
        impl_->presets = std::move(q.binds_);
        impl_->identifiers = std::move(q.idents_);
    }

    prepared_statement::prepared_statement(prepared_statement&&) noexcept = default;
    prepared_statement& prepared_statement::operator=(prepared_statement&&) noexcept = default;
    prepared_statement::~prepared_statement() = default;

    prepared_statement&
    prepared_statement::bind_param(detail::param v)
    {
        if (detail::has_named(impl_->presets) || detail::has_named(impl_->defaults))
        {
            detail::throw_mixed_parameters();
        }
        impl_->defaults.push_back({ {}, std::move(v) });
        return *this;
    }

    prepared_statement&
    prepared_statement::bind_param(std::string_view name, detail::param v)
    {
        if (detail::has_positional(impl_->presets) || detail::has_positional(impl_->defaults))
        {
            detail::throw_mixed_parameters();
        }
        auto it = std::find_if(impl_->defaults.begin(),
                               impl_->defaults.end(),
                               [&](detail::binder const& b) { return b.name == name; });
        if (it != impl_->defaults.end())
        {
            it->value = std::move(v);
        }
        else
        {
            impl_->defaults.push_back({ std::string(name), std::move(v) });
        }
        return *this;
    }

    prepared_statement&
    prepared_statement::bind_ident_impl(std::string_view name, std::initializer_list<std::string_view> parts)
    {
        bool const named = !name.empty();
        if (named ? (detail::has_positional_ident(impl_->identifiers)
                     || detail::has_positional_ident(impl_->ident_defaults))
                  : (detail::has_named_ident(impl_->identifiers) || detail::has_named_ident(impl_->ident_defaults)))
        {
            detail::throw_mixed_parameters();
        }
        // 与 bind(name, v) 一致：命名同名覆盖，不留重复项。
        detail::collect_identifier(impl_->ident_defaults, detail::make_identifier_arg(name, parts));
        return *this;
    }

    void
    prepared_statement::reset()
    {
        impl_->defaults.clear();
        impl_->ident_defaults.clear();
    }

    net::awaitable<result>
    prepared_statement::execute()
    {
        co_return co_await execute_with({}, {}, {});
    }

    net::awaitable<result>
    prepared_statement::execute_with(std::vector<detail::binder> extra,
                                     std::vector<detail::identifier_arg> extra_idents,
                                     retry_policy policy)
    {
        // 每次执行临时合并：预置 → 默认 → 本次。命名参数同名时替换原值，不留下重复项；
        // execute 不改变任何一层，因此默认参数可复用、本次参数不累积。
        std::vector<detail::binder> binders;
        binders.reserve(impl_->presets.size() + impl_->defaults.size() + extra.size());
        detail::collect_binder(binders, impl_->presets);
        detail::collect_binder(binders, impl_->defaults);
        detail::collect_binder(binders, extra);
        detail::ensure_not_mixed(binders);

        // 标识符同样三层合并：命名同名替换原值，位置式按顺序追加。
        std::vector<detail::identifier_arg> idents;
        idents.reserve(impl_->identifiers.size() + impl_->ident_defaults.size() + extra_idents.size());
        detail::collect_identifier(idents, impl_->identifiers);
        detail::collect_identifier(idents, impl_->ident_defaults);
        detail::collect_identifier(idents, extra_idents);

        co_return co_await impl_->owner->execute_query(impl_->original_sql,
                                                       std::move(binders),
                                                       true,
                                                       idents,
                                                       std::move(policy));
    }

} // namespace httplib::db
