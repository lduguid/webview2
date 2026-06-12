#pragma once

#include <string>

namespace AppLog {

void Initialize();
void Shutdown();

void Info(const char* category, const std::string& message);
void Warn(const char* category, const std::string& message);
void Error(const char* category, const std::string& message);

std::wstring FilePath();

} // namespace AppLog
