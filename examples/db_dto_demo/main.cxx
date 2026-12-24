// 演示：把数据库结果行的整行读取为结构体（BOOST_DESCRIBE + row::to / db::into）。
// 运行前需启用 SQLite 后端：-DHTTPLIB_ENABLED_DATABASE_SQLITE=ON（数据库核心始终编译）。
#include "httplib/db/runtime/session.hpp"
#include "httplib/db/sql/bind.hpp"
#include "httplib/db/value/into.hpp"
#include "httplib/dto.hpp"
#include <array>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/asio/use_future.hpp>
#include <boost/describe/class.hpp>
#include <boost/json.hpp>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

namespace db = httplib::db;
namespace net = httplib::net;

/// 地址：列里存 JSON 文本。数据库层只把列读成 json::value，
/// 解释成 address 是调用方用 Boost.JSON 的事，库里不做特殊处理。
struct address
{
    std::string city;
    std::string zip;
};
BOOST_DESCRIBE_STRUCT(address, (), (city, zip))

/// 整行 DTO：成员名默认即列名。描述 + 登记一次写完（缺登记时 db::into / row::to 编译期报错）。
struct user
{
    int64_t id = 0;
    std::string name;
    std::optional<double> score;
    boost::json::value addr; // JSON 列原文；需要结构体时自己 value_to
};
HTTPLIB_DTO(user, (), (id, name, score, addr))

static net::awaitable<void>
run_demo(net::any_io_executor ex)
{
    auto sess = co_await db::session::connect(ex, "sqlite", "db=:memory:");
    co_await sess.query("CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, score REAL, addr TEXT)");

    co_await sess.query("INSERT INTO users VALUES (:id, :name, :score, :addr)",
                        db::bind("id", 1), db::bind("name", std::string("alice")), db::bind("score", 9.5),
                        db::bind("addr", std::string(R"({"city":"Shanghai","zip":"200001"})")));
    co_await sess.query("INSERT INTO users VALUES (:id, :name, :score, :addr)",
                        db::bind("id", 2), db::bind("name", std::string("bob")),
                        db::bind("score", std::optional<double> {}), // NULL
                        db::bind("addr", std::string(R"({"city":"Beijing","zip":"100000"})")));

    // 全部行 -> std::vector<user>
    std::vector<user> users;
    co_await sess.query("SELECT id, name, score, addr FROM users ORDER BY id", db::into(users));
    std::cout << "vector<user>:\n";
    for (auto const& u : users)
    {
        // JSON 列 -> 结构体：用 Boost.JSON 现成的 value_to，库里不掺和。
        auto a = boost::json::value_to<address>(u.addr);
        std::cout << "  " << u.id << "  " << u.name << "  "
                  << (u.score ? std::to_string(*u.score) : std::string("NULL")) << "  " << a.city << '/' << a.zip
                  << '\n';
    }

    // 第一行 -> std::optional<user>
    std::optional<user> first;
    co_await sess.query("SELECT id, name, score, addr FROM users WHERE id = :id", db::bind("id", 2),
                        db::into(first));
    if (first)
    {
        std::cout << "optional<user>: " << first->name << " ("
                  << boost::json::value_to<address>(first->addr).city << ")\n";
    }

    // 固定长度数组 -> std::array<user, 2>
    std::array<user, 2> arr {};
    co_await sess.query("SELECT id, name, score, addr FROM users ORDER BY id", db::into(arr));
    std::cout << "array[1]: " << arr[1].name << " (" << boost::json::value_to<address>(arr[1].addr).city << ")\n";
}

int
main()
{
    try
    {
        // thread_pool 自带工作线程；io_context 不自带，若用 io_context 需另起线程跑 run()。
        net::thread_pool pool(1);
        net::co_spawn(pool.get_executor(), run_demo(pool.get_executor()), net::use_future).get();
    }
    catch (std::exception const& e)
    {
        std::cerr << "db_dto_demo failed: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
