#pragma once

#include "DatasetImporter.h"

XlsxSheetList ListXlsxSheets(const std::wstring& path);
ImportResult ImportXlsxFile(const std::wstring& path, const std::wstring& sheetName);
ImportResult ImportXlsxFile(const std::wstring& path, uint16_t sheetIndex);
XlsxOpenJobResult OpenXlsxWorkbook(const std::wstring& path, const std::wstring& importSheetName);
