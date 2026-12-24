#pragma once

// 测试专用预编译头：在库的 PCH 之上再带上 Catch2。
// 50 个测试 TU 每个都要解析 Catch2 的宏与注册机制，合进 PCH 后只解析一次。

#include "httplib_pch.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
