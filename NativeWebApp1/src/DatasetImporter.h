#pragma once

#include "ColumnTable.h"

#include <cstdint>
#include <string>
#include <vector>

struct ImportResult {
    ColumnTable table;
    std::wstring error;
    bool ok() const { return error.empty(); }
};

struct XlsxSheetEntry {
    std::wstring name;
    uint16_t index = 0;
    std::wstring type;
    bool importable = false;
};

struct XlsxSheetList {
    std::vector<XlsxSheetEntry> sheets;
    std::wstring error;
    bool ok() const { return error.empty(); }
};

// Common import interface for XLSX, ODBC, PostgreSQL, etc.
class DatasetImporter {
public:
    virtual ~DatasetImporter() = default;
    virtual ImportResult Import() = 0;
};

XlsxSheetList ListXlsxSheets(const std::wstring& path);
ImportResult ImportXlsxFile(const std::wstring& path, const std::wstring& sheetName);
ImportResult ImportXlsxFile(const std::wstring& path, uint16_t sheetIndex);

struct XlsxOpenJobResult {
    XlsxSheetList sheets;
    ImportResult import;
    bool importCompleted = false;
};

XlsxOpenJobResult OpenXlsxWorkbook(const std::wstring& path, const std::wstring& importSheetName = L"");

ImportResult ImportDelimitedFile(const std::wstring& path);
