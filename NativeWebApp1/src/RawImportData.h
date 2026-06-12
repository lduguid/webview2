#pragma once

#include <string>
#include <vector>

struct RawImportData {
    std::vector<std::string> headers;
    std::vector<std::vector<std::string>> rows;
};

struct RawImportResult {
    RawImportData data;
    std::wstring error;

    bool ok() const { return error.empty(); }
};
