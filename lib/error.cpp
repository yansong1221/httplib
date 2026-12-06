#include "httplib/error.hpp"

#include "httplib/body_error.hpp"
#include <string>

namespace httplib
{
    namespace
    {
        struct error_category : boost::system::error_category
        {
            char const*
            name() const noexcept override
            {
                return "httplib";
            }

            std::string
            message(int ev) const override
            {
                switch (static_cast<error>(ev))
                {
                    case error::not_found:
                        return "not found";
                    case error::invalid_value:
                        return "value cannot be converted to the requested type";
                }
                return "unknown error";
            }
        };

        struct body_error_category : boost::system::error_category
        {
            char const*
            name() const noexcept override
            {
                return "httplib.body";
            }

            std::string
            message(int ev) const override
            {
                switch (static_cast<body_error>(ev))
                {
                    case body_error::not_read:
                        return "body has not been read";
                    case body_error::type_mismatch:
                        return "body type mismatch";
                    case body_error::already_streamed:
                        return "body has already been streamed";
                }
                return "unknown body error";
            }
        };

        boost::system::error_category const&
        httplib_category() noexcept
        {
            static error_category cat;
            return cat;
        }

        boost::system::error_category const&
        body_category() noexcept
        {
            static body_error_category cat;
            return cat;
        }
    } // namespace

    boost::system::error_code
    make_error_code(error e)
    {
        return { static_cast<int>(e), httplib_category() };
    }

    boost::system::error_code
    make_error_code(body_error e)
    {
        return { static_cast<int>(e), body_category() };
    }
} // namespace httplib
