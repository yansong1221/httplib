# JSON 工具

> 返回 [README](../../README.md)

JSON 字段名自定义是**独立模块**（`#include <httplib/json.hpp>`，命名空间 `httplib::json`），不依赖数据库。类型用共用的 `HTTPLIB_DTO` 描述并登记，再用共用的 `HTTPLIB_DTO_ALIAS` 给成员绑定名字、`HTTPLIB_DTO_COLUMN` 声明成员参与标志，`value_from` / `value_to` 在读写时遵守别名与标志；其余转换仍委托 Boost.JSON（函数名与 Boost.JSON 的 `value_from` / `value_to` 同序，便于互相替换）：

```cpp
#include <httplib/json.hpp>

struct user
{
    int64_t id = 0;
    std::string name;
};
// 等价于 BOOST_DESCRIBE_STRUCT(user, (), (id, name)) + 登记；漏写登记即编译错误
HTTPLIB_DTO(user, (), (id, name))

// 字段别名：与 HTTPLIB_DTO 同一位置（全局类型就写在全局）
// 不写作用域 = 数据库列名、JSON 字段名、query key 共用
HTTPLIB_DTO_ALIAS(user, name, "user_name")
// 只想改 JSON 字段名时写作用域，数据库仍读 user_id
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto::db)
HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto::json)
// 成员参与标志：不写出（value_from 省略该键）/ 不读入（value_to 忽略该字段并保留默认值）
HTTPLIB_DTO_COLUMN(user, name, httplib::json::skip_write)

auto jv = httplib::json::value_from(u);          // {"userId":...}
user u2 = httplib::json::value_to<user>(jv);     // 按别名与参与标志读回
```

规则与边界：

- 只作用于 `httplib::json::value_from` / `value_to`；直接调用 `boost::json::value_from` / `value_to` 仍按成员名。
- 非抛异常版本 `httplib::json::try_value_to<T>(jv)` 与 `boost::json::try_value_to` 对齐，返回 `boost::system::result<T>`；`value_to` 是它的抛异常薄包装（失败抛 `boost::system::system_error`）。
- 服务端 / 客户端反射快捷方式：`resp.set_json_content(dto)` 与 `client::request::set_json_body(dto)` 直接按 `value_from` 序列化；读取侧 `req.as_json<T>()` / `req.try_as_json<T>()`、`co_await req.read_json<T>()`（带 `error_code&` 重载）以及 `client::response` 的 `as_json<T>()` / `try_as_json<T>()` / `read_json<T>()` 使用同一套别名与参与标志。`try_*` 只把转换失败放进 `result`，读取已物化 body 自身失败仍按 `as_*` 约定抛 `body_error`。
- 只认 `httplib::dto::json` 作用域的别名（没绑就回退通用别名，再没有就用成员名），所以数据库列名与 query key 可以另叫别的名字。没有绑定的成员回退成员名，可只给少数成员起别名；只作用于公有数据成员。
- 顶层 T 可以是 described 类型或已描述枚举本身，也可以是叶子为 described 类型或已描述枚举的 optional-like（`std::optional` / `boost::optional` 等）、序列容器 / 原始数组、字符串键 map、`pair` / `tuple` 或 variant-like（如 `value_from(users)` 直接序列化 `vector<user>`，`value_from(color::green)` 直接序列化独立枚举）。
- `HTTPLIB_DTO(类型, 基类列表, 成员列表)` 展开为 `BOOST_DESCRIBE_STRUCT` + 登记，**必须写在该类型所在的命名空间里**（全局类型就写在全局作用域）；类里只能用 `BOOST_DESCRIBE_CLASS` 时，改用 `HTTPLIB_DTO_REGISTER(类型)` 单独登记。这份登记与数据库整行映射**共用**。
- `HTTPLIB_DTO_ALIAS(类型, 成员, "名字"[, 作用域])` 展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载，**和 `HTTPLIB_DTO` 一样写在类型所在命名空间**；写错位置由宏里的 `static_assert` 拦下（不会静默回退成员名）。名字必须是字符串字面量。同一个成员可写多条（通用别名 + 各作用域），同一作用域写两次是重复定义。
- 每个参与映射的类型（含嵌套在内层的 DTO 类型）都要先**登记**，且登记、别名与参与标志都要放在**对所有会用到 `value_from` / `value_to` 的翻译单元都可见的头文件**里（通常就是类型声明处）。漏写时**编译期 `static_assert` 报错**，不会静默回退成员名——这条 ODR 保护把「别名只在部分 TU 可见」从静默未定义行为变成编译错误；只写 `HTTPLIB_DTO_ALIAS` / `HTTPLIB_DTO_COLUMN` 而忘了登记同样是编译错误。整棵类型树都没有（JSON 作用域的）别名与该方向上的参与标志时适配器走透传，但登记检查**不会**因此被跳过。
- 继承来的公有成员同样生效（基类需 `BOOST_DESCRIBE` 并在派生里列出）。基类的别名自动作用于派生类型；派生类型**不能**在同一个作用域里给继承来的成员换别名（别名以「声明该成员的类 + 成员指针 + 作用域」为键，再写一次是重复定义），但可以补一个基类没绑过的作用域别名。
- **别名递归生效**，递归范围与 Boost.JSON 的转换模型一致：嵌套的 described 结构体 / 已描述枚举、optional-like（`is_optional_like`，如 `std::optional` / `boost::optional`）、序列容器与原始数组（`is_sequence_like`，如 `vector` / `array` / `deque` / `list` / `set` / 自定义容器 / `T[N]`）、字符串键 map（`is_map_like`，如 `map` / `unordered_map`）、tuple-like（`pair` / `tuple`）；可任意嵌套组合，`optional` 为空（`null`）时不再向内递归，map 的**键是数据**不参与改名。
- 别名不会深入 variant-like（`std::variant` / `boost::variant2::variant`，JSON 不携带分支类型）与自定义 `tag_invoke` 转换（键可能不是成员名），按 Boost.JSON 原有行为透传，不应用别名与 `HTTPLIB_ENUM_NUMERIC` 数字改写。variant-like 可作为顶层类型或 described 类型的成员；自定义 `tag_invoke` 类型只能作为 described 类型的成员透传（顶层 `httplib::json::value_from` / `value_to` 只接受上面列出的类型，独立转换请直接调 `boost::json::value_from` / `value_to`）。
- 枚举（无论是 DTO 成员，还是独立传入或放在容器中）必须先用 `HTTPLIB_ENUM(枚举类型, 枚举值列表)` 描述（类内嵌套枚举用 `HTTPLIB_NESTED_ENUM`；写在枚举所在命名空间 / 类定义内，并确保所有使用该 DTO 的翻译单元可见），否则编译期报错。直接写 `BOOST_DESCRIBE_ENUM` / `BOOST_DESCRIBE_NESTED_ENUM`（或 `BOOST_DEFINE_ENUM*`）不会被 httplib 登记，同样被 `static_assert` 拒绝；可选地用 `HTTPLIB_ENUM_ALIAS(枚举类型, 枚举值, "别名"[, 作用域])` 绑定文本别名（不写作用域时三个适配器共用，写 `httplib::dto::json` 只覆盖 JSON）。写出的已知枚举值为别名（无别名用枚举名）字符串，未匹配的枚举值退回底层整数；读入同时接受别名与原枚举名字符串（别名优先，未知名字、非字符串均报错）。也可用 `HTTPLIB_ENUM_NUMERIC(枚举类型[, 作用域])` 切换成数字模式：写出底层整数，读入只接受已描述枚举值对应的整数（枚举名文本、小数、未知数值均报错），同作用域下与文本别名互斥（编译期拒绝）。若枚举成员同时是 `skip_read`，其 `T{}` 默认值应能对应某个已描述的枚举名（否则默认值会序列化成整数，读回时失败）。
- 别名只能逐类型绑定，**模板类型逐实例化写出**（`HTTPLIB_DTO_ALIAS(box<int>, value, "v")`）。
- 别名不能与同层其它成员在**同一作用域**下的名字（别名或成员名）重名，否则**编译期报错，并在诊断里带出冲突的成员**（如 `dto_alias_conflicts_with_another_field<&app::user::id>`），不会静默覆盖数据；按键顺序也不保证与成员声明顺序一致。只在数据库或 query 作用域撞名的别名不影响 JSON。
- **成员参与标志**（`HTTPLIB_DTO_COLUMN`，枚举 `httplib::json::column`，与 `HTTPLIB_DTO` 同一位置写出）：`httplib::json::skip_write` 让 `value_from` 不输出该成员（别名键也不输出），`httplib::json::skip_read` 让 `value_to` 忽略输入中的该字段（别名与成员名都忽略），成员保留 `T{}` 的默认值——输入缺这个字段也不会触发 Boost.JSON 的缺字段错误（适配器在交给 Boost.JSON 前补上默认值）；两者可用 `|` 组合。方向语义统一为「read = 读入 DTO，write = 写出 DTO」，与 DB / query 各自的标志按枚举类型区分作用域。嵌套 described 类型、容器与别名递归共用这套逻辑；全部成员都被跳过时，`value_from` 输出空对象，`value_to` 返回默认 DTO（输入仍须是对象），不抛错。
- `value_to` 的输入形态跟随 T（对象 / 数组 / `null`）；同时接受别名与成员名，**别名优先**；缺失字段等行为与 Boost.JSON 一致（`skip_read` 成员除外：它不要求字段存在）。
- 别名改写需要可写副本：`value_to(value const&)` 对**含别名或 `skip_read` 的类型**会深拷贝整棵 JSON 树（该方向无需改写时直接透传，不复制）。若 `value` 已归你所有，用 `value_to<T>(std::move(jv))` 就地改写，省掉这次拷贝（1 MB 级 payload 实测从约 3.8 倍降到约 1.7 倍 `boost::json::value_to` 耗时）。
