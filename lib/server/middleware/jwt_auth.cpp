#include "httplib/server/middleware/jwt_auth.hpp"
#include "httplib/jwt.hpp"
#include "httplib/server/request.hpp"
#include "httplib/server/response.hpp"
#ifdef HTTPLIB_ENABLED_JWT
#include "httplib/util/string_util.hpp"
#include <spdlog/spdlog.h>
#include <string>

namespace httplib::server::middleware
{

    /// \brief 配置期状态：jwt::verifier 在构造期随算法一次性配好。
    ///
    /// jwt-cpp 的 verifier::verify() 是 const 且全程只读（无共享可变状态），
    /// 因此同一个 verifier 可以跨并发请求复用；每个请求只剩一次 token 解析拷贝。
    struct jwt_auth_middleware::impl
    {
        jwt::verifier verifier;
        std::string scheme = "Bearer";
        std::string header_name;
    };

    jwt_auth_middleware::jwt_auth_middleware(jwt::algorithm const& alg) : impl_(std::make_unique<impl>())
    {
        impl_->verifier.allow_algorithm(alg);
    }
    jwt_auth_middleware::jwt_auth_middleware(jwt_auth_middleware const& other)
        : impl_(std::make_unique<impl>(*other.impl_))
    {
    }
    jwt_auth_middleware::jwt_auth_middleware(jwt_auth_middleware&&) noexcept = default;
    jwt_auth_middleware::~jwt_auth_middleware() = default;
    jwt_auth_middleware&
    jwt_auth_middleware::operator=(jwt_auth_middleware const& other)
    {
        if (this != &other)
        {
            impl_ = std::make_unique<impl>(*other.impl_);
        }
        return *this;
    }
    jwt_auth_middleware& jwt_auth_middleware::operator=(jwt_auth_middleware&&) noexcept = default;

    jwt_auth_middleware&
    jwt_auth_middleware::with_issuer(std::string_view iss)
    {
        impl_->verifier.with_issuer(iss);
        return *this;
    }

    jwt_auth_middleware&
    jwt_auth_middleware::with_audience(std::string_view aud)
    {
        impl_->verifier.with_audience(aud);
        return *this;
    }

    jwt_auth_middleware&
    jwt_auth_middleware::with_scheme(std::string_view scheme)
    {
        impl_->scheme = scheme;
        return *this;
    }

    jwt_auth_middleware&
    jwt_auth_middleware::with_header_name(std::string_view name)
    {
        impl_->header_name = name;
        return *this;
    }

    bool
    jwt_auth_middleware::before(request& req, response& resp)
    {
        auto& p = *impl_;
        std::string_view token;

        if (!p.header_name.empty())
        {
            if (token = req[p.header_name]; token.empty())
            {
                resp.set_error_content(http::status::unauthorized);
                return false;
            }
        }
        else
        {
            auto auth = req[http::field::authorization];
            auto prefix = p.scheme + " ";
            if (!httplib::util::istarts_with(auth, prefix))
            {
                resp.set_error_content(http::status::unauthorized);
                return false;
            }
            token = auth.substr(prefix.size());
        }

        auto result = jwt::decode(token);
        if (result.has_error())
        {
            resp.set_error_content(http::status::unauthorized);
            return false;
        }

        boost::system::error_code ec;
        p.verifier.verify(result.value(), ec);
        if (ec)
        {
            resp.set_error_content(http::status::unauthorized);
            return false;
        }

        req.data().store(std::move(result.value()));
        return true;
    }

} // namespace httplib::server::middleware

#else // !HTTPLIB_ENABLED_JWT —— 运行期失效桩（公共头恒定声明，未启用构建经此收口）

#include <boost/system/error_code.hpp>
#include <boost/system/system_error.hpp>
#include <memory>

namespace httplib::server::middleware
{
    // PIMPL 替身（同 lib/jwt 各文件桩的说明）
    // 空壳可构造，能力不可用体现在 with_* / before() 入口。
    class jwt_auth_middleware::impl
    {
    };

    jwt_auth_middleware::jwt_auth_middleware(jwt::algorithm const&) : impl_(std::make_unique<impl>()) {}
    jwt_auth_middleware::jwt_auth_middleware(jwt_auth_middleware const&) : impl_(std::make_unique<impl>()) {}
    jwt_auth_middleware&
    jwt_auth_middleware::operator=(jwt_auth_middleware const&)
    {
        return *this;
    }
    jwt_auth_middleware::jwt_auth_middleware(jwt_auth_middleware&&) noexcept = default;
    jwt_auth_middleware& jwt_auth_middleware::operator=(jwt_auth_middleware&&) noexcept = default;
    jwt_auth_middleware::~jwt_auth_middleware() = default;

    // with_* 静默无操作：before() 仍抛 not_enabled 拒绝请求，不会误放行。
    jwt_auth_middleware&
    jwt_auth_middleware::with_issuer(std::string_view)
    {
        return *this;
    }
    jwt_auth_middleware&
    jwt_auth_middleware::with_audience(std::string_view)
    {
        return *this;
    }
    jwt_auth_middleware&
    jwt_auth_middleware::with_scheme(std::string_view)
    {
        return *this;
    }
    jwt_auth_middleware&
    jwt_auth_middleware::with_header_name(std::string_view)
    {
        return *this;
    }

    bool
    jwt_auth_middleware::before(request&, response&)
    {
        // 必须拒绝：静默返回 true 会放行未鉴权请求（fail-open）。
        throw boost::system::system_error(jwt::make_error_code(jwt::error::not_enabled));
    }

} // namespace httplib::server::middleware
#endif // HTTPLIB_ENABLED_JWT
