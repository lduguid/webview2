#pragma once

#include "ColumnTable.h"
#include "RawImportData.h"

#include <cstdint>
#include <string>
#include <vector>

struct ImportResult {
    RawImportData data;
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

class DatasetImporter {
public:
    virtual ~DatasetImporter() = default;
    virtual ImportResult Import() = 0;
};

XlsxSheetList ListXlsxSheets(const std::wstring& path);
ImportResult ImportXlsxFile(const std::wstring& path, const std::wstring& sheetName);
ImportResult ImportXlsxFile(const std::wstring& path, uint16_t sheetIndex);
ImportResult ImportRawXlsxFile(const std::wstring& path, const std::wstring& sheetName);

struct XlsxOpenJobResult {
    XlsxSheetList sheets;
    ImportResult import;
    bool importCompleted = false;
};

XlsxOpenJobResult OpenXlsxWorkbook(const std::wstring& path, const std::wstring& importSheetName = L"");

ImportResult ImportDelimitedFile(const std::wstring& path);
ImportResult ImportRawDelimitedFile(const std::wstring& path);
