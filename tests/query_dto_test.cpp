#include "httplib/query.hpp"
#include <boost/system/system_error.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace query_dto
{
    /// 覆盖标量 / optional / vector 三种成员形状，以及一个连字符别名。
    struct filter
    {
        int64_t page = 1;
        int64_t size = 20;
        std::optional<double> min_score;
        std::vector<std::string> tags;
        bool active = false;
        std::string sort = "id";
    };
    HTTPLIB_DTO(filter, (), (page, size, min_score, tags, active, sort))
    HTTPLIB_DTO_ALIAS(filter, size, "page-size")

    /// 基类成员带别名，派生类型读取时应沿用。
    struct base_query
    {
        int64_t tenant = 0;
    };
    HTTPLIB_DTO(base_query, (), (tenant))
    HTTPLIB_DTO_ALIAS(base_query, tenant, "tenant-id")

    struct derived_query : base_query
    {
        int64_t page = 1;
    };
    HTTPLIB_DTO(derived_query, (base_query), (page))

    /// 四种原子类型，用于核对文本约定。
    struct numbers
    {
        int64_t i = 0;
        double d = 0;
        bool b = false;
        std::string s;
    };
    HTTPLIB_DTO(numbers, (), (i, d, b, s))

    /// 成员参与标志：secret 读写都跳过，internal 只跳过写出，page 正常参与。
    struct skip_filter
    {
        int64_t page = 1;
        std::string secret = "keep";
        int64_t internal = 9;
    };
    HTTPLIB_DTO(skip_filter, (), (page, secret, internal))
    HTTPLIB_DTO_ALIAS(skip_filter, secret, "token")
    HTTPLIB_DTO_COLUMN(skip_filter, secret, httplib::query::skip_read | httplib::query::skip_write)
    HTTPLIB_DTO_COLUMN(skip_filter, internal, httplib::query::skip_write)

    /// 全部成员都跳过：from 返回默认值，to 返回空 params，不抛错。
    struct skip_all
    {
        int64_t page = 7;
    };
    HTTPLIB_DTO(skip_all, (), (page))
    HTTPLIB_DTO_COLUMN(skip_all, page, httplib::query::skip_read | httplib::query::skip_write)

    /// optional<vector>：区分缺 key 与传了（含空值）。
    struct optional_lists
    {
        std::optional<std::vector<int64_t>> ids;
        std::optional<std::vector<std::string>> labels;
    };
    HTTPLIB_DTO(optional_lists, (), (ids, labels))

    enum class sort_order : int16_t
    {
        asc = 0,
        desc = 1
    };
    HTTPLIB_ENUM(sort_order, asc, desc)
    HTTPLIB_ENUM_ALIAS(sort_order, asc, "UP", httplib::dto::query)
    HTTPLIB_ENUM_ALIAS(sort_order, desc, "down")

    /// 枚举成员按文本名读写（支持别名与作用域）。
    struct enum_query
    {
        sort_order order = sort_order::asc;
        std::optional<sort_order> fallback;
        std::vector<sort_order> history;
    };
    HTTPLIB_DTO(enum_query, (), (order, fallback, history))

    enum class numeric_order : int16_t
    {
        asc = -1,
        desc = 2
    };
    HTTPLIB_ENUM(numeric_order, asc, desc)
    HTTPLIB_ENUM_NUMERIC(numeric_order, httplib::dto::query)

    /// 数字模式枚举按底层整数文本读写。
    struct numeric_enum_query
    {
        numeric_order order = numeric_order::asc;
        std::optional<numeric_order> fallback;
        std::vector<numeric_order> history;
    };
    HTTPLIB_DTO(numeric_enum_query, (), (order, fallback, history))
} // namespace query_dto

using query_dto::filter;

TEST_CASE("query(dto): 成员名与 HTTPLIB_DTO_ALIAS 别名都可作为 key", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("page=3&page-size=50&min_score=9.5&tags=cpp&tags=rust&active=true&sort=name"));

    auto f = httplib::query::from<filter>(params);
    REQUIRE(f.page == 3);
    REQUIRE(f.size == 50);
    REQUIRE(f.min_score == 9.5);
    REQUIRE(f.tags.size() == 2);
    REQUIRE(f.tags[0] == "cpp");
    REQUIRE(f.tags[1] == "rust");
    REQUIRE(f.active);
    REQUIRE(f.sort == "name");
}

TEST_CASE("query(dto): 缺 optional key 得到 nullopt", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("page=3&page-size=50&tags=a&active=true&sort=name"));

    auto f = httplib::query::from<filter>(params);
    REQUIRE(f.page == 3);
    REQUIRE(f.size == 50);
    REQUIRE_FALSE(f.min_score.has_value());
    REQUIRE(f.tags.size() == 1);
    REQUIRE(f.tags[0] == "a");
    REQUIRE(f.active);
    REQUIRE(f.sort == "name");
}

TEST_CASE("query(dto): 缺非 optional key 报 not_found", "[query][dto]")
{
    httplib::query::params missing_scalar;
    REQUIRE(missing_scalar.decode("page-size=50&tags=a&active=true&sort=name"));
    auto bad_scalar = httplib::query::try_from<filter>(missing_scalar);
    REQUIRE_FALSE(bad_scalar.has_value());
    REQUIRE(bad_scalar.error() == httplib::make_error_code(httplib::error::not_found));

    try
    {
        (void)httplib::query::from<filter>(missing_scalar);
        FAIL("query::from<T>() should throw on a missing required key");
    }
    catch (boost::system::system_error const& e)
    {
        REQUIRE(e.code() == httplib::make_error_code(httplib::error::not_found));
    }

    httplib::query::params missing_list;
    REQUIRE(missing_list.decode("page=3&page-size=50&active=true&sort=name"));
    auto bad_list = httplib::query::try_from<filter>(missing_list);
    REQUIRE_FALSE(bad_list.has_value());
    REQUIRE(bad_list.error() == httplib::make_error_code(httplib::error::not_found));
}

TEST_CASE("query(dto): 多余的 key 被忽略", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("page=2&page-size=20&tags=t&active=false&sort=id&junk=1&junk=2&whatever=x"));

    auto f = httplib::query::from<filter>(params);
    REQUIRE(f.page == 2);
    REQUIRE(f.size == 20);
    REQUIRE(f.tags.size() == 1);
    REQUIRE(f.tags[0] == "t");
    REQUIRE_FALSE(f.active);
    REQUIRE(f.sort == "id");
}

TEST_CASE("query(dto): vector 收同名多值，标量取第一个", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("tags=cpp&tags=rust&page=1&page=2&page-size=20&active=false&sort=id"));

    auto f = httplib::query::from<filter>(params);
    REQUIRE(f.tags.size() == 2);
    REQUIRE(f.tags[0] == "cpp");
    REQUIRE(f.tags[1] == "rust");
    REQUIRE(f.page == 1);
}

TEST_CASE("query(dto): 值无法转换时报 invalid_value", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("page=abc&page-size=20&tags=t&active=false&sort=id"));

    auto bad = httplib::query::try_from<filter>(params);
    REQUIRE_FALSE(bad.has_value());
    REQUIRE(bad.error() == httplib::make_error_code(httplib::error::invalid_value));

    try
    {
        (void)httplib::query::from<filter>(params);
        FAIL("query::from<T>() should throw on an invalid value");
    }
    catch (boost::system::system_error const& e)
    {
        REQUIRE(e.code() == httplib::make_error_code(httplib::error::invalid_value));
    }
}

TEST_CASE("query(dto): 空 optional 与空 vector 不写键", "[query][dto]")
{
    filter f;
    f.page = 2;
    f.size = 50;
    f.active = true;
    f.sort = "name";
    f.tags = { "a", "b" };
    // min_score 留空

    auto params = httplib::query::to(f);
    REQUIRE(params.at<int64_t>("page") == 2);
    REQUIRE(params.at<int64_t>("page-size") == 50);
    REQUIRE(params.at<bool>("active"));
    REQUIRE(params.at("sort") == "name");
    REQUIRE(params.all("tags").size() == 2);
    REQUIRE_FALSE(params.has("min_score"));

    filter empty_tags;
    empty_tags.tags.clear();
    REQUIRE_FALSE(httplib::query::to(empty_tags).has("tags"));
}

TEST_CASE("query(dto): to 与 from 往返", "[query][dto]")
{
    filter f;
    f.page = 7;
    f.size = 33;
    f.min_score = 2.5;
    f.tags = { "x" };
    f.active = true;
    f.sort = "score";

    auto back = httplib::query::from<filter>(httplib::query::to(f));
    REQUIRE(back.page == f.page);
    REQUIRE(back.size == f.size);
    REQUIRE(back.min_score == f.min_score);
    REQUIRE(back.tags == f.tags);
    REQUIRE(back.active == f.active);
    REQUIRE(back.sort == f.sort);
}

TEST_CASE("query(dto): 枚举成员按文本名读写（支持别名与作用域）", "[query][dto]")
{
    httplib::query::params params;
    // 别名与原枚举名都接受：UP 是 query 作用域别名，down 是通用别名，asc 是原枚举名。
    REQUIRE(params.decode("order=down&history=UP&history=desc&history=asc"));
    auto q = httplib::query::from<query_dto::enum_query>(params);
    REQUIRE(q.order == query_dto::sort_order::desc);
    REQUIRE_FALSE(q.fallback.has_value());
    REQUIRE(q.history
            == std::vector<query_dto::sort_order> { query_dto::sort_order::asc, query_dto::sort_order::desc,
                                                    query_dto::sort_order::asc });

    query_dto::enum_query e;
    e.order = query_dto::sort_order::asc;
    e.fallback = query_dto::sort_order::desc;
    e.history = { query_dto::sort_order::desc };
    auto encoded = httplib::query::to(e);
    REQUIRE(encoded.at("order") == "UP");
    REQUIRE(encoded.at("fallback") == "down");
    REQUIRE(encoded.all("history").size() == 1);
    REQUIRE(encoded.all("history")[0] == "down");
    auto back = httplib::query::from<query_dto::enum_query>(encoded);
    REQUIRE(back.order == e.order);
    REQUIRE(back.fallback == e.fallback);
    REQUIRE(back.history == e.history);

    httplib::query::params bad;
    REQUIRE(bad.decode("order=sideways&history=asc"));
    auto invalid = httplib::query::try_from<query_dto::enum_query>(bad);
    REQUIRE_FALSE(invalid.has_value());
    REQUIRE(invalid.error() == httplib::make_error_code(httplib::error::invalid_value));

    // 枚举只认枚举名，不接受底层整数文本。
    httplib::query::params numeric;
    REQUIRE(numeric.decode("order=1&history=asc"));
    auto no_numeric = httplib::query::try_from<query_dto::enum_query>(numeric);
    REQUIRE_FALSE(no_numeric.has_value());
    REQUIRE(no_numeric.error() == httplib::make_error_code(httplib::error::invalid_value));

    // 未匹配的枚举值写出底层整数文本。
    query_dto::enum_query unmatched;
    unmatched.order = static_cast<query_dto::sort_order>(9);
    unmatched.history.clear();
    auto unmatched_encoded = httplib::query::to(unmatched);
    REQUIRE(unmatched_encoded.at("order") == "9");
}

TEST_CASE("query(dto): HTTPLIB_ENUM_NUMERIC 枚举按底层整数文本读写", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("order=2&history=-1&history=2"));
    auto q = httplib::query::from<query_dto::numeric_enum_query>(params);
    REQUIRE(q.order == query_dto::numeric_order::desc);
    REQUIRE_FALSE(q.fallback.has_value());
    REQUIRE(q.history
            == std::vector<query_dto::numeric_order> { query_dto::numeric_order::asc,
                                                       query_dto::numeric_order::desc });

    query_dto::numeric_enum_query e;
    e.order = query_dto::numeric_order::asc;
    e.fallback = query_dto::numeric_order::desc;
    e.history = { query_dto::numeric_order::desc };
    auto encoded = httplib::query::to(e);
    REQUIRE(encoded.at("order") == "-1");
    REQUIRE(encoded.at("fallback") == "2");
    REQUIRE(encoded.all("history").size() == 1);
    REQUIRE(encoded.all("history")[0] == "2");
    auto back = httplib::query::from<query_dto::numeric_enum_query>(encoded);
    REQUIRE(back.order == e.order);
    REQUIRE(back.fallback == e.fallback);
    REQUIRE(back.history == e.history);

    // 原枚举名文本与未描述数值均拒绝。
    httplib::query::params bad_name;
    REQUIRE(bad_name.decode("order=desc&history=-1"));
    auto invalid_name = httplib::query::try_from<query_dto::numeric_enum_query>(bad_name);
    REQUIRE_FALSE(invalid_name.has_value());
    REQUIRE(invalid_name.error() == httplib::make_error_code(httplib::error::invalid_value));

    httplib::query::params bad_num;
    REQUIRE(bad_num.decode("order=7&history=-1"));
    auto invalid_num = httplib::query::try_from<query_dto::numeric_enum_query>(bad_num);
    REQUIRE_FALSE(invalid_num.has_value());
    REQUIRE(invalid_num.error() == httplib::make_error_code(httplib::error::invalid_value));
}

TEST_CASE("query(dto): 继承成员沿用基类别名", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("tenant-id=42&page=7"));

    auto q = httplib::query::from<query_dto::derived_query>(params);
    REQUIRE(q.tenant == 42);
    REQUIRE(q.page == 7);
}

TEST_CASE("query(dto): bool 与数字的文本约定", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("i=-17&d=1.5&b=1&s=hi"));

    auto n = httplib::query::from<query_dto::numbers>(params);
    REQUIRE(n.i == -17);
    REQUIRE(n.d == 1.5);
    REQUIRE(n.b);
    REQUIRE(n.s == "hi");

    auto back = httplib::query::to(n);
    REQUIRE(back.at("b") == "true");
    REQUIRE(back.at<int64_t>("i") == -17);
    REQUIRE(back.at<double>("d") == 1.5);
}

TEST_CASE("query(dto): 空字符串仍写出键", "[query][dto]")
{
    query_dto::numbers n;
    n.s.clear();

    auto params = httplib::query::to(n);
    REQUIRE(params.has("s"));
    REQUIRE(params.at("s").empty());
    REQUIRE(httplib::query::from<query_dto::numbers>(params).s.empty());
}

TEST_CASE("query(dto): 表单体与查询串共用同一套映射", "[query][dto]")
{
    // req.as_form_urlencoded() 与 req.query_params() 都是 query_params，
    // 这里直接用 decode 模拟表单体内容。
    httplib::query::params form;
    REQUIRE(form.decode("tenant-id=9&page=4"));

    auto q = httplib::query::from<query_dto::derived_query>(form);
    REQUIRE(q.tenant == 9);
    REQUIRE(q.page == 4);
}

TEST_CASE("query(dto): HTTPLIB_DTO_COLUMN skip_read / skip_write", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("page=5&token=leak&internal=100"));

    auto f = httplib::query::from<query_dto::skip_filter>(params);
    REQUIRE(f.page == 5);
    REQUIRE(f.secret == "keep"); // skip_read 忽略输入（包括别名），保留默认值
    REQUIRE(f.internal == 100);

    auto out = httplib::query::to(f);
    REQUIRE(out.at<int64_t>("page") == 5);
    REQUIRE_FALSE(out.has("internal")); // skip_write 不写出
    REQUIRE_FALSE(out.has("token"));    // skip_write 不写出（别名为 token）
    REQUIRE_FALSE(out.has("secret"));

    httplib::query::params all_in;
    REQUIRE(all_in.decode("page=99"));
    auto ignored = httplib::query::from<query_dto::skip_all>(all_in);
    REQUIRE(ignored.page == 7);
    REQUIRE(httplib::query::to(ignored).entries().empty());
}

TEST_CASE("query(dto): optional<vector> 区分缺 key 与传值", "[query][dto]")
{
    httplib::query::params params;
    REQUIRE(params.decode("ids=1&ids=2&labels="));

    auto q = httplib::query::from<query_dto::optional_lists>(params);
    REQUIRE(q.ids.has_value());
    REQUIRE(q.ids->size() == 2);
    REQUIRE((*q.ids)[0] == 1);
    REQUIRE((*q.ids)[1] == 2);
    REQUIRE(q.labels.has_value());
    REQUIRE(q.labels->size() == 1);
    REQUIRE((*q.labels)[0].empty());

    httplib::query::params none;
    REQUIRE(none.decode("other=1"));
    auto absent = httplib::query::from<query_dto::optional_lists>(none);
    REQUIRE_FALSE(absent.ids.has_value());
    REQUIRE_FALSE(absent.labels.has_value());

    httplib::query::params bad;
    REQUIRE(bad.decode("ids=1&ids=x"));
    auto invalid = httplib::query::try_from<query_dto::optional_lists>(bad);
    REQUIRE_FALSE(invalid.has_value());
    REQUIRE(invalid.error() == httplib::make_error_code(httplib::error::invalid_value));
}

TEST_CASE("query(dto): optional<vector> 写出空 optional 与空 vector 都不写键", "[query][dto]")
{
    query_dto::optional_lists q;
    REQUIRE(httplib::query::to(q).entries().empty());

    q.ids = std::vector<int64_t> {};
    auto empty_list = httplib::query::to(q);
    REQUIRE_FALSE(empty_list.has("ids"));
    REQUIRE_FALSE(empty_list.has("labels"));

    q.ids = std::vector<int64_t> { 3, 4 };
    q.labels = std::vector<std::string> { "a", "" };
    auto out = httplib::query::to(q);
    auto ids = out.all<int64_t>("ids");
    REQUIRE(ids.size() == 2);
    REQUIRE(ids[0] == 3);
    REQUIRE(ids[1] == 4);
    auto labels = out.all("labels");
    REQUIRE(labels.size() == 2);
    REQUIRE(labels[0] == "a");
    REQUIRE(labels[1].empty());

    auto back = httplib::query::from<query_dto::optional_lists>(out);
    REQUIRE(back.ids == q.ids);
    REQUIRE(back.labels == q.labels);
}
