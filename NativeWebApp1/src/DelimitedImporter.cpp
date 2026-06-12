#include "DelimitedImporter.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <windows.h>

namespace {

enum class InferredKind { Utf8, F64, Datetime };

struct ColumnInference {
    InferredKind kind = InferredKind::Utf8;
};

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

std::string TrimField(std::string value) {
    while (!value.empty() && (value.back() == '\r' || value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    size_t start = 0;
    while (start < value.size() && (value[start] == ' ' || value[start] == '\t')) {
        ++start;
    }
    return value.substr(start);
}

bool TryParseDouble(const std::string& text, double& out) {
    if (text.empty()) {
        return false;
    }
    try {
        size_t consumed = 0;
        out = std::stod(text, &consumed);
        while (consumed < text.size() && std::isspace(static_cast<unsigned char>(text[consumed]))) {
            ++consumed;
        }
        return consumed == text.size();
    } catch (...) {
        return false;
    }
}

std::string SanitizeHeader(const std::string& raw, size_t index) {
    if (raw.empty()) {
        return "column_" + std::to_string(index + 1);
    }
    return raw;
}

char DelimiterForPath(const std::wstring& path) {
    const std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::wstring lower = ext;
    for (wchar_t& c : lower) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    if (lower == L".csv") {
        return ',';
    }
    return '\t'; // .tsv, .txt, .tab, and unknown delimited extensions default to tab.
}

std::string ReadTextFileUtf8(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) {
        throw std::runtime_error("Failed to open file");
    }
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
    }
    return bytes;
}

bool ReadNextRecord(const std::string& content, size_t& pos, char delimiter, std::vector<std::string>& fields) {
    fields.clear();
    std::string field;
    bool inQuotes = false;

    while (pos < content.size()) {
        const char c = content[pos++];
        if (inQuotes) {
            if (c == '"') {
                if (pos < content.size() && content[pos] == '"') {
                    field += '"';
                    ++pos;
                } else {
                    inQuotes = false;
                }
            } else {
                field += c;
            }
            continue;
        }

        if (c == '"') {
            inQuotes = true;
        } else if (c == delimiter) {
            fields.push_back(TrimField(std::move(field)));
            field.clear();
        } else if (c == '\r') {
            continue;
        } else if (c == '\n') {
            fields.push_back(TrimField(std::move(field)));
            return true;
        } else {
            field += c;
        }
    }

    if (inQuotes) {
        throw std::runtime_error("Unclosed quoted field in delimited file");
    }
    if (!field.empty() || !fields.empty()) {
        fields.push_back(TrimField(std::move(field)));
        return true;
    }
    return false;
}

ColumnInference InferColumnFromSamples(const std::vector<std::string>& samples) {
    ColumnInference inf{};
    size_t numeric = 0;
    size_t datetimeLike = 0;
    size_t text = 0;

    for (const std::string& sample : samples) {
        if (sample.empty()) {
            continue;
        }
        double number = 0.0;
        if (TryParseDouble(sample, number)) {
            ++numeric;
            if (number >= 20000.0 && number <= 60000.0) {
                ++datetimeLike;
            }
        } else {
            ++text;
        }
    }

    if (numeric > 0 && numeric >= text) {
        inf.kind = datetimeLike > numeric / 2 ? InferredKind::Datetime : InferredKind::F64;
    }
    return inf;
}

double ExcelSerialToMs(double serial) {
    return (serial - 25569.0) * 86400000.0;
}

void BuildRawFromRows(const std::vector<std::vector<std::string>>& rows, RawImportData& data) {
    if (rows.size() < 2) {
        throw std::runtime_error("File has no data rows");
    }

    const std::vector<std::string>& headerRow = rows[0];
    if (headerRow.empty()) {
        throw std::runtime_error("Header row is empty");
    }

    size_t columnCount = headerRow.size();
    for (const auto& row : rows) {
        columnCount = (std::max)(columnCount, row.size());
    }

    data.headers.clear();
    data.headers.reserve(columnCount);
    for (size_t col = 0; col < columnCount; ++col) {
        data.headers.push_back(col < headerRow.size() ? SanitizeHeader(headerRow[col], col)
                                                      : ("column_" + std::to_string(col + 1)));
    }

    data.rows.clear();
    data.rows.reserve(rows.size() - 1);
    for (size_t row = 1; row < rows.size(); ++row) {
        const auto& dataRow = rows[row];
        std::vector<std::string> normalized(columnCount);
        for (size_t col = 0; col < columnCount; ++col) {
            normalized[col] = col < dataRow.size() ? dataRow[col] : std::string{};
        }
        data.rows.push_back(std::move(normalized));
    }
}

void BuildTableFromRows(const std::vector<std::vector<std::string>>& rows, ColumnTable& table) {
    if (rows.size() < 2) {
        throw std::runtime_error("File has no data rows");
    }

    const std::vector<std::string>& headerRow = rows[0];
    if (headerRow.empty()) {
        throw std::runtime_error("Header row is empty");
    }

    size_t columnCount = headerRow.size();
    for (const auto& row : rows) {
        columnCount = (std::max)(columnCount, row.size());
    }

    std::vector<std::string> headers(columnCount);
    for (size_t col = 0; col < columnCount; ++col) {
        headers[col] = col < headerRow.size() ? SanitizeHeader(headerRow[col], col) : ("column_" + std::to_string(col + 1));
    }

    std::vector<std::vector<std::string>> columnSamples(columnCount);
    const size_t sampleEnd = (std::min)(rows.size(), static_cast<size_t>(102));
    for (size_t row = 1; row < sampleEnd; ++row) {
        const auto& dataRow = rows[row];
        for (size_t col = 0; col < columnCount; ++col) {
            if (col < dataRow.size()) {
                columnSamples[col].push_back(dataRow[col]);
            }
        }
    }

    std::vector<ColumnInference> inferences(columnCount);
    for (size_t col = 0; col < columnCount; ++col) {
        inferences[col] = InferColumnFromSamples(columnSamples[col]);
    }

    for (size_t col = 0; col < columnCount; ++col) {
        const auto& inf = inferences[col];
        if (inf.kind == InferredKind::Utf8) {
            table.AddColumn(headers[col], ColumnType::Utf8, false);
        } else {
            table.AddColumn(headers[col], ColumnType::F64, inf.kind == InferredKind::Datetime);
        }
    }

    table.ReserveRows(rows.size() - 1);
    for (size_t row = 1; row < rows.size(); ++row) {
        const auto& dataRow = rows[row];
        for (size_t col = 0; col < columnCount; ++col) {
            const std::string cell = col < dataRow.size() ? dataRow[col] : std::string{};
            const auto& inf = inferences[col];

            if (inf.kind == InferredKind::Utf8) {
                table.PushUtf8(col, cell);
                continue;
            }

            double number = 0.0;
            if (TryParseDouble(cell, number)) {
                if (inf.kind == InferredKind::Datetime) {
                    table.PushF64(col, ExcelSerialToMs(number));
                } else {
                    table.PushF64(col, number);
                }
            } else {
                table.PushF64(col, std::numeric_limits<double>::quiet_NaN());
            }
        }
    }
}

} // namespace

ImportResult ImportDelimitedFile(const std::wstring& path) {
    return ImportRawDelimitedFile(path);
}

ImportResult ImportRawDelimitedFile(const std::wstring& path) {
    ImportResult result;
    try {
        const char delimiter = DelimiterForPath(path);
        const std::string content = ReadTextFileUtf8(path);
        if (content.empty()) {
            throw std::runtime_error("File is empty");
        }

        std::vector<std::vector<std::string>> rows;
        size_t pos = 0;
        std::vector<std::string> fields;
        while (ReadNextRecord(content, pos, delimiter, fields)) {
            if (fields.empty() || std::all_of(fields.begin(), fields.end(),
                                              [](const std::string& value) { return value.empty(); })) {
                continue;
            }
            rows.push_back(std::move(fields));
        }

        BuildRawFromRows(rows, result.data);
    } catch (const std::exception& ex) {
        result.error = Utf8ToWide(ex.what());
    } catch (...) {
        result.error = L"Unknown delimited file import error";
    }
    return result;
}
