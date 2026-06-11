#include "XlsxImporter.h"

#include "DatasetImporter.h"

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244 4267)
#endif
#include <OpenXLSX/OpenXLSX.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>

namespace {

using namespace OpenXLSX;

double ExcelSerialToMs(double serial) {
    return (serial - 25569.0) * 86400000.0;
}

bool IsEmptyCell(const XLCellValue& value) {
    return value.type() == XLValueType::Empty;
}

bool TryReadDouble(const XLCellValue& value, double& out) {
    switch (value.type()) {
    case XLValueType::Integer:
        out = static_cast<double>(value.get<int64_t>());
        return true;
    case XLValueType::Float:
        out = value.get<double>();
        return true;
    case XLValueType::Boolean:
        out = value.get<bool>() ? 1.0 : 0.0;
        return true;
    default:
        return false;
    }
}

std::string CellAsString(const XLCellValue& value) {
    switch (value.type()) {
    case XLValueType::Integer:
        return std::to_string(value.get<int64_t>());
    case XLValueType::Float: {
        const double d = value.get<double>();
        return std::to_string(d);
    }
    case XLValueType::Boolean:
        return value.get<bool>() ? "true" : "false";
    case XLValueType::String:
        return value.get<std::string>();
    default:
        return "";
    }
}

enum class InferredKind { Utf8, F64, Datetime };

struct ColumnInference {
    InferredKind kind = InferredKind::Utf8;
};

ColumnInference InferColumn(XLWorksheet& wks, uint32_t column, uint32_t firstDataRow, uint32_t lastRow) {
    ColumnInference inf{};
    size_t numeric = 0;
    size_t datetimeLike = 0;
    size_t text = 0;

    const uint32_t sampleEnd = (std::min)(lastRow, firstDataRow + 99);
    for (uint32_t row = firstDataRow; row <= sampleEnd; ++row) {
        const XLCellValue value = wks.cell(row, column).value();
        if (IsEmptyCell(value)) {
            continue;
        }

        double number = 0.0;
        if (TryReadDouble(value, number)) {
            ++numeric;
            if (number >= 20000.0 && number <= 60000.0) {
                ++datetimeLike;
            }
        } else {
            ++text;
        }
    }

    if (numeric > 0 && numeric >= text) {
        if (datetimeLike > numeric / 2) {
            inf.kind = InferredKind::Datetime;
        } else {
            inf.kind = InferredKind::F64;
        }
    }
    return inf;
}

std::string SanitizeHeader(const std::string& raw, size_t index) {
    if (raw.empty()) {
        return "column_" + std::to_string(index + 1);
    }
    return raw;
}

std::string WidePathToUtf8(const std::wstring& path) {
    if (path.empty()) {
        return {};
    }
    const int byteCount = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), static_cast<int>(path.size()), nullptr, 0,
                                              nullptr, nullptr);
    if (byteCount <= 0) {
        return std::filesystem::path(path).string();
    }
    std::string out(static_cast<size_t>(byteCount), '\0');
    WideCharToMultiByte(CP_UTF8, 0, path.c_str(), static_cast<int>(path.size()), out.data(), byteCount, nullptr,
                        nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int wcharCount = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (wcharCount <= 0) {
        return std::wstring(text.begin(), text.end());
    }
    std::wstring out(static_cast<size_t>(wcharCount), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), wcharCount);
    return out;
}

std::wstring SheetTypeLabel(OpenXLSX::XLSheetType type) {
    using OpenXLSX::XLSheetType;
    switch (type) {
    case XLSheetType::Worksheet:
        return L"worksheet";
    case XLSheetType::Chartsheet:
        return L"chartsheet";
    case XLSheetType::Dialogsheet:
        return L"dialogsheet";
    case XLSheetType::Macrosheet:
        return L"macrosheet";
    default:
        return L"sheet";
    }
}

std::string WideToUtf8(const std::wstring& text) {
    return WidePathToUtf8(text);
}

struct SequentialIdsGuard {
    ~SequentialIdsGuard() { UseSequentialIDs(); }
};

bool IsOpenRepairError(const std::exception& ex) {
    const std::string message = ex.what();
    return message.find("GetNewRelsID") != std::string::npos ||
           message.find("must not decrement sheet count below 1") != std::string::npos;
}

void OpenWorkbook(const std::string& pathUtf8, const std::function<void(XLDocument&)>& work) {
    auto attempt = [&](bool useRandomIds) {
        if (useRandomIds) {
            UseRandomIDs();
        } else {
            UseSequentialIDs();
        }
        XLDocument doc;
        doc.open(pathUtf8);
        work(doc);
        doc.close();
    };

    try {
        attempt(false);
    } catch (const std::exception& ex) {
        if (!IsOpenRepairError(ex)) {
            throw;
        }
        attempt(true);
    }
}

XlsxSheetList CollectSheets(XLWorkbook& workbook) {
    XlsxSheetList result;
    const unsigned int count = workbook.sheetCount();
    const std::vector<std::string> names = workbook.sheetNames();
    result.sheets.reserve(count);
    for (unsigned int i = 0; i < count; ++i) {
        const uint16_t index = static_cast<uint16_t>(i + 1);
        const XLSheetType type = workbook.typeOfSheet(index);
        XlsxSheetEntry entry{};
        entry.index = index;
        entry.name = i < names.size() ? Utf8ToWide(names[i]) : (L"Sheet" + std::to_wstring(index));
        entry.type = SheetTypeLabel(type);
        entry.importable = type == XLSheetType::Worksheet;
        result.sheets.push_back(std::move(entry));
    }
    return result;
}

void ImportWorksheet(XLWorksheet& wks, ColumnTable& table);

void ImportSelectedWorksheet(XLWorkbook& workbook, const std::wstring& sheetName, ColumnTable& table) {
    const std::string sheetUtf8 = WideToUtf8(sheetName);
    if (!workbook.sheetExists(sheetUtf8)) {
        throw std::runtime_error("Worksheet not found");
    }
    if (workbook.typeOfSheet(sheetUtf8) != XLSheetType::Worksheet) {
        throw std::runtime_error("Selected sheet is not a worksheet");
    }
    XLWorksheet wks = workbook.worksheet(sheetUtf8);
    ImportWorksheet(wks, table);
}

void ImportWorksheet(XLWorksheet& wks, ColumnTable& table) {
    const uint32_t lastRow = wks.rowCount();
    const uint32_t lastCol = wks.columnCount();
    if (lastRow < 2 || lastCol < 1) {
        throw std::runtime_error("Worksheet has no data rows");
    }

    std::vector<std::string> headers;
    headers.reserve(lastCol);
    for (uint32_t col = 1; col <= lastCol; ++col) {
        headers.push_back(SanitizeHeader(CellAsString(wks.cell(1, col).value()), col - 1));
    }

    std::vector<ColumnInference> inferences;
    inferences.reserve(lastCol);
    for (uint32_t col = 1; col <= lastCol; ++col) {
        inferences.push_back(InferColumn(wks, col, 2, lastRow));
    }

    for (uint32_t col = 0; col < lastCol; ++col) {
        const auto& inf = inferences[col];
        if (inf.kind == InferredKind::Utf8) {
            table.AddColumn(headers[col], ColumnType::Utf8, false);
        } else {
            table.AddColumn(headers[col], ColumnType::F64, inf.kind == InferredKind::Datetime);
        }
    }

    const size_t dataRows = lastRow >= 2 ? lastRow - 1 : 0;
    table.ReserveRows(dataRows);

    for (uint32_t row = 2; row <= lastRow; ++row) {
        for (uint32_t col = 1; col <= lastCol; ++col) {
            const size_t colIndex = col - 1;
            const XLCellValue value = wks.cell(row, col).value();
            const auto& inf = inferences[colIndex];

            if (inf.kind == InferredKind::Utf8) {
                table.PushUtf8(colIndex, CellAsString(value));
                continue;
            }

            double number = 0.0;
            if (TryReadDouble(value, number)) {
                if (inf.kind == InferredKind::Datetime) {
                    table.PushF64(colIndex, ExcelSerialToMs(number));
                } else {
                    table.PushF64(colIndex, number);
                }
            } else {
                table.PushF64(colIndex, std::numeric_limits<double>::quiet_NaN());
            }
        }
    }
}

} // namespace

XlsxSheetList ListXlsxSheets(const std::wstring& path) {
    XlsxSheetList result;
    SequentialIdsGuard idsGuard;
    try {
        OpenWorkbook(WidePathToUtf8(path), [&](XLDocument& doc) {
            XLWorkbook workbook = doc.workbook();
            result = CollectSheets(workbook);
        });
    } catch (const std::exception& ex) {
        result.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
    } catch (...) {
        result.error = L"Unknown XLSX sheet listing error";
    }
    return result;
}

ImportResult ImportXlsxFile(const std::wstring& path, const std::wstring& sheetName) {
    ImportResult result;
    SequentialIdsGuard idsGuard;
    try {
        OpenWorkbook(WidePathToUtf8(path), [&](XLDocument& doc) {
            XLWorkbook workbook = doc.workbook();
            ImportSelectedWorksheet(workbook, sheetName, result.table);
        });
    } catch (const std::exception& ex) {
        result.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
    } catch (...) {
        result.error = L"Unknown XLSX import error";
    }
    return result;
}

ImportResult ImportXlsxFile(const std::wstring& path, uint16_t sheetIndex) {
    ImportResult result;
    SequentialIdsGuard idsGuard;
    try {
        OpenWorkbook(WidePathToUtf8(path), [&](XLDocument& doc) {
            XLWorkbook workbook = doc.workbook();
            if (sheetIndex < 1 || sheetIndex > workbook.sheetCount()) {
                throw std::runtime_error("Worksheet index out of range");
            }
            const std::vector<std::string> names = workbook.sheetNames();
            const size_t nameIndex = static_cast<size_t>(sheetIndex - 1);
            if (nameIndex >= names.size()) {
                throw std::runtime_error("Worksheet index out of range");
            }
            ImportSelectedWorksheet(workbook, Utf8ToWide(names[nameIndex]), result.table);
        });
    } catch (const std::exception& ex) {
        result.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
    } catch (...) {
        result.error = L"Unknown XLSX import error";
    }
    return result;
}

XlsxOpenJobResult OpenXlsxWorkbook(const std::wstring& path, const std::wstring& importSheetName) {
    XlsxOpenJobResult outcome;
    SequentialIdsGuard idsGuard;
    try {
        OpenWorkbook(WidePathToUtf8(path), [&](XLDocument& doc) {
            XLWorkbook workbook = doc.workbook();
            outcome.sheets = CollectSheets(workbook);

            std::wstring selectedSheet = importSheetName;
            if (selectedSheet.empty()) {
                size_t importableCount = 0;
                for (const auto& sheet : outcome.sheets.sheets) {
                    if (!sheet.importable) {
                        continue;
                    }
                    ++importableCount;
                    selectedSheet = sheet.name;
                }
                if (importableCount != 1) {
                    selectedSheet.clear();
                }
            }

            if (!selectedSheet.empty()) {
                outcome.importCompleted = true;
                try {
                    ImportSelectedWorksheet(workbook, selectedSheet, outcome.import.table);
                } catch (const std::exception& ex) {
                    outcome.import.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
                } catch (...) {
                    outcome.import.error = L"Unknown XLSX import error";
                }
            }
        });
    } catch (const std::exception& ex) {
        outcome.sheets.error = std::wstring(ex.what(), ex.what() + std::strlen(ex.what()));
    } catch (...) {
        outcome.sheets.error = L"Unknown XLSX open error";
    }
    return outcome;
}
