#pragma once
#include <chrono>
#include <random>
#include <string>

namespace httplib::detail
{

    /// \brief 生成 multipart 边界串：时间戳 + 随机数，够唯一即可。
    /// \details multipart 的读（multipart_parser）、写（body_writer）与 server 的
    ///          multipart 响应共用同一个边界生成规则，故放在 body 层。
    inline std::string
    generate_boundary()
    {
        auto now = std::chrono::system_clock::now().time_since_epoch();
        auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();

        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<int> dist(100000, 999999);

        return "----------------" + std::to_string(millis) + std::to_string(dist(gen));
    }

} // namespace httplib::detail
