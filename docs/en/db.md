# Database

> Back to [README](../../README.md)


The database core (`session`, pooling, binding, result decoding) is always built and needs no
switch. Enable backends individually:

```bash
# SQLite only
cmake .. -DHTTPLIB_ENABLED_DATABASE_SQLITE=ON
# Other backend options: HTTPLIB_ENABLED_DATABASE_MYSQL / HTTPLIB_ENABLED_DATABASE_ODBC
```

Backend names: `"sqlite"`, `"mysql"`, `"odbc"`. A backend that was not enabled is not registered,
so `connect()` / `make_pool()` fail with the `unknown_backend` error code.

SQLite's `sqlite3_*` API is synchronous. The backend assigns each connection its own strand on a
shared `net::thread_pool`, which executes open, prepare, bind/execute, `ping`, transactions,
statement finalize and close serially; the coroutine resumes on the caller's executor. Slow
queries and `busy_timeout` waits therefore do not block the network io thread.

```cpp
#include <httplib/db/runtime/session.hpp>
#include <httplib/db/config.hpp>
#include <httplib/db/sql/bind.hpp>
#include <httplib/db/value/into.hpp>
#include <httplib/db/retry.hpp>
#include <httplib/db/runtime/pool.hpp>

namespace db = httplib::db;

// Connect with a backend name + connection string
auto sess = co_await db::session::connect(ex, "sqlite", "db=:memory:");
// MySQL: "host=127.0.0.1 port=3306 user=root password=... db=main"
// Configs: db::mysql_config / db::sqlite_config / db::odbc_config, each with to_connection_string()

co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

// Parameterized query with named binds; NULL via nullptr / std::nullopt
// query() prepares/executes/closes each time and is never cached; use sess.stmt(...) to reuse
co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                    db::bind("id", 1),
                    db::bind("name", std::string("alice")),
                    db::bind("n", 42));

// Read rows
auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
for (std::size_t i = 0; i < r.row_count(); ++i) {
    auto id   = r[i].as_int64("id");     // std::optional
    auto name = r[i].as_string("name");
}

// Extract directly into variables (vector = all rows, optional = first row, scalar = first row)
std::vector<std::string> names;
co_await sess.query("SELECT name FROM t ORDER BY id", db::into(names));

// Read a whole row into a struct: describe public data members with BOOST_DESCRIBE and the
// member names default to the column names (single row / all rows / first row / fixed arrays /
// explicit mapping / JSON columns / inheritance -- see "Reading rows into structs (DTO)" below)
// #include <boost/describe/class.hpp>
struct User {
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
BOOST_DESCRIBE_STRUCT(User, (), (id, name, score))

auto rows = co_await sess.query("SELECT id, name, score FROM users ORDER BY id");
User one = rows[0].to<User>();                  // single row

std::vector<User> users;                        // all rows (dynamic array)
co_await sess.query("SELECT id, name, score FROM users", db::into(users));

// Prepared statements: only stmt()/execute() reuse the session's LRU cache; query() does not
// bind() sets reusable defaults; binds passed to execute(...) apply to that call only
auto stmt = sess.stmt("INSERT INTO t VALUES (:id, :name, :n)");
co_await stmt.bind("id", 2).bind("name", "bob").bind("n", 7).execute();
co_await stmt.execute(db::bind("id", 3)); // id overridden for this call; name/n keep defaults

// Composable SQL fragments: text and binds travel together; join() builds lists
// #include <httplib/db/sql/fragment.hpp> (text + binds); conditions live in <httplib/db/sql/expr.hpp>
using namespace httplib::db::literals;
auto cond = db::fragment { "id = :id" }.bind("id", 1);
auto tail = " AND name = :name"_sql;
tail.bind("name", "alice");
auto q = "SELECT * FROM t WHERE "_sql + db::sql::join(" AND ", { cond, tail });

// render_params: bind a range as comma-separated placeholders (no outer parens; empty -> empty fragment)
// #include <httplib/db/sql/dsl.hpp>
auto id_params = db::sql::render_params(std::vector<int64_t> { 1, 2, 3 });
auto filtered = "SELECT * FROM t WHERE id IN ("_sql + id_params + ")";

// Conditions have exactly one type: eq / in_ / is_null / like / and_ all take and return
// db::sql::expr; placeholder names are generated at render time, so they plug straight
// into where(expr) / having(expr)
auto c1 = db::sql::eq(std::string("NG"), db::identifier_parts{"state"});
auto c2 = db::sql::eq(std::string("OK"), db::identifier_parts{"state"});

// and_/or_: skip empty conditions, wrap multiple ones in one pair of parens joined by AND / OR
auto where = db::sql::and_({ c1, c2 }); // ({col} = :v AND {col} = :v)
auto same = c1 && c2;                   // equivalent; c1 || c2 and c1 && (c2 || c3) also work
// note: && / || are overloaded operators and do not short-circuit

// in_: empty range -> '1 = 0', otherwise '{col} IN (:v, :v, ...)'
auto in = db::sql::in_(std::vector<int64_t> { 1, 2, 3 }, db::identifier_parts{"id"});
auto in2 = db::sql::in_(std::vector<int64_t> { 4 }, db::identifier_parts{"t", "id"});

// Bitwise expressions: bit_and / bit_or / bit_xor / bit_not / shift_left / shift_right,
// or use the operators directly: a & b / a | b / a ^ b / ~a / a << n / a >> n.
// bit_test(col, mask) is shorthand for (col & mask) <> 0, handy for permission bits.
auto perms = db::sql::col(db::identifier_parts{"m", "perms"});
auto has_annotate = db::sql::bit_test(perms, 1);                  // ("m"."perms" & :v) <> :v
auto bits = (perms & 1) | (db::sql::val(2) << 1);                 // (("m"."perms" & :v) | (:v << :v))
// Dialect differences are handled by the dialect: SQLite has no ^, so bit_xor expands to
// (a | b) - (a & b); SQL Server has no shift operators, so shifts render as
// LEFT_SHIFT / RIGHT_SHIFT (SQL Server 2022+).

// values_clause: bulk INSERT VALUES from std::tuple rows; empty range returns an empty fragment
// one identifier_parts per column, and the count must match the tuple size
std::vector<std::tuple<int64_t, std::string>> rows { { 1, "a" }, { 2, "b" } };
auto values = db::sql::values_clause(
    rows, db::identifier_parts{"id"}, db::identifier_parts{"name"});
auto ins = "INSERT INTO t"_sql + values;
// When rows are a registered DTO, values_clause(dto_rows / dto) derives both the column list
// and the bound values from the members (aliases, skip_insert, nullopt -> NULL, same as
// insert_builder::values(dto / rows)); insert_into("t").values(dto_rows) also works directly.
// A single DTO is equivalent to a one-row collection.
// -- see "Writing back: reflected insert" below.

// placeholders are resolved with the backend's lexical rules before execution:
// a missing bind throws, unused named binds are ignored (no DB access)
co_await sess.query(q);                         // text and binds take effect together

auto s2 = sess.stmt(std::move(q));              // rvalue overload takes the fragment over, no copy
co_await s2.execute();

// Table/column identifiers use {name} placeholders via bind_ident(parts) / bind_ident(name, parts);
// each part is validated at bind time (letters/digits/underscore, not starting with a digit)
// and quoted by the backend instead of being pasted verbatim; invalid parts throw
// db::error::invalid_identifier.
// bind_ident only takes identifier_parts; build the list with db::identifier_parts{"a", "b"}.
co_await sess.query("SELECT {col} FROM {tbl} WHERE id = :id",
                    db::bind_ident("col", db::identifier_parts{"name"}),
                    db::bind_ident("tbl", db::identifier_parts{"t"}),
                    db::bind("id", 1));

// Transactions
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (3, 'carol', 9)");
});

// Retry is opt-in at the call site (the library never retries implicitly).
// Single statement: pass a retry policy among the variadic args.
co_await sess.query("UPDATE t SET n = :n WHERE id = :id",
                    db::bind("n", 10), db::bind("id", 3),
                    db::retry_deadlock());

// Transaction-level retry: rolls back and re-runs the whole callback.
// The callback must be safe to execute more than once.
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (4, 'dave', 1)");
}, db::retry_deadlock());

// Connection pool (hand out sessions; returned on handle destruction)
db::pool_params p;
p.min_connections = 2;
p.max_connections = 8;
auto pool = std::make_shared<db::connection_pool>(
    db::make_pool(ex, "sqlite", "db=app.db", p));
auto handle = co_await pool->async_acquire();
co_await handle->query("SELECT 1");
```

`sess.set_query_logger(cb)` receives a `db::query_log_entry` (SQL, duration, affected rows, ...) per statement, for slow-query metrics and auditing.

**Retries are off by default and only happen where the caller asks for them**: `db::retry_deadlock()` retries deadlocks / serialization failures only (MySQL 1213, SQL Server 1205, SQLSTATE 40001, SQLite BUSY), `db::retry_transient()` additionally retries lost connections (at-least-once, so the statement may run twice), and `retry_policy` exposes `max_attempts` / backoff / total time budget / `observer`. Statement-level retry inside a transaction throws `error::invalid_retry_scope`; use `with_transaction(f, db::retry_deadlock())` to re-run the whole transaction. Multi-statement text SQL is never replayed, and a lost connection during COMMIT raises `error::outcome_unknown` without retrying.

Errors are thrown as `db::db_exception` carrying a `boost::system::error_code`. Deadlocks, lock-wait timeouts, lost connections and unknown commit outcomes are normalized to `db::error::deadlock` / `lock_timeout` / `connection_lost` / `outcome_unknown`.

**SQL Server (ODBC) dialect**: `on_conflict_update` / `on_conflict_do_nothing` compile to `MERGE INTO ... USING (VALUES ...) AS source ...` when given structured `values(rows, cols...)` (or a DTO `values(rows)`) and an explicit conflict target; raw `values(fragment)` or a missing conflict target throws `std::invalid_argument`. `returning(...)` renders `OUTPUT inserted.*` for INSERT/UPDATE and `OUTPUT deleted.*` for DELETE. `for_update()` / `for_share()` map to source table hints `WITH (UPDLOCK, ROWLOCK)` / `WITH (HOLDLOCK, ROWLOCK)` with `READPAST` appended for `skip_locked` on `for_update`; `nowait` has no table-hint equivalent and throws `std::invalid_argument`, as does `for_share` with `skip_locked` (HOLDLOCK is SERIALIZABLE and cannot be combined with READPAST). Aliased / multi-table UPDATE and DELETE compile to `UPDATE x ... FROM t AS x, ...` and `DELETE x FROM t AS x, ...`.

## Reading rows into structs (DTO)

One `HTTPLIB_DTO` line both describes the public data members and registers the type; the **member names then default to the column names** -- no hand-written `db::map_columns(...)` mapping needed. The whole DTO mapping only needs three macros:

| Macro | Purpose | Where to write it |
| --- | --- | --- |
| `HTTPLIB_DTO(type, bases, members)` | describe + register (shared by the database and JSON) | the type's namespace |
| `HTTPLIB_DTO_ALIAS(type, member, "name"[, scope])` | alias (optional; with no scope the database column name, JSON field name and query key share one name, a scope overrides only that one) | the namespace that declares the type (same place as `HTTPLIB_DTO`) |
| `HTTPLIB_DTO_COLUMN(type, member, flags)` | column participation flags (optional; lets a member skip insert / update / select) | the namespace that declares the type (same place as `HTTPLIB_DTO`) |

```cpp
#include <httplib/db.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;   // use optional for nullable columns
};
// Equivalent to BOOST_DESCRIBE_STRUCT(user, (), (id, name, score)) + registration;
// a missing registration is a compile error in row::to / db::into
HTTPLIB_DTO(user, (), (id, name, score))
```

Member types must be ones `row::get` supports: scalars / enums / text / temporal / `boost::json::value`. A member cannot itself be another struct (see the JSON section below -- interpreting a JSON column is up to you, via Boost.JSON). An enum member must first be described with `HTTPLIB_ENUM(enum-type, enumerators)` (or `HTTPLIB_NESTED_ENUM` for an enum nested in a class; written in the enum's namespace / class body) and the description must be visible to every translation unit using the DTO. Using `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM` (or `BOOST_DEFINE_ENUM*`) directly is not registered with httplib and is rejected at compile time; an optional `HTTPLIB_ENUM_ALIAS(enum-type, enumerator, "alias"[, scope])` binds a text alias to an enum value (e.g. the database stores `active` while the C++ enumerator is `Active`; omitting the scope shares it across all three adapters, `httplib::dto::db` overrides only the database). The database reads and writes the **text name** (TEXT / VARCHAR): writes use the alias (or the enumerator name without one), an unmatched enum value falls back to its underlying integer text, and reads accept both the alias and the original enumerator name (alias first; an unknown name throws `type_mismatch`). `HTTPLIB_ENUM_NUMERIC(enum-type[, scope])` switches that scope to numeric mode: integer columns read and write the underlying integer (writes bind a signed/unsigned integer, reads accept only integers matching a described enumerator, and an unknown number throws `type_mismatch`); it conflicts with a text alias in the same scope (compile-time error). `row::get<T>` / `db::into` support described enums too.

All of these mappings (`row::to`, `db::into`, `dto_columns` / `make_values` and the DTO forms of the builders) expand members and resolve column names, table names, and database-scoped enum names in `httplib/db/conversion.hpp` (the only database public header that reads the `httplib::dto::db` scope directly); the shared declaration mechanism for column participation lives in `httplib/dto/column.hpp` and the database flags and checks live in `httplib/db/column.hpp`: the "row-mappable type" concept is `db::dto_row`.

### Single row: `row::to`

```cpp
db::result res = co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 1));

user u = res[0].to<user>();                     // member name = column name

// Explicit mapping when the column names differ
user u2 = res[0].to<user>(db::map_columns(
    db::map_column<&user::id>("user_id"),
    db::map_column<&user::name>("nick"),
    db::map_column<&user::score>("points")));
```

### Batch: `db::into`

| Target variable | Call | Rows read |
| --- | --- | --- |
| `std::vector<T>` | `db::into(v)` | all rows (cleared first) |
| `std::optional<T>` | `db::into(v)` | first row |
| `T` (plain object) | `db::into(v)` | first row |
| `std::array<T, N>` | `db::into(v)` | at most N rows |
| `T[N]` (C array) | `db::into(v)` | at most N rows |

```cpp
std::vector<user> users;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(users));

std::optional<user> one;
co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 2), db::into(one));

user bare;
co_await sess.query("SELECT id, name, score FROM users LIMIT 1", db::into(bare));

std::array<user, 100> page;                     // paginate a fixed number of rows
co_await sess.query("SELECT id, name, score FROM users LIMIT 100", db::into(page));

user top3[3];                                   // C arrays work too
co_await sess.query("SELECT id, name, score FROM users LIMIT 3", db::into(top3));

// Multiple extractors share a single pass over the result set
std::optional<user> first;
std::vector<user> all;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(first), db::into(all));
```

Batch read with an explicit mapping:

```cpp
std::vector<user> users;
co_await sess.query("SELECT user_id, nick, points FROM users",
                    db::into(users, db::map_columns(db::map_column<&user::id>("user_id"),
                                                    db::map_column<&user::name>("nick"),
                                                    db::map_column<&user::score>("points"))));
```

### Single-column reads

There are three ways to address a column, and they apply only to single-column extractors (the whole-row DTO overloads take no column name/index):

```cpp
std::vector<int64_t> ids;
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, "id")); // by name
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, 0));    // by index
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids));       // by declaration order (column 0)

std::optional<std::string> name;
co_await sess.query("SELECT name FROM users WHERE id = 1", db::into(name, "name"));
```

### JSON columns: delegated to Boost.JSON

The database layer reads a column as a value and never interprets JSON content. Convert it yourself when you need a struct:

```cpp
// Read: column -> boost::json::value -> struct (same BOOST_DESCRIBE)
auto jv = res[0].get<boost::json::value>("data"); // std::optional; NULL -> nullopt
if (jv)
{
    user u = boost::json::value_to<user>(*jv);    // or try_value_to for a result instead of throwing
}

// Batch: value_to the same column for each row
for (std::size_t i = 0; i < res.row_count(); ++i)
{
    if (auto v = res[i].get<boost::json::value>("data"))
    {
        auto u = boost::json::value_to<user>(*v);
    }
}

// Write: db::bind(boost::json::value_from(u))
co_await sess.query("INSERT INTO t(data) VALUES (:d)", db::bind("d", boost::json::value_from(u)));
```

`row::as_json(size_t)` / `as_json(name)` are equivalent to `get<boost::json::value>`. For field-name aliases, use `httplib::json::value_from` / `value_to<T>` (see "JSON Utilities").

### Inherited members

Describe the base with `HTTPLIB_DTO` too and list it in the derived type; base public members map automatically:

```cpp
struct base { int64_t id = 0; std::string name; };
HTTPLIB_DTO(base, (), (id, name))

struct derived : base { double score = 0.0; };
HTTPLIB_DTO(derived, (base), (score))

auto d = res[0].to<derived>();   // id / name / score all map automatically
```

### Field aliases (`HTTPLIB_DTO_ALIAS`)

When a database column name differs from the member name, you can bind an alias to the member **once** with `HTTPLIB_DTO_ALIAS` instead of repeating `db::map_columns(...)` at every call site. `row::to<T>()` / `db::into(...)` then use it automatically.

Aliases can be bound **per scope**: the database column name, the JSON field name and the query key can each use their own name, selected by the optional fourth argument.

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
// Describe + register in one line; a missing registration is a compile error
HTTPLIB_DTO(user, (), (id, name, score))

// No scope = a general alias, shared by the database, JSON and query adapters
HTTPLIB_DTO_ALIAS(user, name, "nick")

// Rename only one scope
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)    // database column
HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)   // JSON field
HTTPLIB_DTO_ALIAS(user, id, "uid", httplib::dto::query)     // query / form key

// Lookup order: the scoped alias > the general alias > the member name
user u = res[0].to<user>();                     // id reads user_id, name reads nick, score reads score
auto jv = httplib::json::value_from(u);         // id becomes userId, name becomes nick
auto q = httplib::query::from<user>(params);    // id reads uid, name reads nick
```

The database side only consults `httplib::dto::db` (falling back to the general alias, then the member name), so a JSON or query alias never changes a column name.

Rules and edge cases:

- `HTTPLIB_DTO(type, bases, members)` expands to `BOOST_DESCRIBE_STRUCT` plus the registration and **must be written in the namespace that declares the type** (global scope for global types). When the type can only be described with `BOOST_DESCRIBE_CLASS` (inside the class body), register it separately with `HTTPLIB_DTO_REGISTER(type)`. The database and JSON **share this registration**.
- `HTTPLIB_DTO_ALIAS(type, member, "name"[, scope])` expands to a `constexpr` `httplib_dto_alias(...)` overload bound by ADL to the member pointer, so it is written **in the namespace that declares the type, like `HTTPLIB_DTO`**. Placed elsewhere (for example at global scope for a namespaced type) the alias is invisible to ADL and the macro's `static_assert` stops the build instead of silently falling back to the member name. The name must be a string literal; members without an alias keep using the member name.
- A scope **overrides only that scenario**: one member may carry several aliases (a general one plus one per scope), and writing the same scope twice is a redefinition (compile error). When a particular query needs yet another database column name, override it with an explicit `db::map_columns(...)`.
- The registration must live in a **header visible to every translation unit that uses `row::to<T>()` / `db::into(...)` / `value_from` / `value_to`** (usually the type's own declaration). A missing registration is a **compile-time `static_assert`**, never a silent fallback to member names - this ODR guard turns "the alias is visible in some TUs only" from silent undefined behavior into a compile error. Explicit column maps (`row::to<T>(db::map_columns(...))` / `db::into(v, db::map_columns(...))`) do not derive names from members and therefore need **no registration**.
- Column name precedence: explicit `db::map_columns(...)` > the scoped `HTTPLIB_DTO_ALIAS` > the general `HTTPLIB_DTO_ALIAS` > member name.
- The duplicate-name check runs **per scope**: within one scope an alias must not collide with another member's name or alias (two members would resolve to the same column/key) - that is a **compile-time error whose diagnostic names the colliding member**. An alias that only collides in the JSON scope does not affect the database or query mapping.
- An alias is keyed by the **class that declares the member plus the member pointer and the scope**: a base-class alias applies to derived types, but a derived type **cannot** give an inherited member a different alias in the same scope (it is the same key, so writing it again is a redefinition); it may add a scope the base did not bind.

### DTO reflection SQL entry points (`sql/reflect.hpp`)

All public SQL entry points derived from DTO metadata are declared in `httplib/db/sql/reflect.hpp`: including it exposes everything in the table below (`httplib/db.hpp` and the builder headers pull it in as well). Metadata declarations live in `httplib/dto/*.hpp` and `httplib/db/{column,key,table}.hpp`, and metadata reads go through `httplib/db/conversion.hpp`; the generic `sql/expr/*` headers and `sql/dsl.hpp` do not depend on DTO metadata (including them alone gives only the tuple / hand-written entry points, with no DTO overloads).

| Category | Entry points |
| --- | --- |
| Name resolution (compile-time, returns `std::string_view`) | `sql::col_name<&T::m>()`, `sql::table_name<T>()` |
| Member-pointer column reference | `sql::col<&T::m>([qualifier])` -> `sql::expr` |
| Column / value derivation | `sql::dto_columns<T>(op)`, `sql::dto_key_columns<T>()`, `sql::make_values(dto / dto_rows)`, `sql::values_clause(dto / dto_rows)` |
| Assignment / conditions | `sql::dto_assign(dto, mode)`, `sql::dto_eq(dto, mode, cols...)`, `sql::dto_key_eq(dto)`, `sql::dto_null_mode` |
| Builder columns / values | `select_builder::columns<T>()`, `returning<T>()`, `insert_builder::values(dto / rows)`, `update_builder::set(dto, mode)` |
| Builder conditions / conflict keys | `where_eq(...)`, `where_key(...)`, `on_conflict_update(dto[, target...])`, `on_conflict_do_nothing(dto)`, `on_conflict_set(span<expr const>)` |
| Table entry points | `select_builder::from<T>(alias)`, `select_builder::join<T>(type, alias, on)`, `select_builder::join_using<T>(type, alias, cols)`, `sql::insert_into<T>()`, `sql::update<T>(alias)`, `sql::delete_from<T>(alias)`, `delete_builder::using_<T>(alias)` |

Naming rules: name resolution is always `xxx_name<...>()` (compile-time, `noexcept`, missing or misplaced metadata fails through `static_assert`); free-function reflection constructors carry the `dto_` prefix; builder methods follow SQL clause / verb names without a `dto_` prefix.

### Column participation flags (`HTTPLIB_DTO_COLUMN`)

Some columns do not belong to every operation: auto-increment keys or columns with database defaults should not enter INSERT, immutable columns should not enter UPDATE, and sensitive or large columns should not be read back by SELECT. `HTTPLIB_DTO_COLUMN` declares these preferences **on the member** (like `HTTPLIB_DTO_ALIAS`, in the namespace that declares the type), and every DTO-derived entry point honors them automatically -- no per-call-site column whitelist to repeat.

```cpp
struct user
{
    int64_t id = 0;               // participates in all three (no declaration)
    std::string secret;           // not read by SELECT / RETURNING / whole-row reads
    std::string created_at;       // generated by the database, not in INSERT / UPDATE
    std::optional<int64_t> rev;   // optimistic-lock version, not in UPDATE
};
HTTPLIB_DTO(user, (), (id, secret, created_at, rev))
HTTPLIB_DTO_COLUMN(user, secret, httplib::db::skip_select)
HTTPLIB_DTO_COLUMN(user, created_at, httplib::db::skip_insert | httplib::db::skip_update)
HTTPLIB_DTO_COLUMN(user, rev, httplib::db::skip_update)

// INSERT columns: id, secret, rev (created_at skipped by skip_insert)
co_await sess.query(db::sql::insert_into("users").values(u).returning<user>());
// RETURNING columns: id, created_at, rev (secret skipped by skip_select)

// UPDATE SET columns: id, secret (created_at / rev skipped by skip_update)
co_await sess.query(db::sql::update("users").set(u, db::sql::dto_null_mode::compare));

// SELECT columns and whole-row reads only handle id, created_at, rev; secret keeps its default value
co_await sess.query(db::sql::select().columns<user>().from("users"), db::into(u));
```

| Flag | Entry points it skips |
| --- | --- |
| `httplib::db::skip_insert` | `insert_builder::values(dto / rows)`, `insert_builder::columns<T>()`, `sql::dto_columns<T>(db::column_operation::insert)` / `make_values` |
| `httplib::db::skip_update` | `update_builder::set(dto, mode)`, `sql::dto_assign(dto, mode)`, update columns derived by `insert_builder::on_conflict_update(dto[, target...])`, `dto_columns<T>(db::column_operation::update)` |
| `httplib::db::skip_select` | `select_builder::columns<T>()`, `returning<T>()` on all three DML builders, `row::to<T>()`, whole-row `db::into(...)`, `dto_columns<T>(db::column_operation::select)` |

- All three flags are bit values of `httplib::db::column` and combine with `|`; members without a declaration participate in all three.
- On the read side (`row::to<T>()` / `db::into(...)`) a `skip_select` member is not read: the result set does **not** need that column, and the member keeps its `T{}` default value.
- When every member is skipped for an operation, `std::invalid_argument` is thrown (avoiding an empty INSERT / SET / SELECT column list).
- The macro binds through ADL and the member pointer, so **writing it in the wrong namespace is rejected by a `static_assert` inside the macro**; base-class declarations also apply to derived types. Declaring the same member twice is a redefinition. The type must first be registered with `HTTPLIB_DTO`.
- Flags are scoped per adapter: the database flags (`httplib::db::column`) affect only the database side; JSON and query have their own `httplib::json::column` (`skip_read` / `skip_write`) and `httplib::query::column` (`skip_read` / `skip_write`), and one member may declare each. `where_eq(dto, mode, cols...)` / `sql::dto_eq(dto, mode, cols...)` take explicitly listed columns and are unaffected by database flags (they can still reference a `skip_select` column).

### Table name resolution and optional alias (`HTTPLIB_DTO_TABLE`)

The default table name of a DTO type is simply its **class name** (recorded by `HTTPLIB_DTO` / `HTTPLIB_DTO_REGISTER` at registration time with the namespace prefix stripped, e.g. `app::user` -> `user`); no extra declaration is needed. Only when the class name is not the desired table name (plural table names, schema-qualified names, etc.) do you override it with the optional `HTTPLIB_DTO_TABLE(TYPE, "table")` alias (in the namespace that declares the type, like member aliases / column flags / keys; the type must first be registered with `HTTPLIB_DTO`). `db::sql::table_name<T>()` returns the resolved name (a dot separates a schema qualifier), and the builders offer type-based entry points so the table name is not repeated at every call site:

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
};
HTTPLIB_DTO(user, (), (id, name))

static_assert(db::sql::table_name<user>() == "user");           // default: class name

// Optional: override when the class name is not the table name (may include a schema)
// HTTPLIB_DTO_TABLE(user, "app.users")

co_await sess.query(db::sql::select().columns<user>().from<user>());       // SELECT ... FROM "user"
co_await sess.query(db::sql::insert_into<user>().values(u));              // INSERT INTO "user" ...
co_await sess.query(db::sql::update<user>().set("name", "bob"));          // UPDATE "user" SET ...
co_await sess.query(db::sql::delete_from<user>().where_key(u));           // DELETE FROM "user" ...
```

- `select_builder::from<T>(alias)` / `sql::insert_into<T>()` / `sql::update<T>(alias)` / `sql::delete_from<T>(alias)` take `table_name<T>()` (the class name by default, or the alias when declared); a non-empty `alias` renders `AS alias`. The same-named overloads taking an explicit table remain available for temporarily targeting another table.
- JOIN / USING get DTO table-name overloads too: `select_builder::join<T>(join_type, alias, on)` (`on` may be a `fragment` or `sql::expr`), `select_builder::join_using<T>(join_type, alias, columns)`, and `delete_builder::using_<T>(alias)`; they render exactly like the explicit-table overloads.
- `sql::table_name<T>()` fails with a compile-time `static_assert` for unregistered types (no statement with an empty table name is generated); dotted table names split into schema segments just like the non-type `identifier_parts` entry points.

### Key metadata (`HTTPLIB_DTO_KEY`)

Primary / unique key columns are declared on members with the separate `HTTPLIB_DTO_KEY(TYPE, MEMBER)` macro (in the namespace that declares the type, like `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_COLUMN`; the type must first be registered with `HTTPLIB_DTO`). Once declared, `where_key(dto)` and the default upsert conflict target share the same key metadata, so key columns are not repeated at every call site:

```cpp
struct user
{
    int64_t id = 0;
    int64_t tenant_id = 0;
    std::string name;
};
HTTPLIB_DTO(user, (), (id, tenant_id, name))
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)
HTTPLIB_DTO_KEY(user, id)          // composite keys follow declaration order
HTTPLIB_DTO_KEY(user, tenant_id)

// WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::select().columns<user>().from("users").where_key(u));

// UPDATE ... WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::update("users").set("name", "bob").where_key(u));

// DELETE ... WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::delete_from("users").where_key(u));

// Conflict target defaults to the key columns user_id, tenant_id; the only update column is name
co_await sess.query(db::sql::insert_into("users").values(u).on_conflict_update(u));
```

- `select_builder`, `update_builder`, and `delete_builder` all provide `where_key(dto)`; the free function `db::sql::dto_key_eq(dto)` returns the same `sql::expr` (usable in JOIN ON and other expression positions), AND-combining multiple keys in declaration order. Key column names follow the `httplib::dto::db`-scoped alias rule of whole-row mapping and are unaffected by `HTTPLIB_DTO_COLUMN` skip flags.
- The public key column list `db::sql::dto_key_columns<T>()` returns `std::vector<identifier_parts>` (declaration order, db-scoped aliases resolved), sharing the same metadata for code that needs to assemble a conflict target or key ordering itself.
- If no keys are declared, a key member type cannot be bound as a SQL value, or a key member is `std::optional` holding `nullopt`, `where_key` / `dto_key_eq` throws `std::invalid_argument` (a key never matches NULL, and the query is never silently weakened to an unconditional statement); `dto_key_columns<T>()` likewise throws `std::invalid_argument` when no keys are declared.
- Without an explicit target, `insert_builder::on_conflict_update(dto)` uses the declared key members as the conflict target; if no keys are declared it throws `std::invalid_argument`. The explicit `on_conflict_update(dto, target...)` overloads remain available for overriding the target or for DTOs without key metadata.
- `insert_builder::on_conflict_do_nothing(dto)` derives its conflict target from `HTTPLIB_DTO_KEY` in the same way; if no keys are declared it throws `std::invalid_argument`.
- The macro binds through ADL and the member pointer, so writing it in the wrong namespace is rejected by a `static_assert` inside the macro; base-class key declarations also apply to derived types, and declaring the same member twice is a redefinition.

### Semantics and edge cases

| Case | Behavior |
| --- | --- |
| Member is `std::optional<U>`, column is NULL | -> `nullopt` |
| Member is plain `U`, column is NULL | keeps the `T{}` default, not overwritten |
| Member declares `skip_select` | not read, keeps the `T{}` default, result set needs no such column |
| Every member skipped for an operation | `std::invalid_argument` |
| Member name not found in the result set | `db_exception` with `error::column_not_found` (also on empty results, since columns are resolved up front) |
| Array too small (rows > N) | `db_exception` with `error::too_many_rows` (no silent truncation); the first N rows were written |
| Fewer rows than N | remaining elements keep their previous value |
| Empty result + `vector<T>` | cleared first, ends up empty |
| Empty result + `optional<T>` / plain `T` / array | keeps its previous value (not `nullopt`) |
| Single-column `vector<T>` / plain `T` hits NULL | throws `error::null_value` |
| Single-column `optional<T>` hits NULL | -> `nullopt` |
| Unsupported DTO member type | compile-time `static_assert`, not a runtime error |

### Writing back: reflected insert (`insert_builder::values(rows)`)

The same `HTTPLIB_DTO` registration also serves bulk INSERT: when the row type is a registered struct, the single-argument `values(rows)` **derives the column list from the members** in declaration order -- member name is the column name, with `HTTPLIB_DTO_ALIAS` taking precedence. This removes the usual three copies to keep in sync: the `std::tuple` row type, the `values(rows, "c1", "c2", ...)` column list, and the `emplace_back` order.

```cpp
struct item
{
    int64_t task_id = 0;
    int64_t image_id = 0;
    std::optional<boost::json::value> roi; // empty value -> SQL NULL
    std::string content;
};
HTTPLIB_DTO(item, (), (task_id, image_id, roi, content))

std::vector<item> rows {
    { 1, 100, boost::json::parse(R"({"x":1})"), "a" },
    { 1, 101, std::nullopt, "b" },
};
// Columns come from the members: task_id, image_id, roi, content; no column list needed.
auto ins = db::sql::insert_into(db::identifier_parts{"annotation_roi"}).values(rows).build();
co_await sess.query(ins);

// Single DTO insert; the RETURNING column list can be derived from the DTO too.
item one { 1, 102, std::nullopt, "c" };
auto one_ins = db::sql::insert_into("annotation_roi").values(one).returning<item>().build();
```

- The row type must first be registered with `HTTPLIB_DTO` (or `HTTPLIB_DTO_REGISTER`); otherwise `values(rows)` does not participate in overload resolution and the build fails. This is the same ODR guard as the read side.
- Member names must be unique; `HTTPLIB_DTO_ALIAS` names (the database side only looks at the `httplib::dto::db` scope) participate in the uniqueness check, and collisions fail at compile time.
- Members declaring `httplib::db::skip_insert` (see `HTTPLIB_DTO_COLUMN`) are excluded from the INSERT column list and VALUES (`values(dto / rows)` and `columns<T>()` agree); if every member is skipped, `std::invalid_argument` is thrown.
- `std::optional<U>` with `nullopt` -> SQL NULL; `boost::json::value` -> serialized text, matching the read side's JSON columns.
- `values(dto)` inserts a single DTO and is equivalent to a one-row collection; both the column list and the values are derived from the members.
- Without a builder, `sql::values_clause(dto / dto_rows)` and `sql::make_values(dto / dto_rows)` (in `sql/reflect.hpp`) likewise derive from the members (same column list, aliases, `skip_insert`, and null rules), ready to concatenate or pass to `insert_builder::values(fragment)`; a single DTO is equivalent to a one-row collection.
- `insert_builder::columns<T>()` uses the `skip_insert` subset, while `returning<T>()` on all three DML builders and `select_builder::columns<T>()` use the `skip_select` subset; they reuse the same DTO column order / aliases (`select_builder::columns<T>("u")` also emits qualified `u.col` columns).
- It composes with `from_select` / `on_conflict_*`; `on_conflict_update(dto, target...)` / `on_conflict_do_nothing(dto)` derive conflict targets and update columns from a DTO (see below). Computed conflict assignments can be written with `on_conflict_set({...})` (e.g. `on_conflict_set({ sql::assign("id", sql::func("LAST_INSERT_ID", sql::col("id"))) })`) or by passing the dynamic list from `sql::dto_assign(dto, mode)` to `on_conflict_set(span)`. In conflict update expressions of dialects that expose both old and new row scopes (MySQL `ON DUPLICATE KEY UPDATE` with `AS new`, SQL Server `MERGE`), a single-part `sql::col("c")` is automatically qualified with the target table (`t.c` / `target.c`), while `sql::incoming("c")` refers to the inserted row (`new.c` / `source.c`); already-qualified columns, scalar-subquery interiors, and `raw` / `wrap(fragment)` are left untouched.
- When you need explicit column names (join aliases, partial columns, or the same member named differently across queries), keep using the tuple overload `values(rows, cols...)` or explicit `columns(...)` + `values(fragment)`; `columns("a", "b")` is equivalent to `columns({ "a", "b" })`, and the DTO overload does not replace them.

### Writing back: reflected update (`update_builder::set(dto, mode)`)

The same `HTTPLIB_DTO` registration also serves UPDATE: passing a registered struct to `update_builder::set(dto, mode)` turns each described member that participates in UPDATE (members declaring `httplib::db::skip_update` are skipped) into a `{col} = :param` assignment, with the column name taken from the `httplib::dto::db` alias (falling back to the member name). This avoids writing a `set("col", v)` call per column by hand. `mode` is a mandatory `db::sql::dto_null_mode`:

- `compare`: full-row write semantics; a present `std::optional<U>` produces `{col} = ?`, and `nullopt` writes SQL NULL (consistent with insert's `values(rows)`).
- `skip`: PATCH semantics; a `std::optional<U>` holding `nullopt` skips the column (no NULL is written), while a present value produces `{col} = ?`.

Non-optional members always participate in both modes.

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<int64_t> age;
    std::string created_at;       // not updated
};
HTTPLIB_DTO(user, (), (id, name, age, created_at))
HTTPLIB_DTO_ALIAS(user, name, "nick")
HTTPLIB_DTO_COLUMN(user, created_at, httplib::db::skip_update)

user u { 7, "alice", std::nullopt, "2026-01-01" };
// compare: SET {id} = ?, {nick} = ?, {age} = ? (created_at skipped; nullopt -> SQL NULL)
co_await sess.query(db::sql::update("users")
                        .set(u, db::sql::dto_null_mode::compare)
                        .where(db::sql::eq(7, "id")));

struct user_patch
{
    std::optional<int64_t> id;
    std::optional<std::string> name;
};
HTTPLIB_DTO(user_patch, (), (id, name))
HTTPLIB_DTO_ALIAS(user_patch, name, "nick")

user_patch patch { std::nullopt, "alice" };
// skip: SET {nick} = ? (id skipped because it is nullopt; non-optional members still participate)
co_await sess.query(db::sql::update("users")
                        .set(patch, db::sql::dto_null_mode::skip)
                        .where(db::sql::eq(7, "id")));
```

- The type must be registered with `HTTPLIB_DTO` (or `HTTPLIB_DTO_REGISTER`) and have described members; this is the same ODR guard as the read and insert sides. Member names/aliases must be unique (the database side only looks at the `httplib::dto::db` scope), and collisions fail at compile time.
- If every member is skipped by `skip_update`, or in `skip` mode every remaining assignable optional member is `nullopt`, `std::invalid_argument` is thrown; an empty SET is never generated.
- To update only some columns, declare the permanently immutable members with `HTTPLIB_DTO_COLUMN(..., httplib::db::skip_update)` on the type, use `set(dto, db::sql::dto_null_mode::skip)` to skip empty optionals, or write hand-written `set("col", v)` / `set(sql::assign(...))`; there is **no call-site column whitelist overload** (the former `set(dto, cols...)` has been removed) so the same column set is not scattered across call sites.
- `set(dto, mode)` mixes freely with the other `set` overloads, and assignments are appended in call order.
- To compose assignments yourself, the free function `db::sql::dto_assign(dto, mode)` returns `std::vector<sql::expr>` (same column derivation, null policy, and errors); feed them to `update_builder::set(expr)` one by one, or pass the list directly to `insert_builder::on_conflict_set(span)`.
- `where` is not derived automatically; for equality on primary / unique keys use `where_key(dto)` below (declare keys with `HTTPLIB_DTO_KEY`), for explicitly listed columns use `where_eq(dto, mode, cols...)` (pass `db::sql::dto_null_mode::compare` for exact matching or `db::sql::dto_null_mode::skip` for optional filter fields), and write any other condition with `where`.

### Reflected equality conditions (`where_eq` / `sql::dto_eq`)

`select_builder`, `update_builder`, and `delete_builder` all provide `where_eq(dto, mode, cols...)`: it generates equality conditions only for the listed columns (multiple columns are ANDed in the request order) and ignores the other members. `mode` is a mandatory `db::sql::dto_null_mode`:

- `compare`: exact-match semantics; a present `std::optional<U>` produces `{col} = ?`, and `nullopt` produces `{col} IS NULL`.
- `skip`: filter semantics; `nullopt` skips the column entirely (no condition is emitted), while a present value still produces `{col} = ?`.

Non-optional members always participate in both modes. Columns are matched by **DTO column name** (the `httplib::dto::db` alias takes precedence), comparing the **last segment** of an identifier (`"id"` and `"t.id"` both match column `id`), while the condition keeps the identifier exactly as passed (including any table qualifier).

```cpp
user u { 7, "alice", std::nullopt };
// columns<user>() derives the column list; where_eq uses only the listed columns:
// WHERE ("id" = ? AND "nick" = ? AND "age" IS NULL)
auto exact = db::sql::select()
                 .columns<user>()
                 .from("users")
                 .where_eq(u, db::sql::dto_null_mode::compare, "id", "nick", "age")
                 .build();

struct user_filter
{
    std::optional<int64_t> id;
    std::optional<std::string> name;
    std::optional<int64_t> tenant_id;
};
HTTPLIB_DTO(user_filter, (), (id, name, tenant_id))

user_filter filter { std::nullopt, "ali", std::nullopt };
// WHERE "name" = ? (id / tenant_id skipped because they are nullopt)
auto filtered = db::sql::select()
                    .columns<user>()
                    .from("users")
                    .where_eq(filter, db::sql::dto_null_mode::skip, "id", "name", "tenant_id")
                    .build();
```

- Accepts variadic `where_eq(dto, mode, "id", "tenant_id")`, `initializer_list` `where_eq(dto, mode, { "id", "tenant_id" })`, and `std::span<identifier_parts const>` (dynamic lists).
- Unknown column names (including the original member name when a `httplib::dto::db` alias overrides it), an empty column list, empty identifiers, or a member type that cannot be bound as a SQL value all throw `std::invalid_argument`; nothing is silently ignored, since that would weaken the query by dropping a condition. In `skip` mode, if every requested column is skipped (for example all are `nullopt`), `std::invalid_argument` is thrown as well; the query is never silently weakened to an unconditional WHERE.
- It mixes with hand-written `where(...)` and appends in call order under the same WHERE AND-combining rules.
- `where_eq` / `dto_eq` take explicitly listed columns and are unaffected by `HTTPLIB_DTO_COLUMN` skip flags (for example, a `skip_select` column can still be used as a condition).
- The free function `db::sql::dto_eq(dto, mode, cols...)` returns a `sql::expr` with the same matching/null-policy/error rules, for places that need an expression such as JOIN ON / HAVING.
- To match only the columns declared with `HTTPLIB_DTO_KEY`, use `where_key(dto)` (or the free function `sql::dto_key_eq(dto)`); no column list or null policy needs to be repeated.

### Reflected UPSERT (`insert_builder::on_conflict_update(dto[, target...])`)

`insert_into("t").values(dto).on_conflict_update(dto, "id")` derives the upsert from a DTO; if the type declares keys with `HTTPLIB_DTO_KEY`, `on_conflict_update(dto)` without `target` uses those key members as the conflict target:

```cpp
user u { 7, "alice", std::nullopt };
// Conflict key id; update columns are "nick", "age" (all DTO columns except id)
co_await sess.query(db::sql::insert_into("users").values(u).on_conflict_update(u, "id"));
```

- The target-less `on_conflict_update(dto)` uses the key members declared with `HTTPLIB_DTO_KEY` (in declaration order); if no keys are declared it throws `std::invalid_argument`. `on_conflict_do_nothing(dto)` uses the same key metadata as its conflict target.
- `target` is the conflict key column(s), matched against DTO column names by last identifier segment; accepts variadic arguments, `initializer_list`, and `std::span<identifier_parts const>`; the key list itself is available from `sql::dto_key_columns<T>()`.
- The update columns are DTO columns participating in INSERT (i.e. not skipped by `skip_insert`) **minus the conflict keys** and members declaring `httplib::db::skip_update` (keeping DTO declaration order and aliases); the backend dialect renders them as `ON CONFLICT (...) DO UPDATE SET col = excluded.col` / `ON DUPLICATE KEY UPDATE col = new.col`.
- Conflict key columns not present in the DTO are passed through to the dialect; an empty conflict key or excluding every DTO column throws `std::invalid_argument`.
- When the conflict needs computed assignments instead of overwriting with the inserted value, use `on_conflict_set({...})` with explicit expressions, or pass the result of `sql::dto_assign(dto, mode)` directly to `on_conflict_set(span)`. Use `sql::col("c")` for the existing row value and `sql::incoming("c")` for the inserted row value; the dialect qualifies the former where needed to avoid ambiguity.

Column and returning lists can also be derived directly from a DTO: `select_builder::columns<T>()` (`columns<T>("u")` emits qualified `u.col` columns, skipping `skip_select`), `insert_builder::columns<T>()` (skipping `skip_insert`), and `returning<T>()` on `insert_builder` / `update_builder` / `delete_builder` (skipping `skip_select`); they share the member-name / alias order and filtering rules of `dto_columns<T>(db::column_operation)`.

### Name resolution and member-pointer column references (`sql/reflect.hpp`)

`db::sql::col_name<&T::member>()` returns the database column name of one member as `std::string_view`, resolving names the same way as whole-row mapping: `httplib::dto::db`-scoped alias > generic alias > member name. The type declaring the member must be registered with `HTTPLIB_DTO` first. Together with `db::sql::table_name<T>()` it forms the name-resolution pair: both are `constexpr` / `noexcept` and return a `std::string_view` backed by static storage, and an unregistered or unresolvable type fails through a `static_assert` inside the function body (diagnostics start with `httplib: col_name:` / `httplib: table_name:`); `table_name<T>()` defaults to the class name, with `HTTPLIB_DTO_TABLE` only as an optional alias override.

`db::sql::col<&T::member>([qualifier])` mirrors hand-written `sql::col(identifier_parts)` and returns a column reference `sql::expr`; when non-empty, `qualifier` becomes leading identifier segments and may contain dots (e.g. `"u"` / `"s.u"`). It can be used directly in `select_builder::column`, `group_by`, `order_by`, `where` / `having` conditions, `set(expr)`, and other expression positions. Entry points that take `identifier_parts` or a column name (`update_builder::set(column, value)`, `where_eq` / `dto_eq`, `where_in`) can take `col_name<&T::member>()` (implicitly converted to an identifier).

```cpp
// col_name<&user::id>() == "user_id"; col_name<&user::name>() == "nick"
auto q = db::sql::select()
             .column(db::sql::col<&user::id>("u"))       // "u"."user_id"
             .column(db::sql::col<&user::name>("u"))     // "u"."nick"
             .from("users", "u")
             .where(db::sql::eq(db::sql::col<&user::id>("u"), db::sql::val(1)))
             .group_by(db::sql::col<&user::name>("u"))   // GROUP BY "u"."nick"
             .order_by(db::sql::col<&user::id>("u"), true) // ORDER BY "u"."user_id" DESC
             .build();
```

- `col<&user::name>()` is unqualified; `col<&user::name>("u")` produces `"u"."nick"`. Both are just member-pointer overloads of `sql::col`, with no builder-specific API.
- Only public data-member pointers are accepted; unregistered types or undescribed members fail at compile time.

A full runnable version lives in `examples/db_dto_demo` (build with `-DHTTPLIB_ENABLED_EXAMPLES=ON` and `-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON`).
