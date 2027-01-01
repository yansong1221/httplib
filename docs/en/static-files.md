# Static File Serving

> Back to [README](../../README.md)


```cpp
#include <httplib/server/mount_point_entry.hpp>

server::mount_point_entry mp("/static", "/var/www");
mp.set_enabled_directory(true);
mp.set_directory_format(server::mount_point_entry::dir_format_type::html);   // or json
mp.set_default_document_name({ "index.html" });
mp.set_precompressed(true);   // optional: prefer precompressed .br / .gz siblings
router.set_static_mount_point(std::move(mp));

// Or mount a directory with middleware
router.set_static_mount_point("/secure-storage", "/data",
    middleware::basic_auth_middleware{...});
```

Calling `set_static_mount_point()` on a `router.group()` child handle prefixes the mount point with the group path and applies the group middleware to the mounted files.

With `set_precompressed(true)`, serving a static file also checks for `.br` / `.gz` sibling files next to the original and, according to `Accept-Encoding` q-values, sends the matching precompressed file directly. `Content-Type` still comes from the original extension, and the response carries `Content-Encoding` plus `Vary: Accept-Encoding`. Range requests fall back to the original file, and every request resolves the current on-disk files (no content cache).

A URL without a trailing `/` is redirected with 301 only when the directory exists. If directory
listing is disabled and the directory has no default document, no redirect is issued and the request
fails with 404 (the slash-less URL does not name a servable file, and this also avoids revealing the
directory's existence). A trailing `/` always means a directory request (default document or
listing); when listing is disabled and there is no default document it returns 403, and a file
followed by `/` returns 404.
A decoded `%2F` inside a segment is rejected with 400 instead of becoming a filesystem separator.
