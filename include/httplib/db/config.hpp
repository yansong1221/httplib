#pragma once
/// \file
/// \brief 各后端连接配置的聚合头。
/// \details
/// 统一模型要求三种后端的配置类型「恒定声明」，因此本头把三份都收拢进来；
/// 只关心某一个后端时可以直接包含 `httplib/db/config/mysql.hpp` 之类的单份，
/// 不必解析另外两种的 POD 定义。

#include "httplib/db/config/mysql.hpp"
#include "httplib/db/config/odbc.hpp"
#include "httplib/db/config/sqlite.hpp"
