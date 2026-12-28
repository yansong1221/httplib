#include "httplib/json.hpp"
#include "httplib/query/column.hpp"
#include <boost/describe/class.hpp>
#include <boost/optional.hpp>
#include <boost/json/parse.hpp>
#include <boost/json/value_from.hpp>
#include <boost/json/value_to.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <boost/version.hpp>
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <variant>
#include <vector>
#include <catch2/catch_test_macros.hpp>

namespace hjson = httplib::json;

namespace json_dto
{
    /// 没有任何别名：value_from / value_to 应与 Boost.JSON 默认行为一致。
    struct plain
    {
        int64_t id = 0;
        std::string name;
        std::optional<double> score;
    };
    BOOST_DESCRIBE_STRUCT(plain, (), (id, name, score))
    // 故意用「描述 + 登记分开写」的形式，覆盖 HTTPLIB_DTO_REGISTER 的用法。
    HTTPLIB_DTO_REGISTER(plain)

    /// 配了 JSON 别名。
    struct renamed
    {
        int64_t id = 0;
        std::string name;
        std::optional<double> score;
    };
    // 描述 + 登记合成一行
    HTTPLIB_DTO(renamed, (), (id, name, score))

    /// 基类成员带 JSON 别名，派生类型序列化时应生效。
    struct jbase
    {
        int64_t id = 0;
    };
    HTTPLIB_DTO(jbase, (), (id))

    struct jderived : jbase
    {
        std::string name;
    };
    HTTPLIB_DTO(jderived, (jbase), (name))

    /// 内层类型，别名要在嵌套位置也生效。
    struct inner
    {
        int64_t code = 0;
        std::string label;

        bool operator<(inner const& other) const noexcept { return code < other.code; }
    };
    HTTPLIB_DTO(inner, (), (code, label))

    /// 外层类型：成员分别是嵌套对象、容器、optional 与字符串键 map。
    struct outer
    {
        inner one;
        std::vector<inner> many;
        std::optional<inner> maybe;
        std::map<std::string, inner> by_name;
    };
    HTTPLIB_DTO(outer, (), (one, many, maybe, by_name))

    /// 自身没有任何别名，只有嵌套类型带别名：验证「整树无别名才透传」的判定不漏层。
    struct holder
    {
        inner one;
        std::vector<inner> many;
    };
    HTTPLIB_DTO(holder, (), (one, many))

    /// 深组合：定长数组、optional 元素的序列、字符串键 map 套序列。
    struct deep
    {
        std::array<inner, 2> fixed;
        std::vector<std::optional<inner>> list;
        std::map<std::string, std::vector<inner>> grouped;
    };
    HTTPLIB_DTO(deep, (), (fixed, list, grouped))

    /// 递归类型：序列里套自身，别名每层都要生效，且编译期不能无限展开。
    struct node
    {
        std::string name;
        std::vector<node> children;
    };
    HTTPLIB_DTO(node, (), (name, children))

    /// Boost.JSON 支持但不在「vector/map」白名单里的容器：set 与 pair。
    struct assorted
    {
        std::set<inner> unique_items;
        std::pair<std::string, inner> paired;
    };
    HTTPLIB_DTO(assorted, (), (unique_items, paired))

    /// 成员参与标志：secret 读写都被跳过（且带别名），local_only 不写出，remote_only 不读入。
    struct skipped
    {
        int64_t id = 0;
        std::string secret = "default-secret";
        std::string local_only = "keep-lo";
        std::string remote_only = "default-ro";
    };
    HTTPLIB_DTO(skipped, (), (id, secret, local_only, remote_only))

    /// 嵌套位置也遵守参与标志。
    struct skip_inner
    {
        int64_t keep = 0;
        std::string hidden = "hidden-default";
    };
    HTTPLIB_DTO(skip_inner, (), (keep, hidden))

    struct skip_outer
    {
        skip_inner one;
        std::vector<skip_inner> many;
    };
    HTTPLIB_DTO(skip_outer, (), (one, many))

    /// 全部成员都跳过：value_from 输出空对象，value_to 返回默认值。
    struct skip_all
    {
        std::string name = "fallback";
    };
    HTTPLIB_DTO(skip_all, (), (name))

    /// skip_write 成员在写出前就被跳过：即使带自定义 tag_invoke 也不会被序列化。
    struct write_probe
    {
        int value = 0;
    };
    inline int write_probe_calls = 0;
    inline void
    tag_invoke(boost::json::value_from_tag, boost::json::value& jv, write_probe const& probe)
    {
        ++write_probe_calls;
        jv = probe.value;
    }

    struct skip_probe_holder
    {
        int64_t id = 0;
        write_probe probe;
        std::vector<write_probe> probes;
    };
    HTTPLIB_DTO(skip_probe_holder, (), (id, probe, probes))
    HTTPLIB_DTO_COLUMN(skip_probe_holder, probe, httplib::json::skip_write)
    HTTPLIB_DTO_COLUMN(skip_probe_holder, probes, httplib::json::skip_write)

    /// 通过 HTTPLIB_ENUM 描述的枚举（它同时生成 Boost.Describe 描述与 httplib 登记）：成员按枚举名读写。
    enum class color
    {
        red,
        green,
        blue
    };
    HTTPLIB_ENUM(color, red, green, blue)
    HTTPLIB_ENUM_ALIAS(color, red, "R")
    HTTPLIB_ENUM_ALIAS(color, green, "G", httplib::dto::json)

    struct with_enum
    {
        color favorite = color::red;
        std::optional<color> accent;
    };
    HTTPLIB_DTO(with_enum, (), (favorite, accent))

    enum class level : int32_t
    {
        low = -2,
        high = 3
    };
    HTTPLIB_ENUM(level, low, high)
    HTTPLIB_ENUM_NUMERIC(level, httplib::dto::json)

    enum class flag : uint8_t
    {
        off = 0,
        on = 1
    };
    HTTPLIB_ENUM(flag, off, on)
    HTTPLIB_ENUM_NUMERIC(flag, httplib::dto::json)

    struct with_numeric_enum
    {
        level lv = level::low;
        std::optional<flag> flag_opt;
        std::vector<flag> flags;
    };
    HTTPLIB_DTO(with_numeric_enum, (), (lv, flag_opt, flags))

    /// 类内嵌套枚举用 HTTPLIB_NESTED_ENUM 描述（登记靠类内隐藏 friend 经 ADL 找到）。
    struct with_nested_enum
    {
        enum class mode
        {
            fast,
            slow
        };
        HTTPLIB_NESTED_ENUM(mode, fast, slow)

        mode current = mode::fast;
    };
    HTTPLIB_DTO(with_nested_enum, (), (current))

    /// Boost.JSON 的 is_optional_like 不限于 std::optional，boost::optional 同样支持。
    struct with_boost_optional
    {
        boost::optional<inner> maybe;
        boost::optional<color> tint;
    };
    HTTPLIB_DTO(with_boost_optional, (), (maybe, tint))
} // namespace json_dto

// HTTPLIB_DTO 展开为类型所在命名空间里的「描述 + 登记」。
// HTTPLIB_DTO_ALIAS 展开为一个靠 ADL 找到的 constexpr 重载，同样必须写在类型所在命名空间里。
namespace json_dto
{
    HTTPLIB_DTO_ALIAS(renamed, id, "userId")
    HTTPLIB_DTO_ALIAS(renamed, name, "nickName")

    HTTPLIB_DTO_ALIAS(jbase, id, "baseId")

    // 内层类型的别名，嵌套在不同位置时都应生效。
    HTTPLIB_DTO_ALIAS(inner, code, "innerCode")
    HTTPLIB_DTO_ALIAS(inner, label, "innerLabel")
    // 外层成员自身的别名与内层别名叠加。
    HTTPLIB_DTO_ALIAS(outer, one, "single")
    // 递归类型成员别名。
    HTTPLIB_DTO_ALIAS(node, name, "nodeName")

    HTTPLIB_DTO_ALIAS(skipped, secret, "token")
    HTTPLIB_DTO_COLUMN(skipped, secret, httplib::json::skip_read | httplib::json::skip_write)
    HTTPLIB_DTO_COLUMN(skipped, local_only, httplib::json::skip_write)
    HTTPLIB_DTO_COLUMN(skipped, remote_only, httplib::json::skip_read)
    // 同一成员可以分别声明不同适配器的标志（标志枚举类型区分作用域）。
    HTTPLIB_DTO_COLUMN(skipped, secret, httplib::query::skip_read)

    HTTPLIB_DTO_ALIAS(skip_inner, hidden, "hiddenField")
    HTTPLIB_DTO_COLUMN(skip_inner, hidden,
                       httplib::json::skip_read | httplib::json::skip_write)

    HTTPLIB_DTO_COLUMN(skip_all, name, httplib::json::skip_read | httplib::json::skip_write)

    HTTPLIB_DTO_ALIAS(with_enum, favorite, "favColor")
    HTTPLIB_ENUM_ALIAS(with_nested_enum::mode, fast, "F", httplib::dto::json)
} // namespace json_dto

namespace
{
    bool
    has_key(boost::json::value const& jv, std::string_view key)
    {
        return jv.as_object().count(key) > 0;
    }
} // namespace

TEST_CASE("json(dto): 无别名时与 Boost.JSON 一致", "[json][dto]")
{
    json_dto::plain p {1, "alice", 1.25};

    auto jv = hjson::value_from(p);
    REQUIRE(jv == boost::json::value_from(p)); // 键与值完全一致

    auto back = hjson::value_to<json_dto::plain>(jv);
    REQUIRE(back.id == 1);
    REQUIRE(back.name == "alice");
    REQUIRE(back.score.has_value());
    REQUIRE(*back.score == 1.25);
}

TEST_CASE("json(dto): HTTPLIB_DTO_ALIAS 用于序列化", "[json][dto]")
{
    json_dto::renamed r {7, "carol", 2.5};

    auto jv = hjson::value_from(r);
    REQUIRE(has_key(jv, "userId"));
    REQUIRE(has_key(jv, "nickName"));
    REQUIRE(has_key(jv, "score"));
    REQUIRE_FALSE(has_key(jv, "id"));
    REQUIRE_FALSE(has_key(jv, "name"));

    // 直接调 Boost.JSON 仍按成员名，说明别名只作用于适配器。
    auto native = boost::json::value_from(r);
    REQUIRE(has_key(native, "id"));
    REQUIRE(has_key(native, "name"));
    REQUIRE_FALSE(has_key(native, "userId"));
}

TEST_CASE("json(dto): HTTPLIB_DTO_ALIAS 用于反序列化", "[json][dto]")
{
    auto jv = boost::json::parse(R"({"userId":7,"nickName":"carol","score":2.5})");

    auto r = hjson::value_to<json_dto::renamed>(jv);
    REQUIRE(r.id == 7);
    REQUIRE(r.name == "carol");
    REQUIRE(r.score.has_value());
    REQUIRE(*r.score == 2.5);
}

TEST_CASE("json(dto): value_from / value_to 往返", "[json][dto]")
{
    json_dto::renamed r {9, "dave", std::nullopt};

    auto back = hjson::value_to<json_dto::renamed>(hjson::value_from(r));
    REQUIRE(back.id == 9);
    REQUIRE(back.name == "dave");
    REQUIRE_FALSE(back.score.has_value());
}

#if BOOST_VERSION >= 108800
TEST_CASE("json(dto): 继承成员的 JSON 别名", "[json][dto]")
{
    json_dto::jderived d;
    d.id = 11;
    d.name = "frank";

    auto jv = hjson::value_from(d);
    REQUIRE(has_key(jv, "baseId"));
    REQUIRE(has_key(jv, "name"));
    REQUIRE_FALSE(has_key(jv, "id"));

    auto back = hjson::value_to<json_dto::jderived>(jv);
    REQUIRE(back.id == 11);
    REQUIRE(back.name == "frank");
}

#endif

TEST_CASE("json(dto): 嵌套类型的 JSON 别名", "[json][dto]")
{
    json_dto::outer o;
    o.one = json_dto::inner {1, "a"};
    o.many = {{2, "b"}, {3, "c"}};
    o.maybe = json_dto::inner {4, "d"};
    o.by_name["k"] = json_dto::inner {5, "e"};

    auto jv = hjson::value_from(o);
    auto const& top = jv.as_object();

    // 外层成员别名生效，且内层对象统一用 inner* 字段名。
    REQUIRE(top.count("single") == 1);
    REQUIRE(top.count("one") == 0);
    REQUIRE(top.count("innerCode") == 0);

    auto const& single = top.at("single").as_object();
    REQUIRE(single.count("innerCode") == 1);
    REQUIRE(single.count("innerLabel") == 1);
    REQUIRE(single.count("code") == 0);
    REQUIRE(single.count("label") == 0);

    // vector 元素
    auto const& many = top.at("many").as_array();
    REQUIRE(many.size() == 2);
    for (auto const& e : many)
    {
        REQUIRE(e.as_object().count("innerCode") == 1);
        REQUIRE(e.as_object().count("innerLabel") == 1);
    }

    // optional 成员
    auto const& maybe = top.at("maybe").as_object();
    REQUIRE(maybe.count("innerCode") == 1);
    REQUIRE(maybe.count("innerLabel") == 1);

    // std::map<std::string, inner>
    auto const& by = top.at("by_name").as_object();
    REQUIRE(by.count("k") == 1);
    REQUIRE(by.at("k").as_object().count("innerCode") == 1);

    // 直接调 Boost.JSON 仍按成员名，说明别名只在适配器里生效。
    auto native = boost::json::value_from(o);
    REQUIRE(has_key(native, "one"));
    REQUIRE(native.as_object().at("one").as_object().count("code") == 1);
}

TEST_CASE("json(dto): 嵌套别名往返", "[json][dto]")
{
    auto jv = boost::json::parse(R"({
        "single": {"innerCode": 1, "innerLabel": "a"},
        "many": [{"innerCode": 2, "innerLabel": "b"}, {"innerCode": 3, "innerLabel": "c"}],
        "maybe": {"innerCode": 4, "innerLabel": "d"},
        "by_name": {"k": {"innerCode": 5, "innerLabel": "e"}}
    })");

    auto o = hjson::value_to<json_dto::outer>(jv);
    REQUIRE(o.one.code == 1);
    REQUIRE(o.one.label == "a");
    REQUIRE(o.many.size() == 2);
    REQUIRE(o.many[0].code == 2);
    REQUIRE(o.many[1].label == "c");
    REQUIRE(o.maybe.has_value());
    REQUIRE(o.maybe->code == 4);
    REQUIRE(o.by_name.at("k").label == "e");

    // 往返一遍仍然正确。
    auto back = hjson::value_to<json_dto::outer>(hjson::value_from(o));
    REQUIRE(back.one.code == 1);
    REQUIRE(back.many.size() == 2);
    REQUIRE(back.many[1].label == "c");
    REQUIRE(back.maybe->code == 4);
    REQUIRE(back.by_name.at("k").label == "e");

    // optional 为空时内层不再递归，输出 null 并可读回 nullopt。
    o.maybe = std::nullopt;
    auto jv_null = hjson::value_from(o);
    REQUIRE(jv_null.as_object().at("maybe").is_null());
    auto back_null = hjson::value_to<json_dto::outer>(jv_null);
    REQUIRE_FALSE(back_null.maybe.has_value());
}

TEST_CASE("json(dto): 容器与 optional 深组合的别名", "[json][dto]")
{
    json_dto::deep d;
    d.fixed = {json_dto::inner {1, "a"}, json_dto::inner {2, "b"}};
    d.list.push_back(json_dto::inner {3, "c"});
    d.list.push_back(std::nullopt);
    d.grouped["g"].push_back(json_dto::inner {4, "d"});
    d.grouped["g"].push_back(json_dto::inner {5, "e"});

    auto jv = hjson::value_from(d);
    auto const& top = jv.as_object();

    // std::array<inner, N>
    auto const& fixed = top.at("fixed").as_array();
    REQUIRE(fixed.size() == 2);
    REQUIRE(fixed[0].as_object().count("innerCode") == 1);
    REQUIRE(fixed[1].as_object().count("innerLabel") == 1);

    // std::vector<std::optional<inner>>：null 元素原样保留
    auto const& list = top.at("list").as_array();
    REQUIRE(list.size() == 2);
    REQUIRE(list[0].as_object().count("innerLabel") == 1);
    REQUIRE(list[1].is_null());

    // std::map<std::string, std::vector<inner>>：键是数据不改写，value 内递归
    auto const& grouped = top.at("grouped").as_object();
    REQUIRE(grouped.count("g") == 1);
    auto const& g = grouped.at("g").as_array();
    REQUIRE(g.size() == 2);
    REQUIRE(g[1].as_object().count("innerCode") == 1);
    REQUIRE(g[1].as_object().count("code") == 0);

    auto back = hjson::value_to<json_dto::deep>(jv);
    REQUIRE(back.fixed[1].label == "b");
    REQUIRE(back.list.size() == 2);
    REQUIRE(back.list[0]->code == 3);
    REQUIRE_FALSE(back.list[1].has_value());
    REQUIRE(back.grouped.at("g").size() == 2);
    REQUIRE(back.grouped.at("g")[1].code == 5);
}

TEST_CASE("json(dto): 递归类型的别名（每层生效）", "[json][dto]")
{
    json_dto::node root;
    root.name = "root";
    root.children.push_back(json_dto::node {"a", {}});
    root.children.push_back(json_dto::node {"b", {json_dto::node {"c", {}}}});

    auto jv = hjson::value_from(root);
    auto const& top = jv.as_object();
    REQUIRE(top.count("nodeName") == 1);
    REQUIRE(top.count("name") == 0);
    auto const& kids = top.at("children").as_array();
    REQUIRE(kids.size() == 2);
    REQUIRE(kids[1].as_object().count("nodeName") == 1);
    auto const& grand = kids[1].as_object().at("children").as_array()[0].as_object();
    REQUIRE(grand.count("nodeName") == 1);
    REQUIRE(grand.at("nodeName").as_string() == "c");

    auto back = hjson::value_to<json_dto::node>(jv);
    REQUIRE(back.name == "root");
    REQUIRE(back.children.size() == 2);
    REQUIRE(back.children[1].children.size() == 1);
    REQUIRE(back.children[1].children[0].name == "c");
}

TEST_CASE("json(dto): 顶层就是容器或 optional", "[json][dto]")
{
    std::vector<json_dto::inner> v {{1, "a"}, {2, "b"}};
    auto jv = hjson::value_from(v);
    REQUIRE(jv.is_array());
    REQUIRE(jv.as_array()[0].as_object().count("innerCode") == 1);

    auto back = hjson::value_to<std::vector<json_dto::inner>>(jv);
    REQUIRE(back.size() == 2);
    REQUIRE(back[1].label == "b");

    std::optional<json_dto::inner> o = json_dto::inner {3, "c"};
    auto ojv = hjson::value_from(o);
    REQUIRE(ojv.as_object().count("innerLabel") == 1);
    auto oback = hjson::value_to<std::optional<json_dto::inner>>(ojv);
    REQUIRE(oback.has_value());
    REQUIRE(oback->code == 3);

    std::map<std::string, json_dto::inner> m {{"k", {4, "d"}}};
    auto mjv = hjson::value_from(m);
    REQUIRE(mjv.as_object().count("k") == 1);
    REQUIRE(mjv.as_object().at("k").as_object().count("innerCode") == 1);
    auto mback = hjson::value_to<std::map<std::string, json_dto::inner>>(mjv);
    REQUIRE(mback.at("k").label == "d");
}

TEST_CASE("json(dto): value_to 接受成员名，别名优先", "[json][dto]")
{
    // 只有成员名：回退成员名也能读。
    auto by_member = boost::json::parse(R"({"id":1,"name":"a","score":null})");
    auto r1 = hjson::value_to<json_dto::renamed>(by_member);
    REQUIRE(r1.id == 1);
    REQUIRE(r1.name == "a");
    REQUIRE_FALSE(r1.score.has_value());

    // 别名与成员名同时出现：别名优先。
    auto both = boost::json::parse(R"({"id":1,"name":"a","score":null,"userId":2,"nickName":"b"})");
    auto r2 = hjson::value_to<json_dto::renamed>(both);
    REQUIRE(r2.id == 2);
    REQUIRE(r2.name == "b");
    REQUIRE_FALSE(r2.score.has_value());
}

TEST_CASE("json(dto): Boost.JSON 支持的非白名单容器（set / pair）也递归", "[json][dto]")
{
    json_dto::assorted a;
    a.unique_items.insert(json_dto::inner {1, "a"});
    a.unique_items.insert(json_dto::inner {2, "b"});
    a.paired = {"key", json_dto::inner {3, "c"}};

    auto jv = hjson::value_from(a);
    auto const& top = jv.as_object();

    // std::set<inner> 被 Boost.JSON 当作数组
    auto const& items = top.at("unique_items").as_array();
    REQUIRE(items.size() == 2);
    REQUIRE(items[0].as_object().count("innerCode") == 1);

    // std::pair<std::string, inner> 被当作二元数组
    auto const& pair = top.at("paired").as_array();
    REQUIRE(pair.size() == 2);
    REQUIRE(pair[0].as_string() == "key");
    REQUIRE(pair[1].as_object().count("innerCode") == 1);
    REQUIRE(pair[1].as_object().count("code") == 0);

    auto back = hjson::value_to<json_dto::assorted>(jv);
    REQUIRE(back.unique_items.size() == 2);
    REQUIRE(back.unique_items.begin()->label == "a");
    REQUIRE(back.paired.first == "key");
    REQUIRE(back.paired.second.code == 3);
}

TEST_CASE("json(dto): HTTPLIB_ENUM 枚举成员按文本名读写（支持别名与作用域）", "[json][dto]")
{
    json_dto::with_enum e;
    e.favorite = json_dto::color::green;
    e.accent = json_dto::color::blue;

    auto jv = hjson::value_from(e);
    // green 用 json 作用域别名，blue 无别名保持枚举名。
    REQUIRE(jv.as_object().at("favColor") == "G");
    REQUIRE(jv.as_object().at("accent") == "blue");

    auto back = hjson::value_to<json_dto::with_enum>(jv);
    REQUIRE(back.favorite == json_dto::color::green);
    REQUIRE(back.accent == json_dto::color::blue);

    // 读入同样接受原枚举名；输出时通用别名 red -> R 生效。
    auto canonical = hjson::value_to<json_dto::with_enum>(
        boost::json::parse(R"({"favColor":"green","accent":"red"})"));
    REQUIRE(canonical.favorite == json_dto::color::green);
    REQUIRE(canonical.accent.has_value());
    REQUIRE(*canonical.accent == json_dto::color::red);
    auto alias_jv = hjson::value_from(canonical);
    REQUIRE(alias_jv.as_object().at("favColor") == "G");
    REQUIRE(alias_jv.as_object().at("accent") == "R");

    e.accent = std::nullopt;
    auto null_jv = hjson::value_from(e);
    REQUIRE(null_jv.as_object().at("accent").is_null());
    auto null_back = hjson::value_to<json_dto::with_enum>(null_jv);
    REQUIRE(null_back.favorite == json_dto::color::green);
    REQUIRE_FALSE(null_back.accent.has_value());

    // 未匹配的枚举值写出退回底层整数（Boost.JSON 的既有行为）。
    e.favorite = static_cast<json_dto::color>(99);
    REQUIRE(hjson::value_from(e).as_object().at("favColor") == 99);
}

TEST_CASE("json(dto): enum_entries 列出枚举值及作用域文本名", "[json][dto]")
{
    auto const entries = httplib::dto::enum_entries<json_dto::color>();
    REQUIRE(entries.size() == 3);
    REQUIRE(entries[0].value == json_dto::color::red);
    REQUIRE(entries[0].name == "R");
    REQUIRE(entries[1].value == json_dto::color::green);
    REQUIRE(entries[1].name == "green");
    REQUIRE(entries[2].value == json_dto::color::blue);
    REQUIRE(entries[2].name == "blue");

    auto const jsonEntries
        = httplib::dto::enum_entries<json_dto::color, httplib::dto::alias_scope::json>();
    REQUIRE(jsonEntries[0].name == "R");
    REQUIRE(jsonEntries[1].name == "G");
    REQUIRE(jsonEntries[2].name == "blue");

    auto const dbEntries = httplib::dto::enum_entries<json_dto::color, httplib::dto::alias_scope::db>();
    REQUIRE(dbEntries[0].name == "R");
    REQUIRE(dbEntries[1].name == "green");
    REQUIRE(dbEntries[2].name == "blue");

    // 嵌套枚举同样适用。
    using mode = json_dto::with_nested_enum::mode;
    auto const modeEntries = httplib::dto::enum_entries<mode, httplib::dto::alias_scope::json>();
    REQUIRE(modeEntries.size() == 2);
    REQUIRE(modeEntries[0].value == mode::fast);
    REQUIRE(modeEntries[0].name == "F");
    REQUIRE(modeEntries[1].value == mode::slow);
    REQUIRE(modeEntries[1].name == "slow");
}

TEST_CASE("json(dto): HTTPLIB_NESTED_ENUM 类内嵌套枚举可映射", "[json][dto]")
{
    json_dto::with_nested_enum e;
    e.current = json_dto::with_nested_enum::mode::fast;

    auto jv = hjson::value_from(e);
    REQUIRE(jv.as_object().at("current") == "F");
    auto back = hjson::value_to<json_dto::with_nested_enum>(jv);
    REQUIRE(back.current == json_dto::with_nested_enum::mode::fast);

    // 独立嵌套枚举同样支持读写。
    using mode = json_dto::with_nested_enum::mode;
    REQUIRE(hjson::value_from(mode::fast) == "F");
    REQUIRE(hjson::value_to<mode>(boost::json::value("slow")) == mode::slow);
}

TEST_CASE("json(dto): HTTPLIB_ENUM_NUMERIC 枚举成员按底层整数读写", "[json][dto]")
{
    json_dto::with_numeric_enum e;
    e.lv = json_dto::level::high;
    e.flag_opt = json_dto::flag::on;
    e.flags = { json_dto::flag::off, json_dto::flag::on };

    auto jv = hjson::value_from(e);
    REQUIRE(jv.as_object().at("lv") == 3);
    REQUIRE(jv.as_object().at("flag_opt") == 1);
    auto const& flags = jv.as_object().at("flags").as_array();
    REQUIRE(flags.size() == 2);
    REQUIRE(flags.at(0) == 0);
    REQUIRE(flags.at(1) == 1);

    auto back = hjson::value_to<json_dto::with_numeric_enum>(jv);
    REQUIRE(back.lv == json_dto::level::high);
    REQUIRE(back.flag_opt.has_value());
    REQUIRE(*back.flag_opt == json_dto::flag::on);
    REQUIRE(back.flags == std::vector<json_dto::flag> { json_dto::flag::off, json_dto::flag::on });

    e.flag_opt = std::nullopt;
    auto null_jv = hjson::value_from(e);
    REQUIRE(null_jv.as_object().at("flag_opt").is_null());
    auto null_back = hjson::value_to<json_dto::with_numeric_enum>(null_jv);
    REQUIRE_FALSE(null_back.flag_opt.has_value());

    // 未匹配的枚举值写出仍退回底层整数。
    e.lv = static_cast<json_dto::level>(99);
    REQUIRE(hjson::value_from(e).as_object().at("lv") == 99);

    // 读入只接受已描述枚举值对应的整数：未知数字与枚举名文本都拒绝（含 optional 内）。
    auto bad_num = boost::json::parse(R"({"lv":99,"flag_opt":1,"flags":[]})");
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::with_numeric_enum>(bad_num), boost::system::system_error);
    auto bad_opt = boost::json::parse(R"({"lv":3,"flag_opt":7,"flags":[]})");
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::with_numeric_enum>(bad_opt), boost::system::system_error);
    auto bad_str = boost::json::parse(R"({"lv":"high","flag_opt":1,"flags":[]})");
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::with_numeric_enum>(bad_str), boost::system::system_error);
    auto bad_list = boost::json::parse(R"({"lv":3,"flag_opt":null,"flags":[0,2]})");
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::with_numeric_enum>(bad_list), boost::system::system_error);
}

TEST_CASE("json(dto): 独立枚举与容器包裹的枚举可直接 value_from / value_to", "[json][dto]")
{
    // 文本模式：独立枚举、optional / 序列 / map 里的枚举都应识别为可映射类型。
    REQUIRE(hjson::value_from(json_dto::color::green) == "G");
    REQUIRE(hjson::value_from(json_dto::color::blue) == "blue");
    REQUIRE(hjson::value_to<json_dto::color>(boost::json::value("G")) == json_dto::color::green);
    REQUIRE(hjson::value_to<json_dto::color>(boost::json::value("blue")) == json_dto::color::blue);

    auto opt = hjson::value_from(std::optional<json_dto::color>(json_dto::color::green));
    REQUIRE(opt == "G");
    auto opt_back = hjson::value_to<std::optional<json_dto::color>>(opt);
    REQUIRE(opt_back.has_value());
    REQUIRE(*opt_back == json_dto::color::green);

    auto vec = hjson::value_from(std::vector<json_dto::color> {json_dto::color::green, json_dto::color::blue});
    REQUIRE(vec.as_array() == boost::json::array {"G", "blue"});
    auto vec_back = hjson::value_to<std::vector<json_dto::color>>(vec);
    REQUIRE(vec_back == std::vector<json_dto::color> {json_dto::color::green, json_dto::color::blue});

    // 数字模式：独立枚举同样按底层整数读写，未知值拒绝。
    REQUIRE(hjson::value_from(json_dto::level::high) == 3);
    REQUIRE(hjson::value_from(json_dto::flag::on) == 1);
    REQUIRE(hjson::value_to<json_dto::level>(boost::json::value(3)) == json_dto::level::high);
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::level>(boost::json::value(99)), boost::system::system_error);
    REQUIRE_THROWS_AS(hjson::value_to<json_dto::level>(boost::json::value("high")), boost::system::system_error);
}

TEST_CASE("json(dto): optional-like 与原始数组也能映射", "[json][dto]")
{
    json_dto::with_boost_optional o;
    o.maybe = json_dto::inner {7, "x"};
    o.tint = json_dto::color::green;

    auto jv = hjson::value_from(o);
    REQUIRE(jv.as_object().at("maybe").as_object().count("innerCode") == 1);
    REQUIRE(jv.as_object().at("maybe").as_object().count("code") == 0);
    REQUIRE(jv.as_object().at("tint") == "G");

    auto back = hjson::value_to<json_dto::with_boost_optional>(jv);
    REQUIRE(back.maybe.has_value());
    REQUIRE(back.maybe->code == 7);
    REQUIRE(back.tint.has_value());
    REQUIRE(*back.tint == json_dto::color::green);

    // 空的 boost::optional 写成 null，读回 nullopt。
    json_dto::with_boost_optional empty;
    auto ejv = hjson::value_from(empty);
    REQUIRE(ejv.as_object().at("maybe").is_null());
    REQUIRE(ejv.as_object().at("tint").is_null());
    auto eback = hjson::value_to<json_dto::with_boost_optional>(ejv);
    REQUIRE_FALSE(eback.maybe.has_value());
    REQUIRE_FALSE(eback.tint.has_value());

    // 顶层 optional-like，以及数字模式枚举放在 boost::optional 里。
    boost::optional<json_dto::inner> top = json_dto::inner {8, "y"};
    auto tjv = hjson::value_from(top);
    REQUIRE(tjv.as_object().count("innerLabel") == 1);
    auto tback = hjson::value_to<boost::optional<json_dto::inner>>(tjv);
    REQUIRE(tback.has_value());
    REQUIRE(tback->label == "y");

    boost::optional<json_dto::level> lv = json_dto::level::high;
    auto lvjv = hjson::value_from(lv);
    REQUIRE(lvjv == 3);
    auto lvback = hjson::value_to<boost::optional<json_dto::level>>(lvjv);
    REQUIRE(lvback.has_value());
    REQUIRE(*lvback == json_dto::level::high);

    // 原始 C 数组属于 is_sequence_like，顶层 value_from 按序列递归别名。
    json_dto::inner arr[2] = {{1, "a"}, {2, "b"}};
    auto ajv = hjson::value_from(arr);
    REQUIRE(ajv.is_array());
    REQUIRE(ajv.as_array().size() == 2);
    REQUIRE(ajv.as_array()[0].as_object().count("innerCode") == 1);
    REQUIRE(ajv.as_array()[1].as_object().at("innerLabel") == "b");
}

TEST_CASE("json(dto): variant 顶层与成员均按 Boost.JSON 原行为透传", "[json][dto]")
{
    // 已描述枚举与 described 类型都能放进 variant；别名不改写内部键，也不做数字模式改写。
    std::variant<json_dto::color, int> ec = json_dto::color::green;
    REQUIRE(hjson::value_from(ec) == "green");
    auto eback = hjson::value_to<std::variant<json_dto::color, int>>(boost::json::value("green"));
    REQUIRE(std::holds_alternative<json_dto::color>(eback));
    REQUIRE(std::get<json_dto::color>(eback) == json_dto::color::green);

    std::variant<json_dto::inner, int> vc = json_dto::inner {9, "z"};
    auto vjv = hjson::value_from(vc);
    REQUIRE(vjv.is_object());
    REQUIRE(vjv.as_object().count("code") == 1);      // 保持 Boost.JSON 原成员名
    REQUIRE(vjv.as_object().count("innerCode") == 0); // 不改写成别名
    auto vback = hjson::value_to<std::variant<json_dto::inner, int>>(vjv);
    REQUIRE(std::holds_alternative<json_dto::inner>(vback));
    REQUIRE(std::get<json_dto::inner>(vback).label == "z");
}

TEST_CASE("json(dto): value_to 支持右值（就地改写，免深拷贝）", "[json][dto]")
{
    auto r = hjson::value_to<json_dto::renamed>(
        boost::json::parse(R"({"userId":5,"nickName":"eve","score":1.5})"));
    REQUIRE(r.id == 5);
    REQUIRE(r.name == "eve");
    REQUIRE(r.score.has_value());
    REQUIRE(*r.score == 1.5);
}

TEST_CASE("json(dto): 外层无别名时内层别名仍生效", "[json][dto]")
{
    // holder 自身没有 HTTPLIB_DTO_ALIAS，只有成员类型 inner 带别名：
    // 「整树是否含别名」的判定必须递归到嵌套类型，不能退化成「只查本层」。
    json_dto::holder h;
    h.one = json_dto::inner {1, "a"};
    h.many = {{2, "b"}};

    auto jv = hjson::value_from(h);
    auto const& top = jv.as_object();
    REQUIRE(top.count("one") == 1); // 外层没有别名，保持成员名
    REQUIRE(top.at("one").as_object().count("innerCode") == 1);
    REQUIRE(top.at("many").as_array().at(0).as_object().count("innerLabel") == 1);

    auto back = hjson::value_to<json_dto::holder>(jv);
    REQUIRE(back.one.code == 1);
    REQUIRE(back.many.at(0).label == "b");
}

TEST_CASE("json(dto): HTTPLIB_DTO_COLUMN skip_read / skip_write", "[json][dto]")
{
    json_dto::skipped s;
    s.id = 7;
    s.secret = "top-secret";
    s.local_only = "lo";
    s.remote_only = "ro";

    auto jv = hjson::value_from(s);
    REQUIRE(jv.as_object().at("id") == 7);
    REQUIRE_FALSE(has_key(jv, "secret"));           // skip_write 不输出
    REQUIRE_FALSE(has_key(jv, "token"));            // 别名同样不输出
    REQUIRE_FALSE(has_key(jv, "local_only"));       // 只 skip_write，不输出
    REQUIRE(has_key(jv, "remote_only"));            // 只 skip_read，写出保留
    REQUIRE(jv.as_object().at("remote_only") == "ro");

    // 读侧跳过成员：输入里存在也忽略，不存在也不报缺字段。
    auto from_full = boost::json::parse(
        R"({"id":5,"token":"leak","secret":"leak2","local_only":"custom","remote_only":"ignored"})");
    auto r = hjson::value_to<json_dto::skipped>(from_full);
    REQUIRE(r.id == 5);
    REQUIRE(r.secret == "default-secret");
    REQUIRE(r.local_only == "custom");
    REQUIRE(r.remote_only == "default-ro");

    auto from_sparse = boost::json::parse(R"({"id":6,"local_only":"custom2"})");
    auto r2 = hjson::value_to<json_dto::skipped>(from_sparse);
    REQUIRE(r2.id == 6);
    REQUIRE(r2.secret == "default-secret");
    REQUIRE(r2.local_only == "custom2");
    REQUIRE(r2.remote_only == "default-ro");

    // 右值重载同样走 skip_read 处理。
    auto r3 = hjson::value_to<json_dto::skipped>(
        boost::json::parse(R"({"id":8,"local_only":"custom3","token":"x"})"));
    REQUIRE(r3.secret == "default-secret");
    REQUIRE(r3.local_only == "custom3");
    REQUIRE(r3.remote_only == "default-ro");
}

TEST_CASE("json(dto): HTTPLIB_DTO_COLUMN 嵌套与全部跳过", "[json][dto]")
{
    json_dto::skip_outer o;
    o.one.keep = 1;
    o.one.hidden = "h1";
    o.many.push_back(json_dto::skip_inner {2, "h2"});

    auto jv = hjson::value_from(o);
    REQUIRE(has_key(jv, "one"));
    REQUIRE_FALSE(has_key(jv.as_object().at("one"), "hidden"));
    REQUIRE_FALSE(has_key(jv.as_object().at("one"), "hiddenField"));
    REQUIRE_FALSE(has_key(jv.as_object().at("many").as_array().at(0), "hidden"));
    REQUIRE(jv.as_object().at("one").as_object().at("keep") == 1);

    // 嵌套对象缺少 skip_read 字段也能反序列化，成员保留默认值。
    auto input = boost::json::parse(R"({"one":{"keep":10},"many":[{"keep":20}]})");
    auto back = hjson::value_to<json_dto::skip_outer>(input);
    REQUIRE(back.one.keep == 10);
    REQUIRE(back.one.hidden == "hidden-default");
    REQUIRE(back.many.size() == 1);
    REQUIRE(back.many[0].keep == 20);
    REQUIRE(back.many[0].hidden == "hidden-default");

    json_dto::skip_all all;
    all.name = "set";
    auto empty = hjson::value_from(all);
    REQUIRE(empty.is_object());
    REQUIRE(empty.as_object().empty());
    auto back_all = hjson::value_to<json_dto::skip_all>(empty);
    REQUIRE(back_all.name == "fallback");
}

TEST_CASE("json(dto): skip_write 成员不参与序列化", "[json][dto]")
{
    json_dto::write_probe_calls = 0;
    json_dto::skip_probe_holder h;
    h.id = 3;
    h.probe.value = 1;
    h.probes.push_back(json_dto::write_probe {2});

    auto jv = hjson::value_from(h);
    REQUIRE(json_dto::write_probe_calls == 0);
    REQUIRE(jv.as_object().at("id") == 3);
    REQUIRE_FALSE(has_key(jv, "probe"));
    REQUIRE_FALSE(has_key(jv, "probes"));
}

TEST_CASE("json(dto): try_value_to 与 value_to 对齐 boost", "[json][dto]")
{
    json_dto::renamed input;
    input.id = 11;
    input.name = "alice";
    input.score = 3.5;
    auto jv = hjson::value_from(input);

    auto tried = hjson::try_value_to<json_dto::renamed>(jv);
    REQUIRE(tried.has_value());
    REQUIRE(tried->id == 11);
    REQUIRE(tried->name == "alice");
    REQUIRE(tried->score == 3.5);

    auto moved = hjson::try_value_to<json_dto::renamed>(std::move(jv));
    REQUIRE(moved.has_value());
    REQUIRE(moved->name == "alice");

    boost::json::value bad = { { "id", 1 } };
    auto failed = hjson::try_value_to<json_dto::renamed>(bad);
    REQUIRE_FALSE(failed.has_value());
    REQUIRE(failed.error());
    REQUIRE_THROWS_AS((hjson::value_to<json_dto::renamed>(bad)), boost::system::system_error);
}
