#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/buffer.hpp>
#include <memory>

namespace httplib::http
{
    /**
     * @brief 响应/请求体的一段字节及其生命周期租约。
     *
     * data 指向实际负载，keep_alive 为空表示借用的缓冲在这一次写出完成前由持有者
     * 保持有效（同步写/同一协程内）；非空时可由异步帧队列（HTTP/2 DATA 帧、HTTP/3
     * 流帧）持有，直到该段真正写完或丢弃再释放，源端可以继续生产下一段。
     */
    struct body_segment
    {
        net::const_buffer data;
        std::shared_ptr<void> keep_alive;
    };
} // namespace httplib::http
