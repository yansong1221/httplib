#pragma once

/// \file
/// \brief 仅声明 `HTTPLIB_API` 导出/导入宏。
/// \details 独立成一个头，是为了让只需要导出宏的公共头不必包含
///          \c httplib/config.hpp（后者会带进 `<filesystem>` 与 asio 命名空间别名）。
///          除非同时需要 \c net / \c fs 别名，否则新代码应当包含本头而不是 config.hpp。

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
