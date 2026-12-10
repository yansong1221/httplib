#pragma once
/// \brief 解析后的 JWT token。
///
/// base64URL 与 JSON 解析完全委托 jwt-cpp；本类不抛出解析异常，
/// 失败信息经 get_error() / decode() 报告。

#include "httplib/config.hpp"
#include "httplib/jwt/error.hpp"
#include <boost/json/value.hpp>
#include <boost/json/value_to.hpp>
#include <boost/system/error_code.hpp>
#include <boost/system/result.hpp>
#include <boost/system/system_error.hpp>
#include <chrono>
#include <concepts>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <utility>

namespace httplib::jwt
{

    class builder;
    class algorithm;
    class verifier;

    class HTTPLIB_API decoded_jwt
    {
      public:
        /// \brief 解析三段式 token。
        ///
        /// 除 std::bad_alloc 外不抛出。token 不是合法 JWT、缺 alg 或 alg
        /// 不是字符串时保持空对象，原因记录在 get_error()。
        ///
        /// \param token token 文本
        decoded_jwt(std::string_view token);
        decoded_jwt(decoded_jwt const& other);
        decoded_jwt& operator=(decoded_jwt const& other);
        decoded_jwt(decoded_jwt&& other) noexcept;
        decoded_jwt& operator=(decoded_jwt&& other) noexcept;
        ~decoded_jwt();

        /// \brief 解析失败原因；成功时为空。
        boost::system::error_code get_error() const;

        /// \brief payload 部分的 JSON 镜像。
        boost::json::value get_payload() const;
        /// \brief header 部分的 JSON 镜像。
        boost::json::value get_header() const;
        /// \brief 原始 token 文本。
        std::string_view get_token() const;
        /// \brief 签名部分的 base64url 文本段（验签比对时解码为原始字节）。
        std::string_view get_signature() const;
        /// \brief header 中的 alg 值；解析失败时为空串。
        std::string_view get_algorithm() const;

        /// \brief 标准注册 claim 是否存在。
        bool has_issuer() const;
        bool has_subject() const;
        bool has_audience() const;
        bool has_id() const;
        bool has_issued_at() const;
        bool has_not_before() const;
        bool has_expires_at() const;
        bool has_type() const;

        /// \name 标准注册 claim 的值
        /// 带 \p ec 的重载失败时不抛异常：把错误码写入 \p ec 并返回默认构造值；
        /// 无 \p ec 的重载失败抛 \c boost::system::system_error。
        /// aud 为多值时以逗号连接返回。
        /// @{
        std::string get_issuer(boost::system::error_code& ec) const;
        std::string get_issuer() const
        {
            boost::system::error_code ec;
            auto value = get_issuer(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::string get_subject(boost::system::error_code& ec) const;
        std::string get_subject() const
        {
            boost::system::error_code ec;
            auto value = get_subject(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::string get_audience(boost::system::error_code& ec) const;
        std::string get_audience() const
        {
            boost::system::error_code ec;
            auto value = get_audience(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::string get_id(boost::system::error_code& ec) const;
        std::string get_id() const
        {
            boost::system::error_code ec;
            auto value = get_id(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::string get_type(boost::system::error_code& ec) const;
        std::string get_type() const
        {
            boost::system::error_code ec;
            auto value = get_type(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::chrono::system_clock::time_point get_issued_at(boost::system::error_code& ec) const;
        std::chrono::system_clock::time_point get_issued_at() const
        {
            boost::system::error_code ec;
            auto value = get_issued_at(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::chrono::system_clock::time_point get_not_before(boost::system::error_code& ec) const;
        std::chrono::system_clock::time_point get_not_before() const
        {
            boost::system::error_code ec;
            auto value = get_not_before(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        std::chrono::system_clock::time_point get_expires_at(boost::system::error_code& ec) const;
        std::chrono::system_clock::time_point get_expires_at() const
        {
            boost::system::error_code ec;
            auto value = get_expires_at(ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }
        /// @}

        /// \brief 按 key 取 payload claim 并解析为 T。
        /// 带 \p ec 的重载失败时不抛异常：把错误码写入 \p ec 并返回默认构造值——
        /// token 解析失败时写 token 自身的错误（如 \c invalid_token，JWT 能力未启用时
        /// 为 \c not_enabled），缺 claim / 类型不符写 \c claim_mismatch。
        /// 无 \p ec 的重载失败抛 \c boost::system::system_error，错误码与 \p ec 重载一致；
        /// 内存分配失败（\c std::bad_alloc）原样透出，不转换成 claim_mismatch。
        template <typename T>
        T
        get_payload_claim(std::string_view key, boost::system::error_code& ec) const
        {
            ec.clear();
            if (auto token_error = get_error())
            {
                ec = token_error;
                return T {};
            }
            auto payload = get_payload();
            if (!payload.is_object() || !payload.as_object().contains(key))
            {
                ec = make_error_code(error::claim_mismatch);
                return T {};
            }
            try
            {
                return boost::json::value_to<T>(payload.at(key));
            }
            catch (std::bad_alloc const&)
            {
                throw;
            }
            catch (std::exception const&)
            {
                ec = make_error_code(error::claim_mismatch);
                return T {};
            }
        }

        template <typename T>
        T
        get_payload_claim(std::string_view key) const
        {
            boost::system::error_code ec;
            auto value = get_payload_claim<T>(key, ec);
            if (ec)
            {
                throw boost::system::system_error(ec);
            }
            return value;
        }

        /// \brief 仅用 alg 比对签名，不校验 claims（claim 校验是 verifier 的职责）。
        ///
        /// \param alg 与签发者一致的算法
        /// \return 签名一致返回 true
        bool verify(algorithm const& alg) const;
        /// \brief 同上，失败原因经 `ec` 报告。
        bool verify(algorithm const& alg, boost::system::error_code& ec) const;

      private:
        friend class verifier;

        class impl;
        std::unique_ptr<impl> impl_;
    };

    /// \brief 解析 token；失败时返回携带 error::invalid_token 的空 result。
    HTTPLIB_API boost::system::result<decoded_jwt> decode(std::string_view token);
    template <std::convertible_to<std::string_view> S>
    boost::system::result<decoded_jwt>
    decode(S&& token)
    {
        return decode(std::string_view(std::forward<S>(token)));
    }

} // namespace httplib::jwt
