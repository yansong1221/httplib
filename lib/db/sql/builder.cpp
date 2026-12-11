#include "httplib/db/sql/builder.hpp"
#include <algorithm>
#include <iterator>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace httplib::db
{

    namespace
    {
        std::string_view
        join_type_text(join_type type)
        {
            switch (type)
            {
                case join_type::inner:
                    return " INNER JOIN ";
                case join_type::left:
                    return " LEFT JOIN ";
                case join_type::right:
                    return " RIGHT JOIN ";
                case join_type::cross:
                    return " CROSS JOIN ";
            }
            throw std::invalid_argument("db: unknown join type");
        }

        table_source
        make_table_source(identifier_parts table, std::string_view alias)
        {
            table_source src;
            src.name = std::move(table);
            src.alias.assign(alias.begin(), alias.end());
            return src;
        }

        table_source
        make_derived_source(statement query, std::string_view alias)
        {
            if (alias.empty())
            {
                throw std::invalid_argument("db: a derived table requires an alias");
            }
            table_source src;
            src.query = std::make_shared<statement const>(std::move(query));
            src.alias.assign(alias.begin(), alias.end());
            return src;
        }

        /// 生成单个引用标识符片段（`{col}`）。
        fragment
        make_column(identifier_parts column)
        {
            fragment f;
            auto const id = sql::unique_ident();
            f.bind_ident(id.name, std::move(column));
            f += id.text;
            return f;
        }

        /// 把一组标识符追加为 `RETURNING` 列片段。
        std::vector<fragment>
        make_columns(std::span<identifier_parts const> columns)
        {
            std::vector<fragment> out;
            out.reserve(columns.size());
            for (auto const& column : columns)
            {
                out.push_back(make_column(column));
            }
            return out;
        }

        /// LIMIT / OFFSET 不接受负数；越界在这里就报错，不必等到执行。
        void
        validate_non_negative(std::int64_t value, char const* what)
        {
            if (value < 0)
            {
                throw std::invalid_argument(std::string("db: ") + what + " must not be negative");
            }
        }

        /// 把子查询条件追加进 builder 的 where_subqueries。
        subquery_condition
        make_subquery_condition(subquery_kind kind, bool negate, identifier_parts column, statement query)
        {
            subquery_condition cond;
            cond.kind = kind;
            cond.negate = negate;
            cond.column = std::move(column);
            cond.query = std::make_shared<statement const>(std::move(query));
            return cond;
        }
    } // namespace

    // ---- select_builder ----

    select_builder&
    select_builder::distinct(bool on)
    {
        distinct_ = on;
        return *this;
    }

    select_builder&
    select_builder::column(identifier_parts col, std::string_view alias)
    {
        columns_.push_back(select_item { sql::col(std::move(col)), std::string(alias) });
        return *this;
    }

    select_builder&
    select_builder::column(sql::expr e, std::string_view alias)
    {
        columns_.push_back(select_item { std::move(e), std::string(alias) });
        return *this;
    }

    select_builder&
    select_builder::from(identifier_parts table, std::string_view alias)
    {
        from_ = make_table_source(std::move(table), alias);
        return *this;
    }

    select_builder&
    select_builder::from(statement query, std::string_view alias)
    {
        from_ = make_derived_source(std::move(query), alias);
        return *this;
    }

    select_builder&
    select_builder::join(join_type type, identifier_parts table, std::string_view alias, fragment on)
    {
        return join(type, std::move(table), alias, sql::wrap(std::move(on)));
    }

    select_builder&
    select_builder::join(join_type type, identifier_parts table, std::string_view alias, sql::expr on)
    {
        join_parts j;
        j.type = type;
        j.source = make_table_source(std::move(table), alias);
        j.on = std::move(on);
        joins_.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join(join_type type, statement query, std::string_view alias, fragment on)
    {
        return join(type, std::move(query), alias, sql::wrap(std::move(on)));
    }

    select_builder&
    select_builder::join(join_type type, statement query, std::string_view alias, sql::expr on)
    {
        join_parts j;
        j.type = type;
        j.source = make_derived_source(std::move(query), alias);
        j.on = std::move(on);
        joins_.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join_using(join_type type,
                               identifier_parts table,
                               std::string_view alias,
                               std::initializer_list<identifier_parts> columns)
    {
        join_parts j;
        j.type = type;
        j.source = make_table_source(std::move(table), alias);
        j.using_columns.assign(columns.begin(), columns.end());
        joins_.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::join_using(join_type type,
                               statement query,
                               std::string_view alias,
                               std::initializer_list<identifier_parts> columns)
    {
        join_parts j;
        j.type = type;
        j.source = make_derived_source(std::move(query), alias);
        j.using_columns.assign(columns.begin(), columns.end());
        joins_.push_back(std::move(j));
        return *this;
    }

    select_builder&
    select_builder::where(fragment cond)
    {
        if (!cond.empty())
        {
            where_.push_back(sql::wrap(std::move(cond)));
        }
        return *this;
    }

    select_builder&
    select_builder::where(sql::expr cond)
    {
        if (!cond.empty())
        {
            where_.push_back(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::where_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::where_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::group_by(identifier_parts col)
    {
        group_by_.push_back(sql::col(std::move(col)));
        return *this;
    }

    select_builder&
    select_builder::group_by(sql::expr e)
    {
        group_by_.push_back(std::move(e));
        return *this;
    }

    select_builder&
    select_builder::having(fragment cond)
    {
        if (!cond.empty())
        {
            having_.push_back(sql::wrap(std::move(cond)));
        }
        return *this;
    }

    select_builder&
    select_builder::having(sql::expr cond)
    {
        if (!cond.empty())
        {
            having_.push_back(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::having_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            having(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::having_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            having(std::move(cond));
        }
        return *this;
    }

    select_builder&
    select_builder::order_by(sql::order_keys keys)
    {
        for (auto const& key : keys)
        {
            order_.push_back(order_item { sql::col(key.parts), key.desc });
        }
        return *this;
    }

    select_builder&
    select_builder::order_by(identifier_parts col, bool desc)
    {
        order_.push_back(order_item { sql::col(std::move(col)), desc });
        return *this;
    }

    select_builder&
    select_builder::order_by(sql::expr e, bool desc)
    {
        order_.push_back(order_item { std::move(e), desc });
        return *this;
    }

    select_builder&
    select_builder::limit(std::int64_t count)
    {
        validate_non_negative(count, "limit");
        limit_ = count;
        return *this;
    }

    select_builder&
    select_builder::offset(std::int64_t count)
    {
        validate_non_negative(count, "offset");
        offset_ = count;
        return *this;
    }

    select_builder&
    select_builder::where_exists(statement query)
    {
        subquery_condition cond;
        cond.kind = subquery_kind::exists;
        cond.negate = false;
        cond.query = std::make_shared<statement const>(std::move(query));
        where_subqueries_.push_back(std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::where_not_exists(statement query)
    {
        subquery_condition cond;
        cond.kind = subquery_kind::exists;
        cond.negate = true;
        cond.query = std::make_shared<statement const>(std::move(query));
        where_subqueries_.push_back(std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::where_in(identifier_parts column, statement query)
    {
        subquery_condition cond;
        cond.kind = subquery_kind::in;
        cond.negate = false;
        cond.column = std::move(column);
        cond.query = std::make_shared<statement const>(std::move(query));
        where_subqueries_.push_back(std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::where_not_in(identifier_parts column, statement query)
    {
        subquery_condition cond;
        cond.kind = subquery_kind::in;
        cond.negate = true;
        cond.column = std::move(column);
        cond.query = std::make_shared<statement const>(std::move(query));
        where_subqueries_.push_back(std::move(cond));
        return *this;
    }

    select_builder&
    select_builder::for_update(bool nowait, bool skip_locked)
    {
        lock_ = lock_parts { lock_mode::update, nowait, skip_locked };
        return *this;
    }

    select_builder&
    select_builder::for_share(bool nowait, bool skip_locked)
    {
        lock_ = lock_parts { lock_mode::share, nowait, skip_locked };
        return *this;
    }

    select_builder&
    select_builder::with(cte_parts cte)
    {
        if (!with_)
        {
            with_.emplace();
        }
        with_->ctes.push_back(std::move(cte));
        return *this;
    }

    select_builder&
    select_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            with(cte);
        }
        return *this;
    }

    select_builder&
    select_builder::with_recursive(cte_parts cte)
    {
        with(std::move(cte));
        with_->recursive = true;
        return *this;
    }

    statement
    select_builder::build() const
    {
        if (columns_.empty())
        {
            throw std::invalid_argument("db: select requires at least one column");
        }
        if (!from_)
        {
            throw std::invalid_argument("db: select requires a FROM table");
        }

        select_parts p;
        p.distinct = distinct_;
        p.columns = columns_;
        p.from = from_;
        p.joins = joins_;
        p.where = where_;
        p.where_subqueries = where_subqueries_;
        p.group_by = group_by_;
        p.having = having_;
        p.order = order_;
        p.limit = limit_;
        p.offset = offset_;
        p.lock = lock_;

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    // ---- insert_builder ----

    insert_builder::insert_builder(identifier_parts table)
        : table_(make_table_source(std::move(table), {}))
    {
    }

    insert_builder&
    insert_builder::columns(std::span<identifier_parts const> cols)
    {
        columns_.assign(cols.begin(), cols.end());
        return *this;
    }

    insert_builder&
    insert_builder::columns(std::initializer_list<identifier_parts> cols)
    {
        return columns(std::span<identifier_parts const>(cols.begin(), cols.size()));
    }

    insert_builder&
    insert_builder::values(fragment values)
    {
        raw_values_.push_back(std::move(values));
        return *this;
    }

    insert_builder&
    insert_builder::values(insert_values v)
    {
        structured_values_ = std::move(v);
        return *this;
    }

    insert_builder&
    insert_builder::from_select(statement query)
    {
        select_source_ = std::make_shared<statement const>(std::move(query));
        return *this;
    }

    insert_builder&
    insert_builder::tail(fragment extra)
    {
        tail_.push_back(std::move(extra));
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(upsert_parts intent)
    {
        upsert_ = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_update(std::span<identifier_parts const> columns)
    {
        upsert_parts intent;
        intent.update.assign(columns.begin(), columns.end());
        return on_conflict_update(std::move(intent));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::initializer_list<identifier_parts> columns)
    {
        return on_conflict_update(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::span<identifier_parts const> target,
                                       std::span<identifier_parts const> update)
    {
        upsert_parts intent;
        intent.target.assign(target.begin(), target.end());
        intent.update.assign(update.begin(), update.end());
        return on_conflict_update(std::move(intent));
    }

    insert_builder&
    insert_builder::on_conflict_update(std::initializer_list<identifier_parts> target,
                                       std::initializer_list<identifier_parts> update)
    {
        return on_conflict_update(std::span<identifier_parts const>(target.begin(), target.size()),
                                  std::span<identifier_parts const>(update.begin(), update.size()));
    }

    insert_builder&
    insert_builder::on_conflict_set(std::initializer_list<sql::expr> updates)
    {
        if (!upsert_)
        {
            upsert_.emplace();
        }
        upsert_->action = upsert_action::update;
        upsert_->updates.assign(updates.begin(), updates.end());
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing()
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        upsert_ = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing(std::span<identifier_parts const> target)
    {
        upsert_parts intent;
        intent.action = upsert_action::nothing;
        intent.target.assign(target.begin(), target.end());
        upsert_ = std::move(intent);
        return *this;
    }

    insert_builder&
    insert_builder::on_conflict_do_nothing(std::initializer_list<identifier_parts> target)
    {
        return on_conflict_do_nothing(std::span<identifier_parts const>(target.begin(), target.size()));
    }

    insert_builder&
    insert_builder::returning(std::span<identifier_parts const> columns)
    {
        auto parts = make_columns(columns);
        returning_.insert(returning_.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
        return *this;
    }

    insert_builder&
    insert_builder::returning(std::initializer_list<identifier_parts> columns)
    {
        return returning(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    insert_builder&
    insert_builder::with(cte_parts cte)
    {
        if (!with_)
        {
            with_.emplace();
        }
        with_->ctes.push_back(std::move(cte));
        return *this;
    }

    insert_builder&
    insert_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            with(cte);
        }
        return *this;
    }

    insert_builder&
    insert_builder::with_recursive(cte_parts cte)
    {
        with(std::move(cte));
        with_->recursive = true;
        return *this;
    }

    statement
    insert_builder::build() const
    {
        if (table_.name.empty())
        {
            throw std::invalid_argument("db: insert requires a table");
        }
        bool const has_raw = !raw_values_.empty();
        bool const has_structured = structured_values_ && !structured_values_->rows.empty();
        if (!has_raw && !has_structured && !select_source_)
        {
            throw std::invalid_argument("db: insert requires VALUES or a SELECT source");
        }
        if ((has_raw || has_structured) && select_source_)
        {
            throw std::invalid_argument("db: insert cannot combine VALUES with a SELECT source");
        }

        // 结构化 VALUES 存在时校验 upsert 的更新列确实属于插入列：错配提前报错，
        // 不必等到后端执行。冲突键不校验（可能是生成的/主键隐含列）。
        if (has_structured && upsert_ && upsert_->action == upsert_action::update && upsert_->updates.empty()
            && !columns_.empty())
        {
            for (auto const& col : upsert_->update)
            {
                if (std::find(columns_.begin(), columns_.end(), col) == columns_.end())
                {
                    throw std::invalid_argument("db: upsert update column is not among the inserted columns");
                }
            }
        }

        // 统一赋值表示：列清单只是便捷写法，规范成 `assign(col, incoming(col))`。
        std::optional<upsert_parts> upsert = upsert_;
        if (upsert && upsert->action == upsert_action::update && upsert->updates.empty())
        {
            for (auto const& col : upsert->update)
            {
                upsert->updates.push_back(sql::assign(col, sql::incoming(col)));
            }
        }

        insert_parts p;
        p.table = table_;
        p.columns = columns_;
        p.values = structured_values_;
        p.raw_values = raw_values_;
        p.select_source = select_source_;
        p.tail = tail_;
        p.upsert = std::move(upsert);
        p.returning = returning_;

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    // ---- update_builder ----

    update_builder::update_builder(identifier_parts table, std::string_view alias)
        : table_(make_table_source(std::move(table), alias))
    {
    }

    update_builder&
    update_builder::set(fragment assignment)
    {
        if (!assignment.empty())
        {
            sets_.push_back(sql::wrap(std::move(assignment)));
        }
        return *this;
    }

    update_builder&
    update_builder::set(sql::expr assignment)
    {
        if (!assignment.empty())
        {
            sets_.push_back(std::move(assignment));
        }
        return *this;
    }

    update_builder&
    update_builder::from(identifier_parts table, std::string_view alias)
    {
        from_sources_.push_back(make_table_source(std::move(table), alias));
        return *this;
    }

    update_builder&
    update_builder::from(statement query, std::string_view alias)
    {
        from_sources_.push_back(make_derived_source(std::move(query), alias));
        return *this;
    }

    update_builder&
    update_builder::where(fragment cond)
    {
        if (!cond.empty())
        {
            where_.push_back(sql::wrap(std::move(cond)));
        }
        return *this;
    }

    update_builder&
    update_builder::where(sql::expr cond)
    {
        if (!cond.empty())
        {
            where_.push_back(std::move(cond));
        }
        return *this;
    }

    update_builder&
    update_builder::where_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    update_builder&
    update_builder::where_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    update_builder&
    update_builder::where_exists(statement query)
    {
        where_subqueries_.push_back(make_subquery_condition(subquery_kind::exists, false, {}, std::move(query)));
        return *this;
    }

    update_builder&
    update_builder::where_not_exists(statement query)
    {
        where_subqueries_.push_back(make_subquery_condition(subquery_kind::exists, true, {}, std::move(query)));
        return *this;
    }

    update_builder&
    update_builder::where_in(identifier_parts column, statement query)
    {
        where_subqueries_.push_back(
            make_subquery_condition(subquery_kind::in, false, std::move(column), std::move(query)));
        return *this;
    }

    update_builder&
    update_builder::where_not_in(identifier_parts column, statement query)
    {
        where_subqueries_.push_back(
            make_subquery_condition(subquery_kind::in, true, std::move(column), std::move(query)));
        return *this;
    }

    update_builder&
    update_builder::order_by(sql::order_keys keys)
    {
        for (auto const& key : keys)
        {
            order_.push_back(order_item { sql::col(key.parts), key.desc });
        }
        return *this;
    }

    update_builder&
    update_builder::order_by(identifier_parts col, bool desc)
    {
        order_.push_back(order_item { sql::col(std::move(col)), desc });
        return *this;
    }

    update_builder&
    update_builder::order_by(sql::expr e, bool desc)
    {
        order_.push_back(order_item { std::move(e), desc });
        return *this;
    }

    update_builder&
    update_builder::limit(std::int64_t count)
    {
        validate_non_negative(count, "limit");
        limit_ = count;
        return *this;
    }

    update_builder&
    update_builder::offset(std::int64_t count)
    {
        validate_non_negative(count, "offset");
        offset_ = count;
        return *this;
    }

    update_builder&
    update_builder::returning(std::span<identifier_parts const> columns)
    {
        auto parts = make_columns(columns);
        returning_.insert(returning_.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
        return *this;
    }

    update_builder&
    update_builder::returning(std::initializer_list<identifier_parts> columns)
    {
        return returning(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    update_builder&
    update_builder::with(cte_parts cte)
    {
        if (!with_)
        {
            with_.emplace();
        }
        with_->ctes.push_back(std::move(cte));
        return *this;
    }

    update_builder&
    update_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            with(cte);
        }
        return *this;
    }

    update_builder&
    update_builder::with_recursive(cte_parts cte)
    {
        with(std::move(cte));
        with_->recursive = true;
        return *this;
    }

    statement
    update_builder::build() const
    {
        if (table_.name.empty())
        {
            throw std::invalid_argument("db: update requires a table");
        }
        if (sets_.empty())
        {
            throw std::invalid_argument("db: update requires SET");
        }

        update_parts p;
        p.table = table_;
        p.sets = sets_;
        p.from_sources = from_sources_;
        p.where = where_;
        p.where_subqueries = where_subqueries_;
        p.order = order_;
        p.limit = limit_;
        p.offset = offset_;
        p.returning = returning_;

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    // ---- delete_builder ----

    delete_builder::delete_builder(identifier_parts table, std::string_view alias)
        : table_(make_table_source(std::move(table), alias))
    {
    }

    delete_builder&
    delete_builder::using_(identifier_parts table, std::string_view alias)
    {
        using_sources_.push_back(make_table_source(std::move(table), alias));
        return *this;
    }

    delete_builder&
    delete_builder::using_(statement query, std::string_view alias)
    {
        using_sources_.push_back(make_derived_source(std::move(query), alias));
        return *this;
    }

    delete_builder&
    delete_builder::where(fragment cond)
    {
        if (!cond.empty())
        {
            where_.push_back(sql::wrap(std::move(cond)));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where(sql::expr cond)
    {
        if (!cond.empty())
        {
            where_.push_back(std::move(cond));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where_if(bool enabled, fragment cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where_if(bool enabled, sql::expr cond)
    {
        if (enabled)
        {
            where(std::move(cond));
        }
        return *this;
    }

    delete_builder&
    delete_builder::where_exists(statement query)
    {
        where_subqueries_.push_back(make_subquery_condition(subquery_kind::exists, false, {}, std::move(query)));
        return *this;
    }

    delete_builder&
    delete_builder::where_not_exists(statement query)
    {
        where_subqueries_.push_back(make_subquery_condition(subquery_kind::exists, true, {}, std::move(query)));
        return *this;
    }

    delete_builder&
    delete_builder::where_in(identifier_parts column, statement query)
    {
        where_subqueries_.push_back(
            make_subquery_condition(subquery_kind::in, false, std::move(column), std::move(query)));
        return *this;
    }

    delete_builder&
    delete_builder::where_not_in(identifier_parts column, statement query)
    {
        where_subqueries_.push_back(
            make_subquery_condition(subquery_kind::in, true, std::move(column), std::move(query)));
        return *this;
    }

    delete_builder&
    delete_builder::order_by(sql::order_keys keys)
    {
        for (auto const& key : keys)
        {
            order_.push_back(order_item { sql::col(key.parts), key.desc });
        }
        return *this;
    }

    delete_builder&
    delete_builder::order_by(identifier_parts col, bool desc)
    {
        order_.push_back(order_item { sql::col(std::move(col)), desc });
        return *this;
    }

    delete_builder&
    delete_builder::order_by(sql::expr e, bool desc)
    {
        order_.push_back(order_item { std::move(e), desc });
        return *this;
    }

    delete_builder&
    delete_builder::limit(std::int64_t count)
    {
        validate_non_negative(count, "limit");
        limit_ = count;
        return *this;
    }

    delete_builder&
    delete_builder::offset(std::int64_t count)
    {
        validate_non_negative(count, "offset");
        offset_ = count;
        return *this;
    }

    delete_builder&
    delete_builder::returning(std::span<identifier_parts const> columns)
    {
        auto parts = make_columns(columns);
        returning_.insert(returning_.end(), std::make_move_iterator(parts.begin()), std::make_move_iterator(parts.end()));
        return *this;
    }

    delete_builder&
    delete_builder::returning(std::initializer_list<identifier_parts> columns)
    {
        return returning(std::span<identifier_parts const>(columns.begin(), columns.size()));
    }

    delete_builder&
    delete_builder::with(cte_parts cte)
    {
        if (!with_)
        {
            with_.emplace();
        }
        with_->ctes.push_back(std::move(cte));
        return *this;
    }

    delete_builder&
    delete_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            with(cte);
        }
        return *this;
    }

    delete_builder&
    delete_builder::with_recursive(cte_parts cte)
    {
        with(std::move(cte));
        with_->recursive = true;
        return *this;
    }

    statement
    delete_builder::build() const
    {
        if (table_.name.empty())
        {
            throw std::invalid_argument("db: delete requires a table");
        }

        delete_parts p;
        p.table = table_;
        p.using_sources = using_sources_;
        p.where = where_;
        p.where_subqueries = where_subqueries_;
        p.order = order_;
        p.limit = limit_;
        p.offset = offset_;
        p.returning = returning_;

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    // ---- compound_builder ----

    compound_builder::compound_builder(statement first)
        : first_(std::make_shared<statement const>(std::move(first)))
    {
    }

    compound_builder&
    compound_builder::append(set_op op, statement query)
    {
        compound_operand operand;
        operand.op = op;
        operand.query = std::make_shared<statement const>(std::move(query));
        rest_.push_back(std::move(operand));
        return *this;
    }

    compound_builder&
    compound_builder::union_(statement query)
    {
        return append(set_op::union_, std::move(query));
    }

    compound_builder&
    compound_builder::union_all(statement query)
    {
        return append(set_op::union_all, std::move(query));
    }

    compound_builder&
    compound_builder::intersect(statement query)
    {
        return append(set_op::intersect, std::move(query));
    }

    compound_builder&
    compound_builder::intersect_all(statement query)
    {
        return append(set_op::intersect_all, std::move(query));
    }

    compound_builder&
    compound_builder::except_(statement query)
    {
        return append(set_op::except_, std::move(query));
    }

    compound_builder&
    compound_builder::except_all(statement query)
    {
        return append(set_op::except_all, std::move(query));
    }

    compound_builder&
    compound_builder::order_by(sql::order_keys keys)
    {
        for (auto const& key : keys)
        {
            order_.push_back(order_item { sql::col(key.parts), key.desc });
        }
        return *this;
    }

    compound_builder&
    compound_builder::order_by(identifier_parts col, bool desc)
    {
        order_.push_back(order_item { sql::col(std::move(col)), desc });
        return *this;
    }

    compound_builder&
    compound_builder::order_by(sql::expr e, bool desc)
    {
        order_.push_back(order_item { std::move(e), desc });
        return *this;
    }

    compound_builder&
    compound_builder::limit(std::int64_t count)
    {
        validate_non_negative(count, "limit");
        limit_ = count;
        return *this;
    }

    compound_builder&
    compound_builder::offset(std::int64_t count)
    {
        validate_non_negative(count, "offset");
        offset_ = count;
        return *this;
    }

    compound_builder&
    compound_builder::with(cte_parts cte)
    {
        if (!with_)
        {
            with_.emplace();
        }
        with_->ctes.push_back(std::move(cte));
        return *this;
    }

    compound_builder&
    compound_builder::with(std::initializer_list<cte_parts> ctes)
    {
        for (auto const& cte : ctes)
        {
            with(cte);
        }
        return *this;
    }

    compound_builder&
    compound_builder::with_recursive(cte_parts cte)
    {
        with(std::move(cte));
        with_->recursive = true;
        return *this;
    }

    statement
    compound_builder::build() const
    {
        if (!first_)
        {
            throw std::invalid_argument("db: compound requires a first statement");
        }
        if (rest_.empty())
        {
            throw std::invalid_argument("db: compound requires at least one set operation");
        }
        auto valid_operand = [](statement const& s)
        { return s.kind() == statement_kind::select || s.kind() == statement_kind::compound; };
        if (!valid_operand(*first_))
        {
            throw std::invalid_argument("db: set operations only accept SELECT statements");
        }
        for (auto const& operand : rest_)
        {
            if (!operand.query || !valid_operand(*operand.query))
            {
                throw std::invalid_argument("db: set operations only accept SELECT statements");
            }
        }

        compound_parts p;
        p.first = first_;
        p.rest = rest_;
        p.order = order_;
        p.limit = limit_;
        p.offset = offset_;

        statement st;
        st.parts_ = std::move(p);
        st.with_ = with_;
        return st;
    }

    // ---- 入口 ----

    namespace sql
    {
        select_builder
        select()
        {
            return {};
        }

        insert_builder
        insert_into(identifier_parts table)
        {
            return insert_builder(std::move(table));
        }

        update_builder
        update(identifier_parts table, std::string_view alias)
        {
            return update_builder(std::move(table), alias);
        }

        delete_builder
        delete_from(identifier_parts table, std::string_view alias)
        {
            return delete_builder(std::move(table), alias);
        }

        compound_builder
        compound(statement first)
        {
            return compound_builder(std::move(first));
        }
    } // namespace sql

} // namespace httplib::db
