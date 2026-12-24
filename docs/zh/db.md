# 数据库

> 返回 [README](../../README.md)

数据库核心模块（`session`、连接池、绑定、结果解析）始终编译，无需开关。按需启用后端：

```bash
# 只启用 SQLite
cmake .. -DHTTPLIB_ENABLED_DATABASE_SQLITE=ON
# 其它后端选项：HTTPLIB_ENABLED_DATABASE_MYSQL / HTTPLIB_ENABLED_DATABASE_ODBC
```

后端名：`"sqlite"`、`"mysql"`、`"odbc"`。未启用的后端未注册，`connect()`/`make_pool()` 会返回 `unknown_backend` 错误码。

SQLite 的 `sqlite3_*` 调用是同步 API，后端把连接绑定到共享 `net::thread_pool` 上的独立
strand，由该 strand 串行执行打开、prepare、绑定执行、`ping`、事务、语句 finalize 与关闭；
协程在调用方 executor 上恢复。因此慢查询或 `busy_timeout` 忙等待不会阻塞网络 io 线程。

```cpp
#include <httplib/db/runtime/session.hpp>
#include <httplib/db/config.hpp>
#include <httplib/db/sql/bind.hpp>
#include <httplib/db/value/into.hpp>
#include <httplib/db/retry.hpp>
#include <httplib/db/runtime/pool.hpp>

namespace db = httplib::db;

// 用后端名 + 连接串建立连接
auto sess = co_await db::session::connect(ex, "sqlite", "db=:memory:");
// MySQL："host=127.0.0.1 port=3306 user=root password=... db=main"
// 配置结构：db::mysql_config / db::sqlite_config / db::odbc_config，均含 to_connection_string()

co_await sess.query("CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, n INTEGER)");

// 命名参数绑定；NULL 用 nullptr / std::nullopt
// query() 每次 prepare/执行/close，不进入语句缓存；重复执行请用 sess.stmt(...)
co_await sess.query("INSERT INTO t VALUES (:id, :name, :n)",
                    db::bind("id", 1),
                    db::bind("name", std::string("alice")),
                    db::bind("n", 42));

// 读取行
auto r = co_await sess.query("SELECT id, name, n FROM t ORDER BY id");
for (std::size_t i = 0; i < r.row_count(); ++i) {
    auto id   = r[i].as_int64("id");     // std::optional
    auto name = r[i].as_string("name");
}

// 直接提取到变量（vector = 全部行，optional = 第一行，标量 = 第一行）
std::vector<std::string> names;
co_await sess.query("SELECT name FROM t ORDER BY id", db::into(names));

// 整行读取到结构体：用 BOOST_DESCRIBE 描述公有数据成员后，成员名默认就是列名
// （单行 / 全部行 / 第一行 / 固定数组 / 显式映射 / JSON 列 / 继承 —— 完整用法见下节
//  「把结果行读成结构体（DTO）」）
// #include <boost/describe/class.hpp>
struct User {
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
BOOST_DESCRIBE_STRUCT(User, (), (id, name, score))

auto rows = co_await sess.query("SELECT id, name, score FROM users ORDER BY id");
User one = rows[0].to<User>();                  // 单行

std::vector<User> users;                        // 全部行（动态数组）
co_await sess.query("SELECT id, name, score FROM users", db::into(users));

// 预编译语句（只有 stmt()/execute() 复用 session 的 LRU 缓存；query() 不缓存）
// bind() 设默认参数；execute(...) 里的 bind 只对本次执行有效
auto stmt = sess.stmt("INSERT INTO t VALUES (:id, :name, :n)");
co_await stmt.bind("id", 2).bind("name", "bob").bind("n", 7).execute();
co_await stmt.execute(db::bind("id", 3)); // 本次覆盖 id，name/n 仍用默认

// 可组合的 SQL 片段：文本与参数一起传递，join() 拼列表
// #include <httplib/db/sql/fragment.hpp>（文本 + 绑定）；条件/表达式另含 <httplib/db/sql/expr.hpp>
using namespace httplib::db::literals;
auto cond = db::fragment { "id = :id" }.bind("id", 1);
auto tail = " AND name = :name"_sql;
tail.bind("name", "alice");
auto q = "SELECT * FROM t WHERE "_sql + db::sql::join(" AND ", { cond, tail });

// render_params：把值集合渲染成逗号分隔的绑定片段（不含外层括号）；空集合返回空片段
// #include <httplib/db/sql/dsl.hpp>
auto id_params = db::sql::render_params(std::vector<int64_t> { 1, 2, 3 });
auto filtered = "SELECT * FROM t WHERE id IN ("_sql + id_params + ")";

// 条件只有 expr 一种类型：eq / in_ / is_null / like / and_ 都收、返回 db::sql::expr，
// 占位名在渲染期生成，可直接交给 where(expr) / having(expr)
auto c1 = db::sql::eq(std::string("NG"), db::identifier_parts{"state"});
auto c2 = db::sql::eq(std::string("OK"), db::identifier_parts{"state"});

// and_/or_：跳过空条件，多个条件加一层括号并用 AND / OR 连接
auto where = db::sql::and_({ c1, c2 }); // ({col} = :v AND {col} = :v)
auto same = c1 && c2;                   // 等价写法；也支持 c1 || c2、c1 && (c2 || c3)
// 注意：&& / || 是重载运算符，不短路，两侧都会求值

// in_：空集合生成 '1 = 0'，普通集合生成 '{col} IN (:v, :v, ...)'
auto in = db::sql::in_(std::vector<int64_t> { 1, 2, 3 }, db::identifier_parts{"id"});
auto in2 = db::sql::in_(std::vector<int64_t> { 4 }, db::identifier_parts{"t", "id"});

// 位运算：bit_and / bit_or / bit_xor / bit_not / shift_left / shift_right，
// 也可直接用运算符 a & b / a | b / a ^ b / ~a / a << n / a >> n
// bit_test(col, mask) 等价于 (col & mask) <> 0，常用于权限位判断
auto perms = db::sql::col(db::identifier_parts{"m", "perms"});
auto has_annotate = db::sql::bit_test(perms, 1);                  // ("m"."perms" & :v) <> :v
auto bits = (perms & 1) | (db::sql::val(2) << 1);                 // (("m"."perms" & :v) | (:v << :v))
// 方言差异由方言适配：SQLite 没有 ^，bit_xor 展开成 (a | b) - (a & b)；
// SQL Server 没有移位运算符，shift_left / shift_right 渲染为 LEFT_SHIFT / RIGHT_SHIFT（2022+）

// values_clause：批量 INSERT 的 VALUES 片段，行是 std::tuple，空集合返回空片段
// 每列用一个 identifier_parts 表示标识符段列表，列数必须与 tuple 大小一致
std::vector<std::tuple<int64_t, std::string>> rows { { 1, "a" }, { 2, "b" } };
auto values = db::sql::values_clause(
    rows, db::identifier_parts{"id"}, db::identifier_parts{"name"});
auto ins = "INSERT INTO t"_sql + values;
// 行是登记过的 DTO 时可直接 values_clause(dto_rows / dto)：列清单与绑定值由成员推导
// （别名、跳过 skip_insert、optional 空值落 NULL，与 insert_builder::values(dto / rows) 一致）
// auto dto_values = db::sql::values_clause(dto_rows);
// auto one_values = db::sql::values_clause(dto);   // 单条 DTO 等价于只含这一行的集合

// 语句组装器（SELECT / INSERT / UPDATE / DELETE）：build() 返回 statement，交给 session 执行
// #include <httplib/db/sql/builder.hpp>
// 可选：<httplib/db/sql/expr.hpp>（col/val/算术/CASE/标量子查询/函数/聚合）
// builder 保留结构化子句，方言由执行后端决定
// 表/列/别名走 {name} 占位按方言引用，值走 :name；分页在 sess.query 时按后端方言渲染
// 收 identifier_parts 的参数都能直接传点分字符串；另有几处简写：
//   select().columns("id", "name").from("t")      // 批量列
//   select().column(db::sql::star()).from("t")    // SELECT *
//   update("t").set("n", 1)                       // 自动 val
//   insert_into("t").values(rows, "id", "name")   // VALUES 的列名（tuple 行）
//   insert_into("t").values(dto_rows)             // 行是登记过的 DTO 时列名由成员推导
//   insert_into("t").values(dto)                  // 单条 DTO 直接插入
//   select().columns<user>("u")                   // DTO 推导列清单（可带表限定前缀）
//   select().where_eq(dto, db::sql::dto_null_mode::compare, "id", "tenant_id") // 精确等值（nullopt -> IS NULL）
//   select().where_eq(filter, db::sql::dto_null_mode::skip, "id", "tenant_id")    // 过滤式等值（跳过空 optional）
//   insert_into("t").values(dto).on_conflict_update(dto, "id") // 更新列 = 除冲突键外的 DTO 列
//   update("t").set(dto, db::sql::dto_null_mode::compare).where(...) // DTO 成员反射成 SET（nullopt -> NULL）
//   update("t").set(patch, db::sql::dto_null_mode::skip).where(...)  // PATCH：跳过空 optional 成员
std::optional<std::string> filter_name;
std::optional<int64_t> filter_min_id;
auto sel = db::sql::select()
               .column(db::identifier_parts{"id"})
               .column(db::identifier_parts{"name"})
               .from(db::identifier_parts{"t"})
               // 条件成立才追加；lambda 重载在条件为假时不会求值（可安全解引用 optional）
               .where_if(filter_name.has_value(),
                         [&] { return db::sql::eq(*filter_name, db::identifier_parts{"name"}); })
               .where_if(filter_min_id.has_value(),
                         [&] { return db::sql::cmp(db::sql::cmp_op::ge, *filter_min_id,
                                                   db::identifier_parts{"id"}); })
               .order_by(db::identifier_parts{"id"}, true)
               .limit(20)
               .offset(0)
               .build();
co_await sess.query(std::move(sel));   // 分页语法由会话后端在执行时渲染

// 聚合列用 expr；JOIN / GROUP BY / HAVING 也挂在 select_builder 上
auto agg = db::sql::select()
               .column(db::identifier_parts{"state"})
               .column(db::sql::count(), "n")
               .from(db::identifier_parts{"t"})
               .group_by(db::identifier_parts{"state"})
               .having(db::sql::cmp(db::sql::cmp_op::gt, db::sql::count(), db::sql::val(1)))
               .build();

// 结构化表达式：算术 / 位运算 / CASE / 标量子查询；执行时由同一方言递归渲染
auto total = db::sql::add(db::sql::col(db::identifier_parts{"qty"}),
                          db::sql::mul(db::sql::col(db::identifier_parts{"price"}),
                                       db::sql::val(2)));
auto size = db::sql::case_when(
    { { db::sql::cmp(db::sql::cmp_op::gt, db::sql::col(db::identifier_parts{"qty"}),
                     db::sql::val(10)),
        db::sql::val(std::string("big")) } },
    db::sql::val(std::string("small")));
auto n = db::sql::subquery(db::sql::select().column(db::sql::count())
                               .from(db::identifier_parts{"t"}).build());
auto expr_sel = db::sql::select()
                    .column(total, "total")
                    .column(size, "size")
                    .column(n, "n")
                    .from(db::identifier_parts{"items"})
                    .where(db::sql::eq(db::sql::col(db::identifier_parts{"id"}),
                                       db::sql::add(db::sql::val(1), db::sql::val(2))))
                    .build();

// 集合运算：union_ / union_all / intersect / except_ ...；整体可再排序 / 分页
auto all_ids = db::sql::compound(db::sql::select().column(db::identifier_parts{"id"})
                                     .from(db::identifier_parts{"t1"}).build())
                   .union_all(db::sql::select().column(db::identifier_parts{"id"})
                                  .from(db::identifier_parts{"t2"}).build())
                   .order_by(db::identifier_parts{"id"})
                   .build();

// session::render(statement)：只渲染不执行，便于日志 / EXPLAIN / 断言
auto sql_text = sess.render(all_ids);

// UPDATE / DELETE 复用同一 where_if，也支持 where_exists / where_in 与 order_by / limit
// （排序 / 限制属方言能力：MySQL 单表 DML 支持，标准 SQL / SQLite / SQL Server 执行时抛错）
// INSERT 接 values_clause，on_conflict_update 交给执行后端生成 upsert
auto del = db::sql::delete_from(db::identifier_parts{"t"})
               .where_if(true, db::sql::eq(1, db::identifier_parts{"id"}))
               .build();

// upsert：MySQL 生成 ON DUPLICATE KEY UPDATE，SQLite 生成 ON CONFLICT (target) DO UPDATE；
// SQL Server 生成 MERGE（要求结构化 VALUES + 显式冲突键，原始 VALUES 片段或缺冲突键会抛错）
// 显式冲突键可选：on_conflict_update(target, update)；只有 update 时交给后端隐含（MySQL 主键 / SQLite 任意唯一约束）
auto upsert = db::sql::insert_into(db::identifier_parts{"t"})
                  .values(values)
                  .on_conflict_update({ db::identifier_parts{"id"} }, { db::identifier_parts{"name"} })
                  .build();
co_await sess.query(std::move(upsert));

// DO NOTHING：SQLite 生成 ON CONFLICT DO NOTHING；MySQL 用 INSERT IGNORE 模拟；
// SQL Server 生成只含 WHEN NOT MATCHED THEN INSERT 的 MERGE
auto skip = db::sql::insert_into(db::identifier_parts{"t"})
                .values(values)
                .on_conflict_do_nothing({ db::identifier_parts{"id"} })
                .build();

// 结构化 VALUES（列清单 + 行值）与 RETURNING：方言可据此重排 VALUES / 生成 OUTPUT
// SQLite 支持 RETURNING；MySQL 不支持（执行时抛错）；
// SQL Server 生成 OUTPUT（INSERT/UPDATE 用 inserted，DELETE 用 deleted）
auto returning = db::sql::insert_into(db::identifier_parts{"t"})
                     .values(rows, db::identifier_parts{"id"}, db::identifier_parts{"name"})
                     .returning({ db::identifier_parts{"id"} })
                     .build();

// 子查询条件与行锁：子查询在执行时由同一方言递归编译
auto sub = db::sql::select()
               .column(db::identifier_parts{"id"})
               .from(db::identifier_parts{"u"})
               .build();
auto exists = db::sql::select()
                  .column(db::identifier_parts{"id"})
                  .from(db::identifier_parts{"t"})
                  .where_exists(sub)                                    // 还有 where_not_exists / where_in / where_not_in
                  .for_update(false, true)                              // FOR UPDATE SKIP LOCKED；SQLite 不支持
                  .build();
// SQL Server 把行锁渲染成 FROM / JOIN 表来源上的表提示：
// FOR UPDATE -> WITH (UPDLOCK, ROWLOCK)，FOR SHARE -> WITH (HOLDLOCK, ROWLOCK)，
// FOR UPDATE + SKIP LOCKED 追加 READPAST；NOWAIT 与 FOR SHARE + SKIP LOCKED 无合法对应
// （HOLDLOCK 等价 SERIALIZABLE，不允许 READPAST），编译时抛 std::invalid_argument

// 派生表：from(statement, alias) / join(type, statement, alias, on)，子查询同样递归编译
auto counts = db::sql::select()
                  .column(db::identifier_parts{"user_id"})
                  .column(db::sql::count(), "n")
                  .from(db::identifier_parts{"orders"})
                  .group_by(db::identifier_parts{"user_id"})
                  .build();
auto derived = db::sql::select()
                   .column(db::identifier_parts{"u", "id"})
                   .column(db::identifier_parts{"r", "n"})
                   .from(db::identifier_parts{"users"}, "u")
                   .join(db::join_type::left, counts, "r",
                         db::sql::eq(db::sql::col(db::identifier_parts{"u", "id"}),
                                     db::sql::col(db::identifier_parts{"r", "user_id"})))
                   .build();

// WITH [RECURSIVE]：cte(name[, columns], query) 交给四个 builder 的 with()/with_recursive()
auto cte = db::sql::cte("recent", sub);
auto with = db::sql::select()
                .column(db::identifier_parts{"id"})
                .from(db::identifier_parts{"recent"})
                .with(cte)
                .build();

// INSERT ... SELECT：列清单与 from_select 共用一份 columns；列名可直接传字符串
auto archive = db::sql::insert_into(db::identifier_parts{"archive"})
                   .columns("id")
                   .from_select(std::move(sub))
                   .build();

// 多表 DML：标准形态 `UPDATE ... FROM` / `DELETE ... USING`；MySQL 的 UPDATE 用逗号列表，
// SQL Server UPDATE 渲染 `UPDATE x ... FROM t AS x, ...`、DELETE 渲染 `DELETE x FROM ...`；
// MySQL 的多表 DELETE 暂不支持，编译时抛错
auto multi_upd = db::sql::update(db::identifier_parts{"t"})
                     .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                     .from(db::identifier_parts{"u"}, "u")
                     .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                        db::sql::col(db::identifier_parts{"u", "id"})))
                     .build();
auto multi_del = db::sql::delete_from(db::identifier_parts{"t"})
                     .using_(db::identifier_parts{"u"}, "u")
                     .where(db::sql::eq(db::sql::col(db::identifier_parts{"t", "id"}),
                                        db::sql::col(db::identifier_parts{"u", "id"})))
                     .build();

// upsert 的 SET 是结构化赋值，可引用“本次插入值”并参与运算：
// incoming(col) 由方言渲染成 excluded.col / new.col，列清单写法只是它的便捷形式。
// 已有行用 col：MySQL ON DUPLICATE KEY UPDATE / SQL Server MERGE 的更新表达式里，
// 单段 col(...) 会自动限定为目标表列（如 t.n），避免与 new / source 的同名列歧义；
// 已带限定的 col("u.n") 保持原样；子查询内部与 raw / wrap(fragment) 不做改写。
auto counter = db::sql::insert_into(db::identifier_parts{"t"})
                   .values(values)
                   .on_conflict_set({ db::sql::assign(
                       db::identifier_parts{"n"},
                       db::sql::add(db::sql::incoming(db::identifier_parts{"n"}), db::sql::val(1))) })
                   .build();

// DML 目标表可带别名。SQL Server 会把 UPDATE / DELETE 别名改写成
// `UPDATE x ... FROM t AS x` / `DELETE x FROM t AS x` 形态（与多表 DML 共用）
auto aliased = db::sql::update(db::identifier_parts{"t"}, "x")
                   .set(db::sql::assign(db::identifier_parts{"n"}, db::sql::val(1)))
                   .where(db::sql::eq(db::sql::col(db::identifier_parts{"x", "id"}), db::sql::val(7)))
                   .build();

// 表达式版 IN / BETWEEN：收表达式而非仅值，可放函数、列或子表达式；空 IN 退化成恒假 / 恒真
auto ranged = db::sql::select()
                  .column(db::identifier_parts{"id"})
                  .from(db::identifier_parts{"t"})
                  .where(db::sql::in_(db::sql::func("LOWER", { db::sql::col(db::identifier_parts{"name"}) }),
                                      { db::sql::val("a"), db::sql::val("b") }))
                  .where(db::sql::between(db::sql::col(db::identifier_parts{"n"}),
                                          db::sql::val(1), db::sql::val(9)))   // 还有 not_in / not_between
                  .build();

// 注意：同一条 statement / cte / fragment 实例在一次编译中只能出现一次（标识符占位名须唯一）。
// 上面 sub 分别用于三条独立语句，没问题；若要在同一查询里多处嵌入同一段子查询，
// 请分别 build() 出多份（拷贝 statement 不会换名，仍会撞）。

// 执行前按后端词法规则解析占位符：缺参数会抛错，多余的命名参数忽略（不访问数据库）
co_await sess.query(q);                         // 文本与绑定值一起生效

auto s2 = sess.stmt(std::move(q));              // 右值重载接管片段，避免拷贝
co_await s2.execute();

// 表名/列名用 {name} 占位：bind_ident(parts) / bind_ident(name, parts) 登记，由后端按方言引用后内联（不进入参数）
// 值占位符 :name 与标识符占位符 {name} 词法隔离，可同时使用；标识符同样区分命名/位置两种形式
// 标识符段在登记时校验：只含字母/数字/下划线且首字符非数字；非法输入抛 db::error::invalid_identifier
// bind_ident 只接 identifier_parts；段列表直接写 db::identifier_parts{"a", "b"}
co_await sess.query("SELECT {col} FROM {tbl} WHERE id = :id",
                    db::bind_ident("col", db::identifier_parts{"name"}),
                    db::bind_ident("tbl", db::identifier_parts{"t"}),
                    db::bind("id", 1));
// 事务
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (3, 'carol', 9)");
});

// 重试是调用点的显式选择（默认不重试）：单条语句把 retry_policy 放进变参
co_await sess.query("UPDATE t SET n = :n WHERE id = :id",
                    db::bind("n", 10), db::bind("id", 3),
                    db::retry_deadlock());

// 事务级重试：失败后回滚并整段重跑回调（回调必须可重复执行）
co_await sess.with_transaction([](db::session& s) -> net::awaitable<void> {
    co_await s.query("INSERT INTO t VALUES (4, 'dave', 1)");
}, db::retry_deadlock());

// 连接池（借出 session；句柄析构时归还）
db::pool_params p;
p.min_connections = 2;
p.max_connections = 8;
auto pool = std::make_shared<db::connection_pool>(
    db::make_pool(ex, "sqlite", "db=app.db", p));
auto handle = co_await pool->async_acquire();
co_await handle->query("SELECT 1");
```

`sess.set_query_logger(cb)` 会为每条语句收到一个 `db::query_log_entry`（SQL、耗时、影响行数等），可用于慢查询统计与审计。

**重试默认关闭，且只在调用点声明**：`db::retry_deadlock()` 只重试死锁 / 序列化失败（MySQL 1213、SQL Server 1205、SQLSTATE 40001、SQLite BUSY），`db::retry_transient()` 额外重试连接断开（at-least-once，语句可能被重复执行），`retry_policy` 可配 `max_attempts` / 退避 / 总耗时预算 / `observer`。事务内不要给单条语句加重试（会抛 `error::invalid_retry_scope`），要重跑请用 `with_transaction(f, db::retry_deadlock())`；多语句文本 SQL 永不重跑，COMMIT 阶段断连会抛 `error::outcome_unknown` 且不自动重试。

错误以 `db::db_exception` 抛出，其中携带 `boost::system::error_code`；死锁、锁等待超时、连接断开、提交结果未知分别归一化为 `db::error::deadlock` / `lock_timeout` / `connection_lost` / `outcome_unknown`。

## 把结果行读成结构体（DTO）

用 `HTTPLIB_DTO` 一行完成「描述公有数据成员 + 登记类型」后，**成员名默认就是列名**，无需手写 `db::map_columns(...)`。整块 DTO 映射只有 3 个宏：

| 宏 | 作用 | 写在哪 |
| --- | --- | --- |
| `HTTPLIB_DTO(类型, 基类列表, 成员列表)` | 描述 + 登记（数据库与 JSON 共用） | 类型所在命名空间 |
| `HTTPLIB_DTO_ALIAS(类型, 成员, "名字"[, 作用域])` | 别名（可选；不写作用域时数据库列名、JSON 字段名、query key 共用，写了只覆盖该作用域） | 类型所在命名空间（与 `HTTPLIB_DTO` 同一位置） |
| `HTTPLIB_DTO_COLUMN(类型, 成员, 标志)` | 列参与标志（可选；让成员跳过 insert / update / select 中的部分操作） | 类型所在命名空间（与 `HTTPLIB_DTO` 同一位置） |

```cpp
#include <httplib/db.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;   // 可为 NULL 的列用 optional
};
// 等价于 BOOST_DESCRIBE_STRUCT(user, (), (id, name, score)) + 登记；
// 漏写登记时 row::to / db::into 编译期报错
HTTPLIB_DTO(user, (), (id, name, score))
```

成员类型必须是 `row::get` 支持的标量 / 枚举 / 文本 / 时间 / `boost::json::value`；成员本身不能是另一个结构体（JSON 列怎么解释见下文，由调用方用 Boost.JSON 自行处理）。枚举成员需先用 `HTTPLIB_ENUM(枚举类型, 枚举值列表)`（类内嵌套枚举用 `HTTPLIB_NESTED_ENUM`，写在枚举所在命名空间 / 类定义内）描述，且描述在所有使用该 DTO 的翻译单元可见；直接写 `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM`（或 `BOOST_DEFINE_ENUM*`）不会被 httplib 登记，会被编译期拒绝；可选地用 `HTTPLIB_ENUM_ALIAS(枚举类型, 枚举值, "别名"[, 作用域])` 给枚举值绑定文本别名（例如数据库存 `active` 而 C++ 枚举名是 `Active`；不写作用域时三个适配器共用，写 `httplib::dto::db` 只覆盖数据库）。数据库侧按**文本名**（TEXT / VARCHAR）读写：写出用别名（无别名用枚举名），没匹配到描述的枚举值退回底层整数文本；读取同时接受别名与原枚举名（别名优先，未知名字抛 `type_mismatch`）。也可用 `HTTPLIB_ENUM_NUMERIC(枚举类型[, 作用域])` 把该作用域切换成数字模式：整型列按底层整数读写（写出绑定有符号/无符号整数，读取只接受已描述枚举值对应的整数，未知数值抛 `type_mismatch`），同作用域下与文本别名互斥（编译期拒绝）。`row::get<T>` / `db::into` 对描述过的枚举同样适用。

这些映射（`row::to`、`db::into`、`dto_columns` / `make_values` 与各 builder 的 DTO 形态）的成员展开、列名解析、表名解析与数据库作用域枚举转换都收在 `httplib/db/conversion.hpp`（数据库公共头中只有它直接读取 `httplib::dto::db` 作用域）；列参与标志的声明机制在共享的 `httplib/dto/column.hpp`、数据库侧标志与判定在 `httplib/db/column.hpp`：「可按成员映射的类型」概念是 `db::dto_row`。

### 单行：`row::to`

```cpp
db::result res = co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 1));

user u = res[0].to<user>();                     // 成员名 = 列名

// 列名与成员名不一致时显式映射
user u2 = res[0].to<user>(db::map_columns(
    db::map_column<&user::id>("user_id"),
    db::map_column<&user::name>("nick"),
    db::map_column<&user::score>("points")));
```

### 批量：`db::into`

| 目标变量 | 写法 | 读取内容 |
| --- | --- | --- |
| `std::vector<T>` | `db::into(v)` | 全部行（先 `clear` 再填） |
| `std::optional<T>` | `db::into(v)` | 第一行 |
| `T`（裸对象） | `db::into(v)` | 第一行 |
| `std::array<T, N>` | `db::into(v)` | 最多 N 行 |
| `T[N]`（C 数组） | `db::into(v)` | 最多 N 行 |

```cpp
std::vector<user> users;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(users));

std::optional<user> one;
co_await sess.query("SELECT id, name, score FROM users WHERE id = :id", db::bind("id", 2), db::into(one));

user bare;
co_await sess.query("SELECT id, name, score FROM users LIMIT 1", db::into(bare));

std::array<user, 100> page;                     // 分页取固定条数
co_await sess.query("SELECT id, name, score FROM users LIMIT 100", db::into(page));

user top3[3];                                   // C 数组同样可用
co_await sess.query("SELECT id, name, score FROM users LIMIT 3", db::into(top3));

// 多个提取器共用一次遍历
std::optional<user> first;
std::vector<user> all;
co_await sess.query("SELECT id, name, score FROM users ORDER BY id", db::into(first), db::into(all));
```

显式映射整批读取：

```cpp
std::vector<user> users;
co_await sess.query("SELECT user_id, nick, points FROM users",
                    db::into(users, db::map_columns(db::map_column<&user::id>("user_id"),
                                                    db::map_column<&user::name>("nick"),
                                                    db::map_column<&user::score>("points"))));
```

### 单列读取

列寻址有三种写法，只用于单列提取器（DTO 整行版本不接受列名 / 下标参数）：

```cpp
std::vector<int64_t> ids;
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, "id")); // 列名
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids, 0));    // 列下标
co_await sess.query("SELECT id FROM users ORDER BY id", db::into(ids));       // 按声明顺序取第 0 列

std::optional<std::string> name;
co_await sess.query("SELECT name FROM users WHERE id = 1", db::into(name, "name"));
```

### JSON 列：交给 Boost.JSON

数据库层只把列当值读出，不解释 JSON 内容。需要结构体时自己转：

```cpp
// 读：列 -> boost::json::value -> 结构体（同一套 BOOST_DESCRIBE）
auto jv = res[0].get<boost::json::value>("data"); // std::optional；NULL -> nullopt
if (jv)
{
    user u = boost::json::value_to<user>(*jv);    // 或用 try_value_to 拿 result，不抛异常
}

// 批量：逐行对同一列 value_to
for (std::size_t i = 0; i < res.row_count(); ++i)
{
    if (auto v = res[i].get<boost::json::value>("data"))
    {
        auto u = boost::json::value_to<user>(*v);
    }
}

// 写：db::bind(boost::json::value_from(u))
co_await sess.query("INSERT INTO t(data) VALUES (:d)", db::bind("d", boost::json::value_from(u)));
```

`row::as_json(size_t)` / `as_json(name)` 与 `get<boost::json::value>` 等价。需要字段名别名时改用 `httplib::json::value_from` / `value_to<T>`（见「JSON 工具」）。

### 继承成员

基类也用 `HTTPLIB_DTO` 描述（并在派生里列出基类），基类公有成员自动纳入映射：

```cpp
struct base { int64_t id = 0; std::string name; };
HTTPLIB_DTO(base, (), (id, name))

struct derived : base { double score = 0.0; };
HTTPLIB_DTO(derived, (base), (score))

auto d = res[0].to<derived>();   // id / name / score 全部自动映射
```

### 字段别名（`HTTPLIB_DTO_ALIAS`）

如果数据库列名与成员名不一致，除了在每个调用点写 `db::map_columns(...)`，还可以用 `HTTPLIB_DTO_ALIAS` **给成员绑定一次别名**，之后 `row::to<T>()` / `db::into(...)` 都自动使用它。

别名可以**按作用域分别绑定**：数据库列名、JSON 字段名、query key 各叫各的，用第四个参数选作用域。

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
};
// 描述 + 登记一行；漏写登记即编译错误
HTTPLIB_DTO(user, (), (id, name, score))

// 不写作用域 = 通用别名，数据库、JSON、query 共用
HTTPLIB_DTO_ALIAS(user, name, "nick")

// 只在某个作用域另叫一个名字
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)    // 数据库列
HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)   // JSON 字段
HTTPLIB_DTO_ALIAS(user, id, "uid", httplib::dto::query)     // query / 表单 key

// 取名顺序：该作用域的别名 > 通用别名 > 成员名
user u = res[0].to<user>();                     // id 读 user_id，name 读 nick，score 读 score
auto jv = httplib::json::value_from(u);         // id 写 userId，name 写 nick
auto q = httplib::query::from<user>(params);    // id 读 uid，name 读 nick
```

数据库侧只认 `httplib::dto::db` 作用域（该成员没绑就回退通用别名，再回退成员名），所以 JSON 或 query 的别名不会漏进来改列名。

规则与边界：

- `HTTPLIB_DTO(类型, 基类列表, 成员列表)` 展开为 `BOOST_DESCRIBE_STRUCT` + 登记，**必须写在该类型所在的命名空间里**（全局类型就写在全局作用域）。类里只能用 `BOOST_DESCRIBE_CLASS` 描述时，改用 `HTTPLIB_DTO_REGISTER(类型)` 单独登记。数据库与 JSON **共用这一份登记**。
- `HTTPLIB_DTO_ALIAS(类型, 成员, "名字"[, 作用域])` 展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载（靠 ADL 与成员指针绑定），**和 `HTTPLIB_DTO` 一样写在类型所在命名空间、紧跟类型定义**。写在别的作用域（例如全局作用域）对 ADL 不可见，宏里的 `static_assert` 会直接拦下，不会静默回退成员名。名字须为字符串字面量，未绑定的成员继续用成员名。
- 作用是**只覆盖该场景**：同一个成员可以写多条（通用一条 + 需要另叫的作用域各一条），同一作用域写两次是重复定义（编译错误）。某个查询确实需要另一套数据库列名时，仍用显式 `db::map_columns(...)` 覆盖那一次。
- 登记必须出现在**所有会用到 `row::to<T>()` / `db::into(...)` / `value_from` / `value_to` 的翻译单元都可见的头文件**里（通常就是类型声明处）。漏写时**编译期 `static_assert` 报错**，不会静默回退成员名——这条 ODR 保护把「别名只在部分 TU 可见」从静默未定义行为变成编译错误。显式 `db::map_columns(...)` 不按成员名推导，**不需要**登记。
- 列名优先级：显式 `db::map_columns(...)` > 该作用域的 `HTTPLIB_DTO_ALIAS` > 通用 `HTTPLIB_DTO_ALIAS` > 成员名。
- 重名检查**按作用域分开**：别名不能与同层其它成员在同一作用域下的名字（别名或成员名）重名（两个成员会解析到同一列/同一键），否则**编译期报错，诊断里会带出冲突的成员**。只在 JSON 作用域撞名的别名不会影响数据库与 query。
- 别名以「声明该成员的类 + 成员指针 + 作用域」为键：基类的别名自动作用于派生类型；派生类型**不能**在同一个作用域里给继承来的成员换别名（同一个键，再写一次是重复定义），但可以补一个基类没绑过的作用域别名。

### DTO 反射 SQL 入口总览（`sql/reflect.hpp`）

按 DTO 推导的 SQL 公共入口统一声明在 `httplib/db/sql/reflect.hpp`：包含它即可使用下表全部能力（`httplib/db.hpp` 与各 builder 头也会带出）。元数据声明在 `httplib/dto/*.hpp` 与 `httplib/db/{column,key,table}.hpp`，读取统一经 `httplib/db/conversion.hpp`；通用 `sql/expr/*` 与 `sql/dsl.hpp` 不依赖 DTO 元数据（只含它们时只有 tuple / 手写入口，不出现 DTO 重载）。

| 类别 | 入口 |
| --- | --- |
| 名称解析（编译期，返回 `std::string_view`） | `sql::col_name<&T::m>()`、`sql::table_name<T>()` |
| 成员指针列引用 | `sql::col<&T::m>([qualifier])` → `sql::expr` |
| 列 / 值推导 | `sql::dto_columns<T>(op)`、`sql::dto_key_columns<T>()`、`sql::make_values(dto / dto_rows)`、`sql::values_clause(dto / dto_rows)` |
| 赋值 / 条件 | `sql::dto_assign(dto, mode)`、`sql::dto_eq(dto, mode, cols...)`、`sql::dto_key_eq(dto)`、`sql::dto_null_mode` |
| Builder 列 / 值 | `select_builder::columns<T>()`、`returning<T>()`、`insert_builder::values(dto / rows)`、`update_builder::set(dto, mode)` |
| Builder 条件 / 冲突键 | `where_eq(...)`、`where_key(...)`、`on_conflict_update(dto[, target...])`、`on_conflict_do_nothing(dto)`、`on_conflict_set(span<expr const>)` |
| 表名入口 | `select_builder::from<T>(alias)`、`select_builder::join<T>(type, alias, on)`、`select_builder::join_using<T>(type, alias, cols)`、`sql::insert_into<T>()`、`sql::update<T>(alias)`、`sql::delete_from<T>(alias)`、`delete_builder::using_<T>(alias)` |

命名约定：名称解析统一为 `xxx_name<...>()`（编译期、`noexcept`，缺失 / 写错由 `static_assert` 报错）；自由函数形式的 DTO 反射构造带 `dto_` 前缀；builder 方法按 SQL 子句 / 动词命名，不加 `dto_` 前缀。

### 列参与标志（`HTTPLIB_DTO_COLUMN`）

有些列并不属于所有操作：自增主键 / 有数据库默认值的列不该进 INSERT，不可变列不该进 UPDATE，敏感列或大列不该被 SELECT 读回。`HTTPLIB_DTO_COLUMN` 把这些偏好**声明在成员上**（与 `HTTPLIB_DTO_ALIAS` 一样写在类型所在命名空间），之后按 DTO 推导的入口自动遵守，不需要在每个调用点重复列白名单。

```cpp
struct user
{
    int64_t id = 0;               // 三项都参与（未声明）
    std::string secret;           // 不参与 SELECT / RETURNING / 整行读入
    std::string created_at;       // 由数据库生成，不参与 INSERT / UPDATE
    std::optional<int64_t> rev;   // 乐观锁版本号，不参与 UPDATE
};
HTTPLIB_DTO(user, (), (id, secret, created_at, rev))
HTTPLIB_DTO_COLUMN(user, secret, httplib::db::skip_select)
HTTPLIB_DTO_COLUMN(user, created_at, httplib::db::skip_insert | httplib::db::skip_update)
HTTPLIB_DTO_COLUMN(user, rev, httplib::db::skip_update)

// INSERT 列：id, secret, rev（created_at 被 skip_insert 跳过）
co_await sess.query(db::sql::insert_into("users").values(u).returning<user>());
// RETURNING 列：id, created_at, rev（secret 被 skip_select 跳过）

// UPDATE SET 列：id, secret（created_at / rev 被 skip_update 跳过）
co_await sess.query(db::sql::update("users").set(u, db::sql::dto_null_mode::compare));

// SELECT 列与整行读入只处理 id, created_at, rev；secret 保留默认值
co_await sess.query(db::sql::select().columns<user>().from("users"), db::into(u));
```

| 标志 | 跳过的入口 |
| --- | --- |
| `httplib::db::skip_insert` | `insert_builder::values(dto / rows)`、`insert_builder::columns<T>()`、`sql::dto_columns<T>(db::column_operation::insert)` / `make_values` |
| `httplib::db::skip_update` | `update_builder::set(dto, mode)`、`sql::dto_assign(dto, mode)`、`insert_builder::on_conflict_update(dto[, target...])` 推导出的更新列、`dto_columns<T>(db::column_operation::update)` |
| `httplib::db::skip_select` | `select_builder::columns<T>()`、三类 DML builder 的 `returning<T>()`、`row::to<T>()`、`db::into(...)` 整行读取、`dto_columns<T>(db::column_operation::select)` |

- 三个标志都是 `httplib::db::column` 位值，可用 `|` 组合；未声明的成员三项都参与。
- 读侧（`row::to<T>()` / `db::into(...)`）跳过 `skip_select` 成员：结果集**无需**包含该列，对应成员保留 `T{}` 的默认值。
- 某操作下所有成员都被跳过时抛 `std::invalid_argument`（避免生成空的 INSERT / SET / SELECT 列清单）。
- 宏靠 ADL 与成员指针绑定，**写错命名空间会由宏内 `static_assert` 直接拦下**；基类的声明对派生类型同样生效。同一成员写两次是重复定义。必须先用 `HTTPLIB_DTO` 登记。
- 标志按适配器分作用域：数据库标志（`httplib::db::column`）只影响数据库侧，JSON / query 各有自己的 `httplib::json::column`（`skip_read` / `skip_write`）与 `httplib::query::column`（`skip_read` / `skip_write`），同一成员可分别声明；`where_eq(dto, mode, cols...)` / `sql::dto_eq(dto, mode, cols...)` 的列由调用方显式指定，不受数据库标志影响（仍可引用被 `skip_select` 的列）。

### 表名解析与可选别名（`HTTPLIB_DTO_TABLE`）

DTO 类型的默认表名就是**类名**（由 `HTTPLIB_DTO` / `HTTPLIB_DTO_REGISTER` 在登记时记录，去掉命名空间前缀，例如 `app::user` → `user`），不需要额外声明。只有类名不是想要的表名时（复数表名、schema 限定名等）才用可选的 `HTTPLIB_DTO_TABLE(TYPE, "table")` 覆盖别名（与成员别名 / 列参与标志 / 键一样写在类型所在命名空间，类型须先用 `HTTPLIB_DTO` 登记）。`db::sql::table_name<T>()` 返回解析后的表名（可含点号表示 schema 限定名），各 builder 也提供按类型的入口，省去在调用点重复表名字符串：

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
};
HTTPLIB_DTO(user, (), (id, name))

static_assert(db::sql::table_name<user>() == "user");           // 默认：类名

// 可选：类名不是想要的表名时覆盖（可含 schema）
// HTTPLIB_DTO_TABLE(user, "app.users")

co_await sess.query(db::sql::select().columns<user>().from<user>());       // SELECT ... FROM "user"
co_await sess.query(db::sql::insert_into<user>().values(u));              // INSERT INTO "user" ...
co_await sess.query(db::sql::update<user>().set("name", "bob"));          // UPDATE "user" SET ...
co_await sess.query(db::sql::delete_from<user>().where_key(u));           // DELETE FROM "user" ...
```

- `select_builder::from<T>(alias)` / `sql::insert_into<T>()` / `sql::update<T>(alias)` / `sql::delete_from<T>(alias)` 直接取 `table_name<T>()`（默认类名，写了别名则用别名）；带 `alias` 时生成 `AS alias`。显式传表名的同名重载保持不变，可用于临时指定其他表名。
- JOIN / USING 同样提供 DTO 表名重载：`select_builder::join<T>(join_type, alias, on)`（`on` 可为 `fragment` 或 `sql::expr`）、`select_builder::join_using<T>(join_type, alias, columns)`，以及 `delete_builder::using_<T>(alias)`；生成规则与显式表名重载一致。
- `sql::table_name<T>()` 对未登记类型是编译期 `static_assert` 报错（不会生成空表名语句）；点分表名按 schema 段拆分，与非类型入口的 `identifier_parts` 规则一致。

### 键元数据（`HTTPLIB_DTO_KEY`）

主键 / 唯一键列用独立宏 `HTTPLIB_DTO_KEY(TYPE, MEMBER)` 声明在成员上（与 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_COLUMN` 一样写在类型所在命名空间，类型须先用 `HTTPLIB_DTO` 登记）。声明一次后，`where_key(dto)` 与默认 upsert 冲突目标共用同一份键元数据，不必在每个调用点重复抄键列名：

```cpp
struct user
{
    int64_t id = 0;
    int64_t tenant_id = 0;
    std::string name;
};
HTTPLIB_DTO(user, (), (id, tenant_id, name))
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)
HTTPLIB_DTO_KEY(user, id)          // 复合键按声明顺序
HTTPLIB_DTO_KEY(user, tenant_id)

// WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::select().columns<user>().from("users").where_key(u));

// UPDATE ... WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::update("users").set("name", "bob").where_key(u));

// DELETE ... WHERE ("user_id" = ? AND "tenant_id" = ?)
co_await sess.query(db::sql::delete_from("users").where_key(u));

// 冲突目标自动取键列 user_id, tenant_id；更新列只剩 name
co_await sess.query(db::sql::insert_into("users").values(u).on_conflict_update(u));
```

- `select_builder` / `update_builder` / `delete_builder` 都提供 `where_key(dto)`；自由函数 `db::sql::dto_key_eq(dto)` 返回同样的 `sql::expr`（可用于 JOIN ON 等表达式位置），多个键按声明顺序以 AND 合并。键列名遵循整行映射的 `httplib::dto::db` 作用域别名规则，且不受 `HTTPLIB_DTO_COLUMN` skip 标志影响。
- 公开键列清单 `db::sql::dto_key_columns<T>()` 返回 `std::vector<identifier_parts>`（按声明顺序、db 作用域别名解析）；供需要自行拼装冲突目标或排序键列的场景复用同一份元数据。
- 没有声明任何键、键成员类型不可绑定，或键成员是 `std::optional` 且为 `nullopt` 时，`where_key` / `dto_key_eq` 抛 `std::invalid_argument`（键不能匹配 NULL，也不会静默放宽成无条件语句）；`dto_key_columns<T>()` 在无键声明时同样抛 `std::invalid_argument`。
- `insert_builder::on_conflict_update(dto)` 无显式目标时直接取键成员作冲突目标；没有键声明时抛 `std::invalid_argument`。显式 `on_conflict_update(dto, target...)` 仍可用，用于覆盖目标或 DTO 没有键元数据的场景。
- `insert_builder::on_conflict_do_nothing(dto)` 同样由 `HTTPLIB_DTO_KEY` 推导冲突键；没有键声明时抛 `std::invalid_argument`。
- 宏靠 ADL 与成员指针绑定，写错命名空间由宏内 `static_assert` 拦下；基类的键声明对派生类型生效，同一成员写两次是重复定义。

### 语义与边界

| 情况 | 行为 |
| --- | --- |
| 成员是 `std::optional<U>`，列为 NULL | → `nullopt` |
| 成员是普通 `U`，列为 NULL | 保留 `T{}` 的默认值，不覆盖 |
| 成员声明了 `skip_select` | 不读取、保留 `T{}` 默认值，结果集无需该列 |
| 某操作下全部成员都被跳过 | `std::invalid_argument` |
| 成员名在结果集里找不到 | `db_exception`，`error::column_not_found`（空结果也会报，列号在 resolve 阶段解析） |
| 数组容量不够（行数 > N） | `db_exception`，`error::too_many_rows`（不静默截断），前 N 行已写入 |
| 数组行数 < N | 剩余元素保持原值 |
| 空结果 + `vector<T>` | 先 `clear()`，得到空 vector |
| 空结果 + `optional<T>` / 裸 `T` / 数组 | 保持调用前的值（不置 `nullopt`） |
| 单列 `vector<T>` / 裸 `T` 遇到 NULL | 抛 `error::null_value` |
| 单列 `optional<T>` 遇到 NULL | → `nullopt` |
| DTO 成员类型不受支持 | 编译期 `static_assert`，不是运行期错误 |

### 写回：反射插入（`insert_builder::values(rows)`）

同一份 `HTTPLIB_DTO` 登记也用于批量 INSERT：行是登记过的结构体时，`values(rows)`（单参数）**按成员顺序推导列清单**——成员名即列名，`httplib::dto::db` 作用域的别名优先。省去手写 `std::tuple` 行类型、`values(rows, "c1", "c2", ...)` 列清单和 `emplace_back` 顺序三份重复。

```cpp
struct item
{
    int64_t task_id = 0;
    int64_t image_id = 0;
    std::optional<boost::json::value> roi; // 空值落 SQL NULL
    std::string content;
};
HTTPLIB_DTO(item, (), (task_id, image_id, roi, content))

std::vector<item> rows {
    { 1, 100, boost::json::parse(R"({"x":1})"), "a" },
    { 1, 101, std::nullopt, "b" },
};
// 列名由成员推导：task_id, image_id, roi, content；无需再传列清单
auto ins = db::sql::insert_into(db::identifier_parts{"annotation_roi"}).values(rows).build();
co_await sess.query(ins);

// 单条 DTO 直接插入；RETURNING 列清单同样可由 DTO 推导
item one { 1, 102, std::nullopt, "c" };
auto one_ins = db::sql::insert_into("annotation_roi").values(one).returning<item>().build();
```

- 行类型须先用 `HTTPLIB_DTO`（或 `HTTPLIB_DTO_REGISTER`）登记，否则 `values(rows)` 不参与重载、编译期报错。这与读侧是同一条 ODR 保护。
- 成员名须唯一；`HTTPLIB_DTO_ALIAS` 的别名（数据库侧只看 `httplib::dto::db` 作用域）也参与唯一性检查，冲突时编译期报错。
- 声明了 `httplib::db::skip_insert` 的成员（见 `HTTPLIB_DTO_COLUMN`）不进入 INSERT 列清单与 VALUES（`values(dto / rows)` 与 `columns<T>()` 一致）；全部成员都被跳过时抛 `std::invalid_argument`。
- `std::optional<U>` 的 `nullopt` → SQL NULL；`boost::json::value` → 序列化为文本，与读侧 JSON 列一致。
- 单条 `values(dto)` 等价于只含这一行的集合，列清单与值均按成员推导。
- 不经过 builder 时，`sql::values_clause(dto / dto_rows)` 与 `sql::make_values(dto / dto_rows)`（在 `sql/reflect.hpp`）同样由成员推导（列清单、别名、`skip_insert` 与空值规则同上），可直接拼接或传给 `insert_builder::values(fragment)`；单条 DTO 等价于只含这一行的集合。
- `insert_builder::columns<T>()` 走 `skip_insert` 子集，三类 DML builder 的 `returning<T>()` 与 `select_builder::columns<T>()` 走 `skip_select` 子集；它们复用同一份 DTO 列顺序 / 别名（`select_builder::columns<T>("u")` 还可生成 `u.col` 限定列）。
- 与 `from_select` / `on_conflict_*` 可以组合；`on_conflict_update(dto, target...)` / `on_conflict_do_nothing(dto)` 可直接按 DTO 推导冲突键与更新列（见下），需要计算赋值时可用 `on_conflict_set({...})` 手写表达式（例如 `on_conflict_set({ sql::assign("id", sql::func("LAST_INSERT_ID", sql::col("id"))) })`），或直接把 `sql::dto_assign(dto, mode)` 的动态赋值列表传给 `on_conflict_set(span)`。
- 仍要手写列名的场景（联表别名、部分列、同一成员在不同查询里叫不同名字）继续用 tuple 版 `values(rows, cols...)` 或显式 `columns(...)` + `values(fragment)`；`columns("a", "b")` 与 `columns({ "a", "b" })` 等价，DTO 版不取代它们。

### 写回：反射更新（`update_builder::set(dto, mode)`）

同一份 `HTTPLIB_DTO` 登记也用于 UPDATE：把登记过的结构体传给 `update_builder::set(dto, mode)`，每个参与 UPDATE 的描述成员（跳过声明了 `httplib::db::skip_update` 的成员）生成一个 `{col} = :param` 赋值，列名取 `httplib::dto::db` 作用域的别名（无别名用成员名），避免手写逐列 `set("col", v)`。`mode` 必须显式传入 `db::sql::dto_null_mode`：

- `compare`：整行写回语义；`std::optional<U>` 有值生成 `{col} = ?`，`nullopt` 写 SQL NULL（与 insert 的 `values(rows)` 一致）。
- `skip`：PATCH 语义；`std::optional<U>` 为 `nullopt` 时跳过该列（不写 NULL），有值才生成 `{col} = ?`。

非 optional 成员在两种模式下都始终参与。

```cpp
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<int64_t> age;
    std::string created_at;       // 不参与 UPDATE
};
HTTPLIB_DTO(user, (), (id, name, age, created_at))
HTTPLIB_DTO_ALIAS(user, name, "nick")
HTTPLIB_DTO_COLUMN(user, created_at, httplib::db::skip_update)

user u { 7, "alice", std::nullopt, "2026-01-01" };
// compare：SET {id} = ?, {nick} = ?, {age} = ?（created_at 跳过；nullopt 落 SQL NULL）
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
// skip：SET {nick} = ?（id 为 nullopt 被跳过；非 optional 成员照常参与）
co_await sess.query(db::sql::update("users")
                        .set(patch, db::sql::dto_null_mode::skip)
                        .where(db::sql::eq(7, "id")));
```

- 只接受已用 `HTTPLIB_DTO`（或 `HTTPLIB_DTO_REGISTER`）登记且描述过成员的类型；与读侧、插入侧是同一条 ODR 保护。成员名/别名须唯一（数据库侧只看 `httplib::dto::db` 作用域），冲突时编译期报错。
- 全部成员被 `skip_update` 跳过，或 `skip` 模式下剩余可赋值的 optional 成员全为 `nullopt` 时，抛 `std::invalid_argument`，不会生成空的 SET。
- 只想更新部分列时，在类型上用 `HTTPLIB_DTO_COLUMN(..., httplib::db::skip_update)` 声明固定不更新的成员、用 `set(dto, db::sql::dto_null_mode::skip)` 跳过空 optional，或手写 `set("col", v)` / `set(sql::assign(...))`；**不提供调用点的列白名单重载**（原先的 `set(dto, cols...)` 已移除），避免把同一份列集合散落在各调用点。
- `set(dto, mode)` 可与其它 `set` 重载任意混用，赋值顺序按调用顺序追加。
- 需要自行组合赋值时，自由函数 `db::sql::dto_assign(dto, mode)` 返回 `std::vector<sql::expr>`（同样的列推导、空值策略与异常），可逐个喂给 `update_builder::set(expr)`，也可直接传给 `insert_builder::on_conflict_set(span)`。
- `where` 不会自动推导 WHERE；主键 / 唯一键上的等值条件可用下文的 `where_key(dto)`（先用 `HTTPLIB_DTO_KEY` 声明键），按显式列名匹配可用 `where_eq(dto, mode, cols...)`（精确匹配传 `db::sql::dto_null_mode::compare`，过滤式可选条件传 `db::sql::dto_null_mode::skip`），其余条件仍手写 `where`。

### 反射等值条件（`where_eq` / `sql::dto_eq`）

`select_builder` / `update_builder` / `delete_builder` 都提供 `where_eq(dto, mode, cols...)`：只为列出的列生成等值条件（多个列按传入顺序用 AND 合并），其余成员不参与。`mode` 必须显式传入 `db::sql::dto_null_mode`：

- `compare`：精确匹配，`std::optional<U>` 有值生成 `{col} = ?`，`nullopt` 生成 `{col} IS NULL`；
- `skip`：过滤式匹配，`nullopt` 直接跳过该列（不生成条件），有值仍生成 `{col} = ?`。

非 optional 成员在两种模式下都始终参与。列名按 **DTO 列名**（`httplib::dto::db` 作用域的别名优先）匹配，比较标识符的**最后一段**（`"id"` 与 `"t.id"` 都匹配列 `id`），条件里使用传入的原始标识符（限定名保留限定前缀）。

```cpp
user u { 7, "alice", std::nullopt };
// columns<user>() 推导列清单；where_eq 只取列出的列：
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
// WHERE "name" = ?（id / tenant_id 因 nullopt 被跳过）
auto filtered = db::sql::select()
                    .columns<user>()
                    .from("users")
                    .where_eq(filter, db::sql::dto_null_mode::skip, "id", "name", "tenant_id")
                    .build();
```

- 支持变参 `where_eq(dto, mode, "id", "tenant_id")`、`initializer_list` `where_eq(dto, mode, { "id", "tenant_id" })` 和 `std::span<identifier_parts const>`（动态列列表）。
- 未知列名（包括被数据库作用域别名覆盖的成员原名）、空列清单、空标识符或成员类型不能作为 SQL 值绑定，均抛 `std::invalid_argument`，不会静默忽略（否则会放宽为缺条件的查询）；`skip` 模式下请求的列全部被跳过（例如全部为 `nullopt`）同样抛 `std::invalid_argument`，不会静默放宽成无 WHERE。
- 可与手写 `where(...)` 混用，经同一 WHERE 合并规则按调用顺序以 AND 追加。
- `where_eq` / `dto_eq` 的列由调用方显式指定，不受 `HTTPLIB_DTO_COLUMN` 的 skip 标志影响（例如仍可引用被 `skip_select` 的列作为查询条件）。
- 自由函数 `db::sql::dto_eq(dto, mode, cols...)` 返回 `sql::expr`（同样的列匹配、空值策略与异常），供 JOIN ON / HAVING 等需要表达式的位置复用。
- 只想按 `HTTPLIB_DTO_KEY` 声明的键列匹配时，用 `where_key(dto)`（或自由函数 `sql::dto_key_eq(dto)`），不需要重复列清单或空值策略。

### 反射 UPSERT（`insert_builder::on_conflict_update(dto[, target...])`）

`insert_into("t").values(dto).on_conflict_update(dto, "id")` 由 DTO 推导 upsert；若类型用 `HTTPLIB_DTO_KEY` 声明了键，省去 `target` 的 `on_conflict_update(dto)` 直接取键成员作冲突目标：

```cpp
user u { 7, "alice", std::nullopt };
// 冲突键 id；更新列为去掉 id 后的 "nick", "age"
co_await sess.query(db::sql::insert_into("users").values(u).on_conflict_update(u, "id"));
```

- 无 `target` 的 `on_conflict_update(dto)` 取 `HTTPLIB_DTO_KEY` 声明的键成员（按声明顺序）；没有键声明时抛 `std::invalid_argument`。`on_conflict_do_nothing(dto)` 使用同一份键元数据作为冲突目标。
- `target` 是冲突键列（按标识符最后一段匹配 DTO 列名），支持变参、`initializer_list` 与 `std::span<identifier_parts const>`；键列清单本身也可用 `sql::dto_key_columns<T>()` 取得。
- 更新列为参与 INSERT 的 DTO 列（即跳过 `skip_insert`）中**去掉冲突键**且未声明 `httplib::db::skip_update` 的成员（保持 DTO 声明顺序与别名）；由方言渲染成 `ON CONFLICT (...) DO UPDATE SET col = excluded.col` / `ON DUPLICATE KEY UPDATE col = new.col`。
- 不在 DTO 中的冲突键列原样传给方言；空冲突键或所有 DTO 列都被排除时报 `std::invalid_argument`。
- 需要在冲突时执行计算赋值（而非用本次插入值覆盖）时，用 `on_conflict_set({...})` 手写表达式，或把 `sql::dto_assign(dto, mode)` 的结果直接传给 `on_conflict_set(span)`。

列清单与返回列也可以直接由 DTO 推导：`select_builder::columns<T>()`（`columns<T>("u")` 生成 `u.col` 限定名，跳过 `skip_select`）、`insert_builder::columns<T>()`（跳过 `skip_insert`），以及 `insert_builder` / `update_builder` / `delete_builder` 的 `returning<T>()`（跳过 `skip_select`）；它们与 `dto_columns<T>(db::column_operation)` 共用同一套成员名 / 别名顺序与过滤规则。

### 名称解析与成员指针列引用（`sql/reflect.hpp`）

`db::sql::col_name<&T::member>()` 返回单个成员的数据库列名（`std::string_view`），解析顺序与整行映射一致：`httplib::dto::db` 作用域别名 > 通用别名 > 成员名；成员所在类型须先用 `HTTPLIB_DTO` 登记。它与 `db::sql::table_name<T>()` 同属名称解析入口：两者都是 `constexpr` / `noexcept`、返回指向静态存储的 `std::string_view`，未登记或无法解析时均由函数体内的 `static_assert` 报错（诊断以 `httplib: col_name:` / `httplib: table_name:` 开头）；`table_name<T>()` 默认取类名，`HTTPLIB_DTO_TABLE` 仅作可选别名覆盖。

`db::sql::col<&T::member>([qualifier])` 与手写 `sql::col(identifier_parts)` 同构，返回列引用 `sql::expr`；`qualifier` 非空时作为前导标识符段（可含点号，如 `"u"` / `"s.u"`）。可直接用于 `select_builder::column`、`group_by`、`order_by`、`where` / `having` 条件与 `set(expr)` 等表达式入口。需要 `identifier_parts` 或列名的入口（如 `update_builder::set(column, value)`、`where_eq` / `dto_eq`、`where_in`）可传 `col_name<&T::member>()`（隐式转成标识符）。

```cpp
// col_name<&user::id>() == "user_id"；col_name<&user::name>() == "nick"
auto q = db::sql::select()
             .column(db::sql::col<&user::id>("u"))       // "u"."user_id"
             .column(db::sql::col<&user::name>("u"))     // "u"."nick"
             .from("users", "u")
             .where(db::sql::eq(db::sql::col<&user::id>("u"), db::sql::val(1)))
             .group_by(db::sql::col<&user::name>("u"))   // GROUP BY "u"."nick"
             .order_by(db::sql::col<&user::id>("u"), true) // ORDER BY "u"."user_id" DESC
             .build();
```

- `col<&user::name>()` 不带限定符，`col<&user::name>("u")` 生成 `"u"."nick"`；两者都只是 `sql::col` 的成员指针重载，不新增 builder 专用接口。
- 只接受公有数据成员指针；未登记类型或未描述成员在编译期报错。

完整可运行版本见 `examples/db_dto_demo`（需 `-DHTTPLIB_ENABLED_EXAMPLES=ON` 与 `-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON`）。
