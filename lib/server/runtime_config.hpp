#pragma once
#include "httplib/http/form_data.hpp"
#include "httplib/server/server.hpp"
#include "util/snapshot_store.hpp"
#include <memory>
#include <spdlog/spdlog.h>

namespace httplib::server
{
    /**
     * @brief 服务端运行期可替换配置的不可变快照。
     *
     * 标量配置（超时、header/body 限制）直接使用原子量；本结构只收拢需要整体
     * 发布的指针/函数/结构体配置。一个请求开始时取一次快照指针，整个请求内
     * 看到的是同一份一致配置。
     */
    struct runtime_config
    {
        std::shared_ptr<spdlog::logger> logger;
        http_server::compress_predicate compress;
        httplib::form_data::param form_data;
    };

    using runtime_config_store = httplib::detail::snapshot_store<runtime_config>;
} // namespace httplib::server
