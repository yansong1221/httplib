# 静态文件服务

> 返回 [README](../../README.md)

```cpp
#include <httplib/server/mount_point_entry.hpp>

server::mount_point_entry mp("/static", "/var/www");
mp.set_enabled_directory(true);
mp.set_directory_format(server::mount_point_entry::dir_format_type::html);   // 或 json
mp.set_default_document_name({ "index.html" });
mp.set_precompressed(true);   // 可选：优先发送预压缩的 .br / .gz 兄弟文件
router.set_static_mount_point(std::move(mp));

// 或挂载目录并附带中间件
router.set_static_mount_point("/secure-storage", "/data",
    middleware::basic_auth_middleware{...});
```

在 `router.group()` 子路由上调用 `set_static_mount_point()` 时，挂载点会自动加上组前缀并继承组中间件。

开启 `set_precompressed(true)` 后，请求静态文件时会检查原始文件旁的 `.br` / `.gz` 兄弟文件，按 `Accept-Encoding` 的 q 值择优直接发送预压缩文件，`Content-Type` 仍按原始文件扩展名确定，并附带 `Content-Encoding` 与 `Vary: Accept-Encoding`。Range 请求回退原始文件；每次请求都会重新读取磁盘上的当前文件，不做内容缓存。

目录存在但 URL 没有尾 `/` 时返回 301 补齐；若目录列表已关闭且目录下没有默认文档，则不重定向，直接返回 404（无尾斜杠的 URL 不指向可服务的文件，也不暴露目录存在性）。目录不存在不会重定向。带尾 `/` 时只按目录处理（默认文档或目录列表），列表关闭且无默认文档时返回 403；文件加尾 `/` 返回 404。段内 `%2F` 不会被解释成目录分隔符，而是返回 400。
