#include "http/error.h"

#include <string>

namespace httplib::detail
{
    namespace
    {
        struct http_error_category : boost::system::error_category
        {
            char const*
            name() const noexcept override
            {
                return "httplib.http";
            }

            std::string
            message(int ev) const override
            {
                switch (static_cast<http_error>(ev))
                {
                    case http_error::partial_message:
                        return "partial message";
                    case http_error::need_buffer:
                        return "need buffer";
                    case http_error::end_of_stream:
                        return "end of stream";
                    case http_error::buffer_overflow:
                        return "buffer overflow";
                    case http_error::field_limit:
                        return "field limit";
                    case http_error::header_limit:
                        return "header limit";
                    case http_error::body_limit:
                        return "body limit";
                    case http_error::bad_line_ending:
                        return "bad line ending";
                    case http_error::bad_method:
                        return "bad method";
                    case http_error::bad_target:
                        return "bad target";
                    case http_error::bad_version:
                        return "bad version";
                    case http_error::bad_status:
                        return "bad status";
                    case http_error::bad_reason:
                        return "bad reason";
                    case http_error::bad_field:
                        return "bad field";
                    case http_error::bad_value:
                        return "bad value";
                    case http_error::bad_content_length:
                        return "bad content length";
                    case http_error::bad_transfer_encoding:
                        return "bad transfer encoding";
                    case http_error::bad_chunk:
                        return "bad chunk";
                    case http_error::bad_chunk_extension:
                        return "bad chunk extension";
                    case http_error::bad_obs_fold:
                        return "bad obs-fold";
                    case http_error::short_read:
                        return "short read";
                    case http_error::unexpected_body:
                        return "unexpected body";
                    case http_error::unknown_method:
                        return "unknown method";
                }
                return "unknown http error";
            }
        };

        boost::system::error_category const&
        http_category() noexcept
        {
            static http_error_category cat;
            return cat;
        }
    } // namespace

    boost::system::error_code
    make_error_code(http_error e)
    {
        return { static_cast<int>(e), http_category() };
    }
} // namespace httplib::detail
