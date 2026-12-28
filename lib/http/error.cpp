#include "http/error.h"

#include <string>

namespace httplib::http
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
                switch (static_cast<error>(ev))
                {
                    case error::partial_message:
                        return "partial message";
                    case error::need_buffer:
                        return "need buffer";
                    case error::end_of_stream:
                        return "end of stream";
                    case error::buffer_overflow:
                        return "buffer overflow";
                    case error::field_limit:
                        return "field limit";
                    case error::header_limit:
                        return "header limit";
                    case error::body_limit:
                        return "body limit";
                    case error::bad_line_ending:
                        return "bad line ending";
                    case error::bad_method:
                        return "bad method";
                    case error::bad_target:
                        return "bad target";
                    case error::bad_version:
                        return "bad version";
                    case error::bad_status:
                        return "bad status";
                    case error::bad_reason:
                        return "bad reason";
                    case error::bad_field:
                        return "bad field";
                    case error::bad_value:
                        return "bad value";
                    case error::bad_content_length:
                        return "bad content length";
                    case error::bad_transfer_encoding:
                        return "bad transfer encoding";
                    case error::bad_chunk:
                        return "bad chunk";
                    case error::bad_chunk_extension:
                        return "bad chunk extension";
                    case error::bad_obs_fold:
                        return "bad obs-fold";
                    case error::short_read:
                        return "short read";
                    case error::unexpected_body:
                        return "unexpected body";
                    case error::unknown_method:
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
    make_error_code(error e)
    {
        return { static_cast<int>(e), http_category() };
    }
} // namespace httplib::http
