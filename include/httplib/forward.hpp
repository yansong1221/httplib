#pragma once
/// \file
/// \brief 第三方类型的前向声明与命名空间别名，不含任何重量级标准头。
/// \details
/// 只需要 \c net / \c ssl / \c tcp 别名，或 \c spdlog::logger 前向声明的 TU 包含本头即可；
/// 需要 \c fs（必然引入 `<filesystem>`）的场景用 \c httplib/config.hpp。
/// 这样公共头不会为了一个别名把 `<filesystem>` 带进每一个使用者。

namespace boost
{
    namespace asio
    {
        class io_context;
        namespace ip
        {
            class tcp;
        }
        namespace ssl
        {
        }
    } // namespace asio

} // namespace boost

namespace spdlog
{
    class logger;
}

namespace httplib
{
    namespace net = boost::asio;
    namespace ssl = boost::asio::ssl;
    using tcp = net::ip::tcp;

} // namespace httplib
