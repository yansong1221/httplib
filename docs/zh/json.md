# JSON 工具

> 返回 [README](../../README.md)

JSON 字段名自定义是**独立模块**（`#include <httplib/json.hpp>`，命名空间 `httplib::json`），不依赖数据库。类型用共用的 `HTTPLIB_DTO` 描述并登记，再用共用的 `HTTPLIB_DTO_ALIAS` 给成员绑定名字，`value_from` / `value_to` 在读写时使用别名；其余转换仍委托 Boost.JSON（函数名与 Boost.JSON 的 `value_from` / `value_to` 同序，便于互相替换）：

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
HTTPLIB_DTO_ALIAS(user, id, "user_id", httplib::dto_db)
HTTPLIB_DTO_ALIAS(user, id, "userId", httplib::dto_json)

auto jv = httplib::json::value_from(u);          // {"userId":...,"user_name":...}
user u2 = httplib::json::value_to<user>(jv);     // 按别名读回
```

规则与边界：

- 只作用于 `httplib::json::value_from` / `value_to`；直接调用 `boost::json::value_from` / `value_to` 仍按成员名。
- 只认 `httplib::dto_json` 作用域的别名（没绑就回退通用别名，再没有就用成员名），所以数据库列名与 query key 可以另叫别的名字。没有绑定的成员回退成员名，可只给少数成员起别名；只作用于公有数据成员。
- 顶层 T 可以是 described 类型本身，也可以是叶子为 described 类型的 `std::optional`、序列容器、字符串键 map 或 `pair` / `tuple`（如 `value_from(users)` 直接序列化 `vector<user>`）。
- `HTTPLIB_DTO(类型, 基类列表, 成员列表)` 展开为 `BOOST_DESCRIBE_STRUCT` + 登记，**必须写在该类型所在的命名空间里**（全局类型就写在全局作用域）；类里只能用 `BOOST_DESCRIBE_CLASS` 时，改用 `HTTPLIB_DTO_REGISTER(类型)` 单独登记。这份登记与数据库整行映射**共用**。
- `HTTPLIB_DTO_ALIAS(类型, 成员, "名字"[, 作用域])` 展开为一个 `constexpr` 的 `httplib_dto_alias(...)` 重载，**和 `HTTPLIB_DTO` 一样写在类型所在命名空间**；写错位置由宏里的 `static_assert` 拦下（不会静默回退成员名）。名字必须是字符串字面量。同一个成员可写多条（通用别名 + 各作用域），同一作用域写两次是重复定义。
- 每个参与映射的类型（含嵌套在内层的 DTO 类型）都要先**登记**，且登记与别名都要放在**对所有会用到 `value_from` / `value_to` 的翻译单元都可见的头文件**里（通常就是类型声明处）。漏写时**编译期 `static_assert` 报错**，不会静默回退成员名——这条 ODR 保护把「别名只在部分 TU 可见」从静默未定义行为变成编译错误；只写 `HTTPLIB_DTO_ALIAS` 而忘了登记同样是编译错误。整棵类型树都没有（JSON 作用域的）别名时适配器走透传，但登记检查**不会**因此被跳过。
- 继承来的公有成员同样生效（基类需 `BOOST_DESCRIBE` 并在派生里列出）。基类的别名自动作用于派生类型；派生类型**不能**在同一个作用域里给继承来的成员换别名（别名以「声明该成员的类 + 成员指针 + 作用域」为键，再写一次是重复定义），但可以补一个基类没绑过的作用域别名。
- **别名递归生效**，递归范围与 Boost.JSON 的转换模型一致：嵌套的 described 结构体、`std::optional`、序列容器（`is_sequence_like`，如 `vector` / `array` / `deque` / `list` / `set` / 自定义容器）、字符串键 map（`is_map_like`，如 `map` / `unordered_map`）、tuple-like（`pair` / `tuple`）；可任意嵌套组合，`optional` 为空（`null`）时不再向内递归，map 的**键是数据**不参与改名。
- 别名不会深入 `std::variant`（JSON 不携带分支类型）与自定义 `tag_invoke` 转换（键可能不是成员名）；这两类成员按 Boost.JSON 原有行为处理。
- 别名只能逐类型绑定，**模板类型逐实例化写出**（`HTTPLIB_DTO_ALIAS(box<int>, value, "v")`）。
- 别名不能与同层其它成员在**同一作用域**下的名字（别名或成员名）重名，否则**编译期报错，并在诊断里带出冲突的成员**（如 `dto_alias_conflicts_with_another_field<&app::user::id>`），不会静默覆盖数据；按键顺序也不保证与成员声明顺序一致。只在数据库或 query 作用域撞名的别名不影响 JSON。
- `value_to` 的输入形态跟随 T（对象 / 数组 / `null`）；同时接受别名与成员名，**别名优先**；缺失字段等行为与 Boost.JSON 一致。
- 别名改写需要可写副本：`value_to(value const&)` 对**含别名的类型**会深拷贝整棵 JSON 树（整树无别名时直接透传，不复制）。若 `value` 已归你所有，用 `value_to<T>(std::move(jv))` 就地改写，省掉这次拷贝（1 MB 级 payload 实测从约 3.8 倍降到约 1.7 倍 `boost::json::value_to` 耗时）。
