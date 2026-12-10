#pragma once
#include "httplib/export.hpp"
#include <cstddef>
#include <filesystem>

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
    namespace fs = std::filesystem;

} // namespace httplib
