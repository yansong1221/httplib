#pragma once

/// \file
/// \brief 仅声明 `HTTPLIB_API` 导出/导入宏。
/// \details 独立成一个头，是为了让只需要导出宏的公共头不必包含
///          \c httplib/fs.hpp（后者会带进 `<filesystem>`）或 \c httplib/forward.hpp
///          （会带进 asio 命名空间别名）。
///          只要 \c HTTPLIB_API 就包含本头；需要别名才加对应的底座头。

#ifdef HTTPLIB_SHARED_LIBRARY
#ifdef _WIN32
#ifdef HTTPLIB_EXPORTS
#define HTTPLIB_API __declspec(dllexport)
#else
#define HTTPLIB_API __declspec(dllimport)
#endif
#else
#define HTTPLIB_API
#endif
#else
#define HTTPLIB_API
#endif
