#include "httplib/db/runtime/session.hpp"
#include "httplib/db/runtime/statement.hpp"
#include "db/dialect/param_args.hpp"
#include "db/sql/fragment_impl.hpp"
#include "db/sql/render.hpp"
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
        std::vector<param_arg> presets;                ///< stmt(fragment) 的预置参数，reset() 保留
        std::vector<param_arg> defaults;               ///< bind() 追加的默认参数，reset() 清空
        std::vector<identifier_arg> identifiers;    ///< stmt(fragment) 的标识符绑定，reset() 保留
        std::vector<identifier_arg> ident_defaults; ///< bind_ident*() 追加的标识符默认值，reset() 清空
    };

    prepared_statement::prepared_statement(session& sess, std::string sql) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        impl_->original_sql = std::move(sql);
    }

    prepared_statement::prepared_statement(session& sess, fragment const& q) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        impl_->original_sql = std::string(q.text());
        impl_->presets.assign(q.binds().begin(), q.binds().end());
        impl_->identifiers.assign(q.identifiers().begin(), q.identifiers().end());
    }

    prepared_statement::prepared_statement(session& sess, fragment&& q) : impl_(std::make_unique<impl>())
    {
        impl_->owner = &sess;
        if (!q.empty())
        {
            auto& source = get_impl(q);
            impl_->original_sql = std::move(source->text);
            impl_->presets = std::move(source->binds);
            impl_->identifiers = std::move(source->idents);
            source.reset();
        }
    }

    prepared_statement::prepared_statement(prepared_statement&&) noexcept = default;
    prepared_statement& prepared_statement::operator=(prepared_statement&&) noexcept = default;
    prepared_statement::~prepared_statement() = default;

    prepared_statement&
    prepared_statement::bind_param(param v)
    {
        // 预置层不在 collect 的目标容器里，仍需前置检查以保留绑定期报错。
        if (detail::has_named(impl_->presets))
        {
            detail::throw_mixed_parameters();
        }
        detail::collect(impl_->defaults, param_arg(std::move(v)));
        return *this;
    }

    prepared_statement&
    prepared_statement::bind_param(std::string_view name, param v)
    {
        if (detail::has_positional(impl_->presets))
        {
            detail::throw_mixed_parameters();
        }
        detail::collect(impl_->defaults, param_arg(name, std::move(v)));
        return *this;
    }

    prepared_statement&
    prepared_statement::bind_ident_impl(std::string_view name, identifier_parts parts)
    {
        bool const named = !name.empty();
        if (named ? (detail::has_positional_ident(impl_->identifiers)
                     || detail::has_positional_ident(impl_->ident_defaults))
                  : (detail::has_named_ident(impl_->identifiers) || detail::has_named_ident(impl_->ident_defaults)))
        {
            detail::throw_mixed_parameters();
        }
        // 与 bind(name, v) 一致：命名同名覆盖，不留重复项。
        detail::collect(impl_->ident_defaults, identifier_arg(name, std::move(parts)));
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
    prepared_statement::execute_with(std::vector<param_arg> extra,
                                     std::vector<identifier_arg> extra_idents,
                                     retry_policy policy)
    {
        // 每次执行临时合并：预置 → 默认 → 本次。命名参数同名时替换原值，不留下重复项；
        // execute 不改变任何一层，因此默认参数可复用、本次参数不累积。
        std::vector<param_arg> param_args;
        param_args.reserve(impl_->presets.size() + impl_->defaults.size() + extra.size());
        detail::collect(param_args, impl_->presets);
        detail::collect(param_args, impl_->defaults);
        detail::collect(param_args, extra);

        // 标识符同样三层合并：命名同名替换原值，位置式按顺序追加。
        std::vector<identifier_arg> idents;
        idents.reserve(impl_->identifiers.size() + impl_->ident_defaults.size() + extra_idents.size());
        detail::collect(idents, impl_->identifiers);
        detail::collect(idents, impl_->ident_defaults);
        detail::collect(idents, extra_idents);

        co_return co_await impl_->owner->execute_query(impl_->original_sql,
                                                       std::move(param_args),
                                                       true,
                                                       idents,
                                                       std::move(policy));
    }

} // namespace httplib::db
