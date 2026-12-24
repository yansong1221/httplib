# 查询参数

> 返回 [README](../../README.md)

`httplib::query::params` 是 URL 查询串与 `application/x-www-form-urlencoded` 表单体的共用类型（`req.query_params()` / `req.as_form_urlencoded()`），自带按类型取值与编码：

```cpp
auto page  = qp.at<int64_t>("page", 1);    // 缺 key 用默认值；值不合法仍抛异常
auto size  = qp.try_at<int64_t>("size");   // 不抛：缺 key 报 not_found，值不合法报 invalid_value
auto tags  = qp.all("tag");                // 同名多值；任一值不合法抛异常
auto checked = qp.try_all<int64_t>("id");  // 同名多值的不抛版本：缺 key 得空列表
bool has_page = qp.has("page");
std::string body = qp.encoded();           // a=1&b=2（form-urlencoded 编码，空格为 +）
```

整组参数可以一次读成结构体，复用数据库 / JSON 那套 `HTTPLIB_DTO` + `HTTPLIB_DTO_ALIAS` + `HTTPLIB_DTO_COLUMN`（query 侧只认 `httplib::dto::query` 作用域的别名，所以 query key 可以与数据库列名、JSON 字段名各不相同）：

```cpp
#include <httplib/query.hpp>

struct page_query
{
    int64_t index = 0;
    std::optional<int64_t> size;
    std::vector<std::string> tags;
};
HTTPLIB_DTO(page_query, (), (index, size, tags))
// 不写作用域 = 三个场景共用；写作用域只改 query key
HTTPLIB_DTO_ALIAS(page_query, index, "page", httplib::dto::query)  // 读 ?page=2 而不是 ?index=2
// 成员参与标志：读写都跳过、只读入不写出、只写出不读入
HTTPLIB_DTO_COLUMN(page_query, tags, httplib::query::skip_read | httplib::query::skip_write)

auto q = httplib::query::from<page_query>(req.query_params());   // ?page=2&size=20&tags=a&tags=b
httplib::query::params p = httplib::query::to(q);                // 反向：客户端拼查询串
```

语义与边界：

| 情况 | 行为 |
| --- | --- |
| 缺 key | `std::optional` / `std::optional<std::vector<T>>` → `nullopt`；非 optional 成员是必填的，`try_from` 返回 `error::not_found`，`from` 抛 `boost::system::system_error` |
| 多出来的 key | 忽略（不做「未知参数」检查） |
| 同名多值 + 成员是 `std::vector<T>` | 必填；收全部值，保持出现顺序；缺 key → `error::not_found` |
| 同名多值 + 成员是 `std::optional<std::vector<T>>` | 缺 key → `nullopt`；有 key 收全部值（`?k=` 得到单元素空字符串，不是空列表），用于区分「没传」与「传了」 |
| 同名多值 + 成员是标量 | 取第一个（与 `at` 一致） |
| 值无法转换 | `try_from` 返回 `error::invalid_value`；`from` 抛 `boost::system::system_error`（与 `at` 一致） |
| 成员形状不受支持 | 编译期 `static_assert`，不是运行期错误 |
| 未用 `HTTPLIB_DTO` 登记 | 编译期 `static_assert`（同一条 ODR 保护，防止别名只在部分 TU 可见） |

- 成员形状只有四种：标量（整数 / 浮点 / `bool` / `std::string` / 枚举）、`std::optional<标量>`、`std::vector<标量>`、`std::optional<std::vector<标量>>`（区分「没传」与「传了」）。枚举必须先用 `HTTPLIB_ENUM(枚举类型, 枚举值列表)`（类内嵌套枚举用 `HTTPLIB_NESTED_ENUM`，写在枚举所在命名空间 / 类定义内）描述，且描述在所有使用该 DTO 的翻译单元可见；直接写 `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM`（或 `BOOST_DEFINE_ENUM*`）不会被 httplib 登记，同样编译期 `static_assert` 拒绝；可选地用 `HTTPLIB_ENUM_ALIAS(枚举类型, 枚举值, "别名"[, 作用域])` 绑定文本别名（例如 query 用 `up` 而 C++ 枚举名是 `asc`；不写作用域时三个适配器共用，写 `httplib::dto::query` 只覆盖 query）。DTO 按**文本名**读写：写出用别名（无别名用枚举名），未知值写出退回底层整数文本；读取同时接受别名与原枚举名（别名优先，未知名字报 `error::invalid_value`）；未描述枚举编译期 `static_assert` 拒绝。也可用 `HTTPLIB_ENUM_NUMERIC(枚举类型[, 作用域])` 切换成数字模式：写十进制底层整数，读取只接受已描述枚举值对应的十进制整数（原枚举名、未知数值报 `error::invalid_value`），同作用域下与文本别名互斥（编译期拒绝）。`params` 自身的标量接口仍只支持内置整数 / 浮点 / `bool` / `std::string`，不依赖 Boost.Describe。**没写 `std::optional` 的成员是必填的**，缺 key 不会保留成员默认初始化器，而是报 `error::not_found`；想允许省略就改用 `std::optional` 并在业务代码里取默认值。**不支持嵌套 described 结构体**（query 是扁平键值表，没有 `a.b` 这种语法），也**不支持 `std::string_view` 成员**（视图指向 `params` 内部存储，DTO 活得比请求长就是悬垂）。
- 反向写入 `query::to(obj)`：`optional` 为空与 `vector` 为空时**不写键**（`optional<vector>` 内的空列表也不写键，因此 `to` → `from` 会把 engaged 空列表变成 `nullopt`），`bool` 写成 `true` / `false`，整数与浮点交给 `std::to_string`，枚举写枚举名；不做百分号编码（由 `encoded()` 负责）。
- **成员参与标志**（`HTTPLIB_DTO_COLUMN`，枚举 `httplib::query::column`，与 `HTTPLIB_DTO` 同一位置写出）：`httplib::query::skip_read` 让 `from` / `try_from` 忽略该 key（输入里有也忽略，不参与必填检查，成员保留默认值），`httplib::query::skip_write` 让 `to` 不写该 key；两者可用 `|` 组合。方向语义统一为「read = 读入 DTO，write = 写出 DTO」，与 DB / JSON 各自的标志按枚举类型区分作用域；全部成员都被跳过时，`from` 仍返回默认 DTO、`to` 返回空 `params`（不抛错）。
- 只读公开数据成员（`BOOST_DESCRIBE` 的范围）；继承来的成员同样适用，基类别名照常作用于派生类型（别名规则见上一节）。重名检查按 query 作用域独立进行：只在数据库或 JSON 作用域撞名的别名不影响这里。
- 键名大小写敏感、不做 `kebab-case` 归一化：`?Page=1` 与 `?page=1` 是两个键。要换名字就绑别名（只想改 query key 时用 `httplib::dto::query` 作用域，数据库列名与 JSON 字段名不受影响）。
- 表单体是同一个类型，所以同一套映射直接可用：`auto form = co_await req.read_form_urlencoded(); auto q = httplib::query::from<page_query>(form);`
- 服务端 / 客户端有现成的反射快捷方式：`req.query_as<T>()` / `req.try_query_as<T>()`；表单体 `req.as_form_urlencoded<T>()` / `req.try_as_form_urlencoded<T>()` 以及惰性 `co_await req.read_form_urlencoded<T>()`（带 `error_code&` 重载）；客户端 `client::request(method, path, dto)` 直接按 `query::to` 拼查询串，`set_form_urlencoded_body(dto)` 设表单体，`client::response` 提供同样的 `as_form_urlencoded<T>()` / `try_as_form_urlencoded<T>()` / `read_form_urlencoded<T>()`。`try_*` 只把转换失败放进 `result`，读取已物化 body 自身失败（未读取 / 类型不符）仍按 `as_*` 约定抛 `body_error`。
- `#include <httplib/query.hpp>` 一次拿全 `params` 与 `httplib::query`；只做 DTO 映射可以只包含 `httplib/query/conversion.hpp`（会拉进 Boost.Describe），只用 `params` 则包含 `httplib/query/params.hpp`。
