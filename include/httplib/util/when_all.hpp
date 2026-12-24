#pragma once
#include "httplib/forward.hpp"
#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/awaitable.hpp>
#include <boost/asio/cancellation_type.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/deferred.hpp>
#include <boost/asio/experimental/parallel_group.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace httplib::util
{
    namespace detail
    {

        template <typename T>
        struct awaitable_result;

        template <typename R>
        struct awaitable_result<net::awaitable<R>>
        {
            using type = R;
        };

        template <typename T>
        using awaitable_result_t = typename awaitable_result<T>::type;

        template <typename T>
        struct is_awaitable : std::false_type
        {
        };

        template <typename R>
        struct is_awaitable<net::awaitable<R>> : std::true_type
        {
        };

        template <typename T>
        inline constexpr bool is_awaitable_v = is_awaitable<std::remove_cvref_t<T>>::value;

        template <typename T>
        struct is_vector : std::false_type
        {
        };

        template <typename T, typename Alloc>
        struct is_vector<std::vector<T, Alloc>> : std::true_type
        {
        };

        template <typename T>
        inline constexpr bool is_vector_v = is_vector<std::remove_cvref_t<T>>::value;

        // 惰性求值 + 兜底：返回类型在约束检查前就要成形，非法 F（如整个 vector）不能硬报错。
        template <typename F, bool = is_awaitable_v<F>, bool = std::invocable<F&>>
        struct op_result
        {
            using type = void;
        };

        template <typename F>
        struct op_result<F, true, false>
        {
            using type = awaitable_result_t<std::remove_cvref_t<F>>;
        };

        template <typename F>
        struct op_result<F, false, true>
        {
            using type = awaitable_result_t<std::invoke_result_t<F&>>;
        };

        template <typename F>
        using op_result_t = typename op_result<F>::type;

        template <typename R, bool = std::is_void_v<R>>
        struct result_impl;

        template <typename R>
        struct result_impl<R, true>
        {
            using type = void;
        };

        template <typename R>
        struct result_impl<R, false>
        {
            using type = std::vector<R>;
        };

        template <typename R>
        using result_t = typename result_impl<R>::type;

        template <typename R>
        using op_fn = std::move_only_function<net::awaitable<R>()>;

        /// 把 awaitable 或返回 awaitable 的 callable 统一成 op_fn<R>。
        template <typename F>
        auto
        make_op(F&& f)
        {
            using R = op_result_t<F>;
            if constexpr (is_awaitable_v<F>)
            {
                return [op = std::forward<F>(f)]() mutable -> net::awaitable<R>
                {
                    if constexpr (std::is_void_v<R>)
                    {
                        co_await std::move(op);
                    }
                    else
                    {
                        co_return co_await std::move(op);
                    }
                };
            }
            else if constexpr (std::is_void_v<R>)
            {
                return [fn = std::forward<F>(f)]() mutable -> net::awaitable<void>
                {
                    co_await fn();
                };
            }
            else
            {
                return [fn = std::forward<F>(f)]() mutable -> net::awaitable<R>
                {
                    co_return co_await fn();
                };
            }
        }

        /// 左值容器：复制 callable，绝不移动调用方元素。
        template <typename R, typename F>
            requires(!is_awaitable_v<F> && std::copy_constructible<F>)
        std::vector<op_fn<R>>
        collect_ops(std::vector<F> const& ops)
        {
            std::vector<op_fn<R>> out;
            out.reserve(ops.size());
            for (auto const& f : ops)
            {
                out.emplace_back(make_op(f));
            }
            return out;
        }

        /// 右值容器：移动 callable 或 move-only awaitable。
        template <typename R, typename F>
        std::vector<op_fn<R>>
        collect_ops(std::vector<F>&& ops)
        {
            std::vector<op_fn<R>> out;
            out.reserve(ops.size());
            for (auto& f : ops)
            {
                out.emplace_back(make_op(std::move(f)));
            }
            return out;
        }

        template <typename R, typename... Fs>
        std::vector<op_fn<R>>
        collect_variadic(Fs&&... fs)
        {
            std::vector<op_fn<R>> out;
            out.reserve(sizeof...(Fs));
            (out.emplace_back(make_op(std::forward<Fs>(fs))), ...);
            return out;
        }

        /// parallel_group 的取消条件：第一个 exception_ptr 非空时取消其余操作。
        struct wait_for_one_exception
        {
            constexpr boost::asio::cancellation_type_t
            operator()() const noexcept
            {
                return boost::asio::cancellation_type::none;
            }

            template <typename E, typename... Args>
            constexpr boost::asio::cancellation_type_t
            operator()(E const& e, Args&&...) const noexcept
            {
                if constexpr (std::same_as<std::decay_t<E>, std::exception_ptr>)
                {
                    return e ? boost::asio::cancellation_type::all : boost::asio::cancellation_type::none;
                }
                else
                {
                    return boost::asio::cancellation_type::none;
                }
            }
        };

        template <typename ExecutorType,
                  typename F,
                  typename CompletionToken = boost::asio::default_completion_token_t<ExecutorType>>
        auto
        wrap_awaitable(ExecutorType const& executor,
                       F&& f,
                       CompletionToken&& token = boost::asio::default_completion_token_t<ExecutorType>())
        {
            return boost::asio::async_initiate<CompletionToken, void(std::exception_ptr)>(
                [executor, f = std::move(f)](auto&& completion_handler) mutable
                {
                    boost::asio::co_spawn(
                        executor,
                        [completion_handler = std::move(completion_handler),
                         f = std::move(f)]() mutable -> boost::asio::awaitable<void>
                        {
                            std::exception_ptr eptr;
                            try
                            {
                                co_await f();
                            }
                            catch (...)
                            {
                                eptr = std::current_exception();
                            }
                            completion_handler(std::move(eptr));
                        },
                        [](std::exception_ptr e)
                        {
                            if (e)
                            {
                                std::rethrow_exception(e);
                            }
                        });
                },
                token);
        }

        template <typename ReturnType,
                  typename ExecutorType,
                  typename F,
                  typename CompletionToken = boost::asio::default_completion_token_t<ExecutorType>>
        auto
        wrap_awaitable(ExecutorType const& executor,
                       F&& f,
                       CompletionToken&& token = boost::asio::default_completion_token_t<ExecutorType>())
        {
            return boost::asio::async_initiate<CompletionToken, void(std::exception_ptr, ReturnType)>(
                [executor, f = std::move(f)](auto&& completion_handler) mutable
                {
                    boost::asio::co_spawn(
                        executor,
                        [completion_handler = std::move(completion_handler),
                         f = std::move(f)]() mutable -> boost::asio::awaitable<void>
                        {
                            std::exception_ptr eptr;
                            ReturnType result {};
                            try
                            {
                                result = co_await f();
                            }
                            catch (...)
                            {
                                eptr = std::current_exception();
                            }
                            completion_handler(std::move(eptr), std::move(result));
                        },
                        [](std::exception_ptr e)
                        {
                            if (e)
                            {
                                std::rethrow_exception(e);
                            }
                        });
                },
                token);
        }

        template <typename R>
            requires(!std::is_void_v<R>)
        net::awaitable<std::vector<R>>
        run(std::vector<op_fn<R>> ops, bool fail_fast)
        {
            if (ops.empty())
            {
                co_return std::vector<R> {};
            }

            auto executor = co_await net::this_coro::executor;
            using op_type = decltype(wrap_awaitable<R>(
                executor, std::move(std::declval<op_fn<R>&>()), net::deferred));

            std::vector<op_type> wrap_ops;
            wrap_ops.reserve(ops.size());
            for (auto& op : ops)
            {
                wrap_ops.push_back(wrap_awaitable<R>(executor, std::move(op), net::deferred));
            }

            std::vector<std::size_t> orders;
            std::vector<std::exception_ptr> eptrs;
            std::vector<R> values;
            if (fail_fast)
            {
                std::tie(orders, eptrs, values)
                    = co_await net::experimental::make_parallel_group(std::move(wrap_ops))
                                   .async_wait(wait_for_one_exception {}, net::use_awaitable);
            }
            else
            {
                std::tie(orders, eptrs, values)
                    = co_await net::experimental::make_parallel_group(std::move(wrap_ops))
                                   .async_wait(net::experimental::wait_for_all(), net::use_awaitable);
            }

            std::exception_ptr first_error;
            for (auto idx : orders)
            {
                if (eptrs[idx] && !first_error)
                {
                    first_error = eptrs[idx];
                }
            }
            if (first_error)
            {
                std::rethrow_exception(first_error);
            }
            co_return values;
        }

        inline net::awaitable<void>
        run(std::vector<op_fn<void>> ops, bool fail_fast)
        {
            if (ops.empty())
            {
                co_return;
            }

            auto executor = co_await net::this_coro::executor;
            using op_type = decltype(wrap_awaitable(
                executor, std::move(std::declval<op_fn<void>&>()), net::deferred));

            std::vector<op_type> wrap_ops;
            wrap_ops.reserve(ops.size());
            for (auto& op : ops)
            {
                wrap_ops.push_back(wrap_awaitable(executor, std::move(op), net::deferred));
            }

            std::vector<std::size_t> orders;
            std::vector<std::exception_ptr> eptrs;
            if (fail_fast)
            {
                std::tie(orders, eptrs)
                    = co_await net::experimental::make_parallel_group(std::move(wrap_ops))
                                   .async_wait(wait_for_one_exception {}, net::use_awaitable);
            }
            else
            {
                std::tie(orders, eptrs)
                    = co_await net::experimental::make_parallel_group(std::move(wrap_ops))
                                   .async_wait(net::experimental::wait_for_all(), net::use_awaitable);
            }

            for (auto idx : orders)
            {
                if (eptrs[idx])
                {
                    std::rethrow_exception(eptrs[idx]);
                }
            }
        }

        template <typename R>
        net::awaitable<result_t<R>>
        run_public(std::vector<op_fn<R>> ops, bool fail_fast)
        {
            if constexpr (std::is_void_v<R>)
            {
                co_await run(std::move(ops), fail_fast);
            }
            else
            {
                co_return co_await run(std::move(ops), fail_fast);
            }
        }

    } // namespace detail

    /// \brief 并发执行全部操作，按输入顺序返回结果；任一操作抛异常则重新抛出。
    /// \note 左值 `vector` 重载复制 callable，不会搬空调用方容器。
    template <typename F>
        requires(!detail::is_awaitable_v<F> && std::copy_constructible<F>)
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all(std::vector<F> const& ops)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_ops<R>(ops), false);
    }

    /// \brief 并发执行全部操作，按输入顺序返回结果；rvalue 容器中的元素被移动。
    template <typename F>
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all(std::vector<F>&& ops)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_ops<R>(std::move(ops)), false);
    }

    /// \brief 与 \ref when_all 相同，但第一个操作抛异常时取消其余操作并立即抛出。
    /// \note 取消是否生效取决于被等待的操作是否响应 Asio cancellation；不响应的操作仍会
    ///       继续跑到自然结束。
    template <typename F>
        requires(!detail::is_awaitable_v<F> && std::copy_constructible<F>)
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all_fail_fast(std::vector<F> const& ops)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_ops<R>(ops), true);
    }

    /// \brief rvalue 容器版 fail-fast，元素被移动。
    template <typename F>
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all_fail_fast(std::vector<F>&& ops)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_ops<R>(std::move(ops)), true);
    }

    /// \brief 可变参数版 \ref when_all；所有操作数必须返回同一类型。
    template <typename F, typename... Fs>
        requires(!detail::is_vector_v<F>)
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all(F&& f, Fs&&... fs)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_variadic<R>(std::forward<F>(f), std::forward<Fs>(fs)...), false);
    }

    /// \brief 可变参数版 \ref when_all_fail_fast；所有操作数必须返回同一类型。
    template <typename F, typename... Fs>
        requires(!detail::is_vector_v<F>)
    net::awaitable<detail::result_t<detail::op_result_t<F>>>
    when_all_fail_fast(F&& f, Fs&&... fs)
    {
        using R = detail::op_result_t<F>;
        return detail::run_public<R>(detail::collect_variadic<R>(std::forward<F>(f), std::forward<Fs>(fs)...), true);
    }

} // namespace httplib::util
