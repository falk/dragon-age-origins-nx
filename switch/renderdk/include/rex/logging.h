#pragma once
// DAO: the SDK's logging (spdlog, categories, files) replaced by the runtime's log. The renderer
// only formats lines with fmt and writes them at a level.
#include <string>

#include <fmt/format.h>

void DaoRenderLog(int level, const std::string& line);   // switch/renderdk/dao/glue.cpp

#define REXLOG_DEBUG(...) ((void)0)
#define REXLOG_INFO(...) DaoRenderLog(1, fmt::format(__VA_ARGS__))
#define REXLOG_WARN(...) DaoRenderLog(2, fmt::format(__VA_ARGS__))
#define REXLOG_ERROR(...) DaoRenderLog(3, fmt::format(__VA_ARGS__))
