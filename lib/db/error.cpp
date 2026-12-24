#include "httplib/db/error.hpp"
#include <string>

namespace httplib::db
{
    namespace
    {
        struct error_category : boost::system::error_category
        {
            char const*
            name() const noexcept override
            {
                return "httplib.db";
            }
            std::string
            message(int ev) const override
            {
                switch (static_cast<error>(ev))
                {
                    case error::unbound_parameter:
                        return "a statement placeholder has no bound value";
                    case error::parameter_count_mismatch:
                        return "positional parameter count does not match the placeholders";
                    case error::mixed_parameters:
                        return "cannot mix positional and named parameters";
                    case error::duplicate_parameter:
                        return "duplicate named parameter when combining SQL fragments";
                    case error::multi_statement_not_supported:
                        return "parameterized multi-statement SQL is not supported";
                    case error::column_not_found:
                        return "no such column in the result set";
                    case error::type_mismatch:
                        return "value cannot be converted to the requested type";
                    case error::null_value:
                        return "unexpected NULL value";
                    case error::too_many_rows:
                        return "result set has more rows than the fixed-size array holds";
                    case error::not_initialized:
                        return "session is not connected or the statement is not prepared";
                    case error::acquire_timeout:
                        return "timed out acquiring a connection from the pool";
                    case error::unknown_backend:
                        return "unknown database backend";
                    case error::pool_closed:
                        return "connection pool is shut down";
                    case error::connection_failed:
                        return "connection factory returned no session";
                    case error::invalid_identifier:
                        return "invalid SQL identifier";
                    case error::identifier_count_mismatch:
                        return "identifier count does not match the named placeholders";
                    case error::unbound_identifier:
                        return "a named identifier placeholder has no bound value";
                    case error::duplicate_identifier:
                        return "duplicate named identifier when combining SQL fragments";
                    case error::deadlock:
                        return "transaction deadlock or serialization failure";
                    case error::lock_timeout:
                        return "lock wait timeout";
                    case error::connection_lost:
                        return "connection lost; the statement may or may not have been applied";
                    case error::outcome_unknown:
                        return "commit outcome unknown: the connection was lost while committing";
                    case error::invalid_retry_scope:
                        return "statement-level retry is not allowed inside a transaction";
                }
                return "unknown error";
            }
        };

        boost::system::error_category const&
        db_category() noexcept
        {
            static error_category cat;
            return cat;
        }
    } // namespace

    boost::system::error_code
    make_error_code(error e)
    {
        return { static_cast<int>(e), db_category() };
    }
} // namespace httplib::db
