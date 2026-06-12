#include "DataChannel.h"

#include "Aggregate.h"
#include "AppLog.h"
#include "ColumnarFormat.h"
#include "DefaultOverlayBuilder.h"
#include "Downsample.h"
#include "SchemaOverlay.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <sstream>
#include <stdexcept>

namespace {

std::wstring EscapeJson(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t c : s) {
        switch (c) {
        case L'\\': out += L"\\\\"; break;
        case L'"': out += L"\\\""; break;
        default: out += c; break;
        }
    }
    return out;
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int wcharCount =
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (wcharCount <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(wcharCount), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), wcharCount);
    return out;
}

std::string ToUtf8(const std::wstring& s) {
    if (s.empty()) {
        return {};
    }
    const int byteCount =
        WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (byteCount <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(byteCount), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), byteCount, nullptr, nullptr);
    return out;
}

std::wstring ColumnTypeToString(ColumnType type) {
    switch (type) {
    case ColumnType::F64: return L"f64";
    case ColumnType::I32: return L"i32";
    case ColumnType::Utf8: return L"utf8";
    default: return L"unknown";
    }
}

void ExtractF64Slice(const ColumnTable& table, int columnIndex, size_t offset, size_t count,
                     std::vector<double>& out) {
    out.clear();
    if (columnIndex < 0 || count == 0) {
        return;
    }
    const auto* data = table.F64Data(static_cast<size_t>(columnIndex));
    if (!data) {
        return;
    }
    const size_t end = (std::min)(offset + count, data->size());
    const size_t start = (std::min)(offset, end);
    out.assign(data->begin() + static_cast<std::ptrdiff_t>(start),
               data->begin() + static_cast<std::ptrdiff_t>(end));
}

void ExtractI32AsF64Slice(const ColumnTable& table, int columnIndex, size_t offset, size_t count,
                          std::vector<double>& out) {
    out.clear();
    if (columnIndex < 0 || count == 0) {
        return;
    }
    const auto* data = table.I32Data(static_cast<size_t>(columnIndex));
    if (!data) {
        return;
    }
    const size_t end = (std::min)(offset + count, data->size());
    const size_t start = (std::min)(offset, end);
    const size_t n = end - start;
    out.resize(n);
    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<double>((*data)[start + i]);
    }
}

void BuildRowIndexX(size_t offset, size_t count, std::vector<double>& out) {
    out.resize(count);
    for (size_t i = 0; i < count; ++i) {
        out[i] = static_cast<double>(offset + i);
    }
}

std::string ReadUtf8Cell(const ColumnTable& table, int columnIndex, size_t rowIndex) {
    if (columnIndex < 0) {
        return {};
    }
    const auto* offsets = table.Utf8Offsets(static_cast<size_t>(columnIndex));
    const auto* bytes = table.Utf8Bytes(static_cast<size_t>(columnIndex));
    if (!offsets || !bytes || rowIndex + 1 >= offsets->size()) {
        return {};
    }
    const size_t start = (*offsets)[rowIndex];
    const size_t end = (*offsets)[rowIndex + 1];
    if (end <= start) {
        return {};
    }
    return std::string(bytes->data() + static_cast<std::ptrdiff_t>(start),
                       bytes->data() + static_cast<std::ptrdiff_t>(end));
}

std::wstring ReadJsonString(const std::wstring& json, const wchar_t* key) {
    const std::wstring keyToken = std::wstring(L"\"") + key + L"\"";
    size_t pos = json.find(keyToken);
    if (pos == std::wstring::npos) {
        return {};
    }
    pos += keyToken.size();
    while (pos < json.size() && (json[pos] == L' ' || json[pos] == L'\t' || json[pos] == L'\n' || json[pos] == L'\r')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != L':') {
        return {};
    }
    ++pos;
    while (pos < json.size() && (json[pos] == L' ' || json[pos] == L'\t' || json[pos] == L'\n' || json[pos] == L'\r')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != L'"') {
        return {};
    }
    ++pos;
    std::wstring out;
    while (pos < json.size()) {
        const wchar_t c = json[pos];
        if (c == L'\\' && pos + 1 < json.size()) {
            const wchar_t next = json[pos + 1];
            if (next == L'\\' || next == L'"') {
                out += next;
                pos += 2;
                continue;
            }
        }
        if (c == L'"') {
            break;
        }
        out += c;
        ++pos;
    }
    return out;
}

bool ReadJsonDouble(const std::wstring& json, const wchar_t* key, double& out) {
    const std::wstring keyToken = std::wstring(L"\"") + key + L"\"";
    size_t pos = json.find(keyToken);
    if (pos == std::wstring::npos) {
        return false;
    }
    pos += keyToken.size();
    while (pos < json.size() && (json[pos] == L' ' || json[pos] == L'\t' || json[pos] == L'\n' || json[pos] == L'\r')) {
        ++pos;
    }
    if (pos >= json.size() || json[pos] != L':') {
        return false;
    }
    ++pos;
    while (pos < json.size() && (json[pos] == L' ' || json[pos] == L'\t' || json[pos] == L'\n' || json[pos] == L'\r')) {
        ++pos;
    }
    if (pos >= json.size()) {
        return false;
    }
    size_t end = pos;
    while (end < json.size() && json[end] != L',' && json[end] != L'}' && json[end] != L']') {
        ++end;
    }
    const std::wstring token = json.substr(pos, end - pos);
    if (token.empty()) {
        return false;
    }
    wchar_t* parseEnd = nullptr;
    out = wcstod(token.c_str(), &parseEnd);
    return parseEnd != token.c_str();
}

bool ReadJsonInt64(const std::wstring& json, const wchar_t* key, int64_t& out) {
    double value = 0;
    if (!ReadJsonDouble(json, key, value)) {
        return false;
    }
    out = static_cast<int64_t>(value);
    return true;
}

std::wstring ReadJsonOp(const std::wstring& json) {
    return ReadJsonString(json, L"op");
}

std::wstring JoinSpecSummaryJson(const JoinSpec& spec) {
    std::wstringstream ss;
    ss << L"{\"strategy\":\"" << EscapeJson(Utf8ToWide(DataCatalog::JoinStrategyToString(spec.strategy))) << L"\"";
    if (spec.strategy == JoinStrategy::ColumnMatch && !spec.columns.empty()) {
        ss << L",\"resultJoinColumn\":\"" << EscapeJson(Utf8ToWide(spec.columns.front().first)) << L"\""
           << L",\"sourceJoinColumn\":\"" << EscapeJson(Utf8ToWide(spec.columns.front().second)) << L"\"";
    } else if (spec.strategy == JoinStrategy::SourceRowId) {
        ss << L",\"resultColumn\":\"" << EscapeJson(Utf8ToWide(spec.resultColumn)) << L"\""
           << L",\"sourceColumn\":\"" << EscapeJson(Utf8ToWide(spec.sourceColumn)) << L"\"";
    }
    ss << L"}";
    return ss.str();
}

JoinSpec ParseJoinSpecFromWeb(const std::wstring& json) {
    JoinSpec spec{};
    const std::wstring strategy = ReadJsonString(json, L"strategy");
    spec.strategy = DataCatalog::JoinStrategyFromString(
        ToUtf8(strategy.empty() ? L"column_match" : strategy));
    if (spec.strategy == JoinStrategy::ColumnMatch) {
        const std::wstring resultCol = ReadJsonString(json, L"resultJoinColumn");
        const std::wstring sourceCol = ReadJsonString(json, L"sourceJoinColumn");
        if (!resultCol.empty() && !sourceCol.empty()) {
            spec.columns.emplace_back(ToUtf8(resultCol), ToUtf8(sourceCol));
        }
    } else if (spec.strategy == JoinStrategy::SourceRowId) {
        spec.resultColumn = ToUtf8(ReadJsonString(json, L"resultColumn"));
        spec.sourceColumn = ToUtf8(ReadJsonString(json, L"sourceColumn"));
        if (spec.sourceColumn.empty()) {
            spec.sourceColumn = "_row_id";
        }
    }
    return spec;
}

std::wstring BuildJoinKeysProposedJson(const std::string& resultTableId, const std::string& sourceTableId,
                                       const JoinKeyProposals& proposals) {
    std::wstringstream ss;
    ss << L"{\"op\":\"joinKeysProposed\",\"resultTableId\":\"" << EscapeJson(Utf8ToWide(resultTableId))
       << L"\",\"sourceTableId\":\"" << EscapeJson(Utf8ToWide(sourceTableId)) << L"\",\"recommended\":"
       << JoinSpecSummaryJson(proposals.recommended) << L",\"proposals\":[";
    for (size_t i = 0; i < proposals.proposals.size(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        const auto& proposal = proposals.proposals[i];
        ss << L"{\"score\":" << proposal.score << L",\"label\":\"" << EscapeJson(Utf8ToWide(proposal.label))
           << L"\",\"strategy\":\""
           << EscapeJson(Utf8ToWide(DataCatalog::JoinStrategyToString(proposal.spec.strategy))) << L"\"";
        if (proposal.spec.strategy == JoinStrategy::ColumnMatch && !proposal.spec.columns.empty()) {
            ss << L",\"resultJoinColumn\":\"" << EscapeJson(Utf8ToWide(proposal.spec.columns.front().first))
               << L"\",\"sourceJoinColumn\":\"" << EscapeJson(Utf8ToWide(proposal.spec.columns.front().second))
               << L"\"";
        } else if (proposal.spec.strategy == JoinStrategy::SourceRowId) {
            ss << L",\"resultColumn\":\"" << EscapeJson(Utf8ToWide(proposal.spec.resultColumn)) << L"\""
               << L",\"sourceColumn\":\"" << EscapeJson(Utf8ToWide(proposal.spec.sourceColumn)) << L"\"";
        }
        ss << L"}";
    }
    ss << L"]}";
    return ss.str();
}

std::vector<std::string> ReadJsonStringArray(const std::wstring& json, const wchar_t* key) {
    const std::wstring token = std::wstring(L"\"") + key + L"\":";
    const size_t keyPos = json.find(token);
    if (keyPos == std::wstring::npos) {
        return {};
    }
    const size_t open = json.find(L'[', keyPos);
    if (open == std::wstring::npos) {
        return {};
    }
    const size_t close = json.find(L']', open);
    if (close == std::wstring::npos) {
        return {};
    }

    std::vector<std::string> out;
    size_t i = open + 1;
    while (i < close) {
        while (i < close && (json[i] == L' ' || json[i] == L',')) {
            ++i;
        }
        if (i >= close || json[i] != L'"') {
            break;
        }
        ++i;
        std::wstring item;
        while (i < close) {
            const wchar_t c = json[i];
            if (c == L'\\' && i + 1 < close) {
                item += json[i + 1];
                i += 2;
                continue;
            }
            if (c == L'"') {
                ++i;
                break;
            }
            item += c;
            ++i;
        }
        if (!item.empty()) {
            out.push_back(ToUtf8(item));
        }
    }
    return out;
}

std::vector<uint32_t> ReadJsonUint32Array(const std::wstring& json, const wchar_t* key) {
    const std::wstring token = std::wstring(L"\"") + key + L"\":";
    const size_t keyPos = json.find(token);
    if (keyPos == std::wstring::npos) {
        return {};
    }
    const size_t open = json.find(L'[', keyPos);
    if (open == std::wstring::npos) {
        return {};
    }
    const size_t close = json.find(L']', open);
    if (close == std::wstring::npos) {
        return {};
    }

    std::vector<uint32_t> out;
    size_t i = open + 1;
    while (i < close) {
        while (i < close && (json[i] == L' ' || json[i] == L',')) {
            ++i;
        }
        if (i >= close) {
            break;
        }
        size_t end = i;
        while (end < close && json[end] != L',') {
            ++end;
        }
        const std::wstring item = json.substr(i, end - i);
        wchar_t* parseEnd = nullptr;
        const unsigned long value = wcstoul(item.c_str(), &parseEnd, 10);
        if (parseEnd != item.c_str()) {
            out.push_back(static_cast<uint32_t>(value));
        }
        i = end + 1;
    }
    return out;
}

void ApplyOverlayColumnEdit(OverlayColumnSpec& col, const std::string& columnType, bool isDatetime) {
    if (!columnType.empty()) {
        col.type = OverlayColumnTypeFromString(columnType);
    }
    col.isDatetime = isDatetime;
    if (col.type == OverlayColumnType::F64) {
        col.expr = BuildOverlayF64Expr(col.physical, col.isDatetime);
    } else if (col.type == OverlayColumnType::I32) {
        col.expr = "TRY_CAST(" + EscapeSqlIdentifier(col.physical) + " AS INTEGER)";
    } else {
        col.expr = EscapeSqlIdentifier(col.physical);
    }
}

bool ReadJsonBool(const std::wstring& json, const wchar_t* key, bool defaultValue) {
    const std::wstring token = std::wstring(L"\"") + key + L"\":";
    const size_t pos = json.find(token);
    if (pos == std::wstring::npos) {
        return defaultValue;
    }
    const size_t valueStart = pos + token.size();
    if (json.compare(valueStart, 4, L"true") == 0) {
        return true;
    }
    if (json.compare(valueStart, 5, L"false") == 0) {
        return false;
    }
    return defaultValue;
}

ChartRequest ParseChartRequest(const std::wstring& json) {
    ChartRequest req{};
    if (json.find(L"\"op\":\"requestChart\"") == std::wstring::npos) {
        return req;
    }

    const std::wstring category = ReadJsonString(json, L"categoryColumn");
    if (!category.empty()) {
        req.categoryColumn = ToUtf8(category);
        req.hasConfig = true;
    }

    const std::vector<std::string> values = ReadJsonStringArray(json, L"valueColumns");
    if (!values.empty()) {
        req.valueColumns = values;
        req.hasConfig = true;
    }

    const std::wstring chartType = ReadJsonString(json, L"chartType");
    if (!chartType.empty()) {
        req.chartType = ToUtf8(chartType);
        req.hasConfig = true;
    }

    const std::wstring mode = ReadJsonString(json, L"mode");
    if (!mode.empty()) {
        req.mode = ToUtf8(mode);
    }

    const std::wstring groupBy = ReadJsonString(json, L"groupBy");
    if (!groupBy.empty()) {
        req.groupBy = ToUtf8(groupBy);
    }

    const std::wstring splitBy = ReadJsonString(json, L"splitBy");
    if (!splitBy.empty()) {
        req.splitBy = ToUtf8(splitBy);
    }

    req.aggFuncs = ReadJsonStringArray(json, L"aggFuncs");

    const std::wstring indexColumn = ReadJsonString(json, L"indexColumn");
    if (!indexColumn.empty()) {
        req.indexColumn = ToUtf8(indexColumn);
        req.hasConfig = true;
    }

    req.transposeHeaders = ReadJsonBool(json, L"transposeHeaders", true);

    const std::wstring overlayId = ReadJsonString(json, L"overlayId");
    if (!overlayId.empty()) {
        req.overlayId = ToUtf8(overlayId);
    }

    return req;
}

void ResolveDefaultChartColumns(const ColumnTable& table, int& categoryCol, std::vector<int>& valueCols) {
    categoryCol = -1;
    valueCols.clear();

    for (size_t i = 0; i < table.ColumnCount(); ++i) {
        const auto& meta = table.ColumnMetaAt(i);
        if (categoryCol < 0 &&
            (meta.type == ColumnType::Utf8 || (meta.type == ColumnType::F64 && meta.isDatetime))) {
            categoryCol = static_cast<int>(i);
            break;
        }
    }
    if (categoryCol < 0) {
        for (size_t i = 0; i < table.ColumnCount(); ++i) {
            const auto& meta = table.ColumnMetaAt(i);
            if (meta.type == ColumnType::F64 || meta.type == ColumnType::I32) {
                categoryCol = static_cast<int>(i);
                break;
            }
        }
    }

    for (size_t i = 0; i < table.ColumnCount(); ++i) {
        if (static_cast<int>(i) == categoryCol) {
            continue;
        }
        const auto& meta = table.ColumnMetaAt(i);
        if (meta.type == ColumnType::F64 || meta.type == ColumnType::I32) {
            valueCols.push_back(static_cast<int>(i));
            if (valueCols.size() >= 3) {
                break;
            }
        }
    }

    if (valueCols.empty() && categoryCol >= 0) {
        const auto& meta = table.ColumnMetaAt(static_cast<size_t>(categoryCol));
        if (meta.type == ColumnType::F64) {
            valueCols.push_back(categoryCol);
            categoryCol = -1;
        }
    }
}

} // namespace

void DataChannel::Initialize(Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment,
                             Microsoft::WRL::ComPtr<ICoreWebView2> webview, DataCatalog* catalog) {
    m_catalog = catalog;
    if (FAILED(environment.As(&m_environment))) {
        AppLog::Error("DataChannel", "ICoreWebView2Environment12 not available");
        throw std::runtime_error("ICoreWebView2Environment12 not available");
    }
    if (FAILED(webview.As(&m_webview))) {
        AppLog::Error("DataChannel", "ICoreWebView2_17 not available");
        throw std::runtime_error("ICoreWebView2_17 not available");
    }
}

void DataChannel::PostChartError(const char* context, const std::string& detail) {
    AppLog::Error(context, detail);
    if (m_postMessage) {
        m_postMessage(L"{\"op\":\"chartError\",\"detail\":\"" + EscapeJson(Utf8ToWide(detail)) + L"\"}");
    }
}

Microsoft::WRL::ComPtr<ICoreWebView2SharedBuffer> DataChannel::AcquireBuffer(size_t minBytes,
                                                                               PooledBuffer** outSlot) {
    std::lock_guard lock(m_mutex);
    for (auto& slot : m_pool) {
        if (!slot.inUse && slot.capacity >= minBytes) {
            slot.inUse = true;
            *outSlot = &slot;
            return slot.shared;
        }
    }

    PooledBuffer slot{};
    const size_t capacity = (std::max)(minBytes, static_cast<size_t>(1024 * 1024));
    Microsoft::WRL::ComPtr<ICoreWebView2SharedBuffer> shared;
    if (FAILED(m_environment->CreateSharedBuffer(static_cast<UINT64>(capacity), &shared))) {
        throw std::runtime_error("CreateSharedBuffer failed");
    }
    slot.shared = shared;
    slot.capacity = capacity;
    slot.inUse = true;
    m_pool.push_back(slot);
    *outSlot = &m_pool.back();
    return shared;
}

void DataChannel::ReleaseBuffer(PooledBuffer* slot) {
    if (!slot) {
        return;
    }
    std::lock_guard lock(m_mutex);
    slot->inUse = false;
    if (slot->shared) {
        slot->shared->Close();
        slot->shared.Reset();
        slot->capacity = 0;
    }
}

std::string DataChannel::ResolveTableId(const std::wstring& datasetId) const {
    if (!m_catalog) {
        return {};
    }
    if (datasetId.empty() || datasetId == L"sales-demo") {
        return m_catalog->DefaultTableId();
    }
    return ToUtf8(datasetId);
}

std::string DataChannel::ResolveOverlayId(const std::wstring& overlayId, const std::string& tableId,
                                          const std::string& contextHint) const {
    if (!overlayId.empty()) {
        return ToUtf8(overlayId);
    }
    if (!m_catalog) {
        return {};
    }
    if (const TableAsset* table = m_catalog->FindTable(tableId)) {
        if (!contextHint.empty()) {
            if (const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*table, {}, contextHint)) {
                return overlay->id;
            }
        }
        if (tableId == m_catalog->ActiveTableId()) {
            const std::string& activeOverlay = m_catalog->ActiveOverlayId();
            if (!activeOverlay.empty() && m_catalog->FindOverlay(*table, activeOverlay)) {
                return activeOverlay;
            }
        }
        if (const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*table, {})) {
            return overlay->id;
        }
    }
    return m_catalog->ActiveOverlayId();
}

std::string DataChannel::ResolveGridOverlayId(const std::wstring& overlayId, const std::string& tableId) const {
    if (!m_catalog) {
        return {};
    }
    const TableAsset* asset = m_catalog->FindTable(tableId);
    if (!asset) {
        return {};
    }

    const auto isChartOverlay = [&](const std::string& id) {
        if (const SchemaOverlay* overlay = m_catalog->FindOverlay(*asset, id)) {
            return overlay->context == OverlayContext::Chart;
        }
        return false;
    };

    if (!overlayId.empty()) {
        const std::string requested = ToUtf8(overlayId);
        if (!isChartOverlay(requested)) {
            return requested;
        }
    } else if (tableId == m_catalog->ActiveTableId()) {
        const std::string& activeOverlay = m_catalog->ActiveOverlayId();
        if (!activeOverlay.empty() && !isChartOverlay(activeOverlay)) {
            return activeOverlay;
        }
    }

    if (const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*asset, {})) {
        return overlay->id;
    }
    return {};
}

ColumnTable DataChannel::LoadTable(const std::string& tableId, const std::string& overlayId,
                                   const std::string& contextHint) const {
    if (!m_catalog) {
        return {};
    }
    const std::string resolvedOverlay = overlayId.empty() ? ResolveOverlayId(L"", tableId, contextHint) : overlayId;
    return m_catalog->GetFullTable(tableId, resolvedOverlay);
}

std::wstring DataChannel::BuildDatasetInfoJson(const std::wstring& datasetId, const std::wstring& overlayId) const {
    if (!m_catalog) {
        return L"{\"op\":\"datasetInfo\",\"datasetId\":\"" + EscapeJson(datasetId) + L"\",\"rowCount\":0,\"columns\":[]}";
    }

    const std::string tableId = ResolveTableId(datasetId);
    const TableAsset* asset = m_catalog->FindTable(tableId);
    if (!asset) {
        return L"{\"op\":\"datasetInfo\",\"datasetId\":\"" + EscapeJson(datasetId) + L"\",\"rowCount\":0,\"columns\":[]}";
    }

    const std::string gridOverlayId = ResolveGridOverlayId(overlayId, tableId);
    const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*asset, gridOverlayId);
    const SchemaOverlay* chartOverlay = m_catalog->ResolveOverlay(*asset, {}, "chart");
    std::wstringstream ss;
    ss << L"{\"op\":\"datasetInfo\",\"datasetId\":\"" << EscapeJson(Utf8ToWide(tableId)) << L"\""
       << L",\"overlayId\":\"" << EscapeJson(Utf8ToWide(gridOverlayId)) << L"\""
       << L",\"displayName\":\"" << EscapeJson(Utf8ToWide(asset->displayName)) << L"\""
       << L",\"rowCount\":" << asset->rowCount << L",\"columns\":[";

    const auto appendColumns = [&](const SchemaOverlay* ovl) {
        if (!ovl) {
            return;
        }
        for (size_t i = 0; i < ovl->columns.size(); ++i) {
            if (i > 0) {
                ss << L",";
            }
            const auto& col = ovl->columns[i];
            ss << L"{\"name\":\"" << EscapeJson(Utf8ToWide(col.logical)) << L"\""
               << L",\"type\":\"" << ColumnTypeToString(OverlayColumnTypeToColumnType(col.type)) << L"\"";
            if (col.isDatetime) {
                ss << L",\"semantic\":\"datetime\"";
            }
            ss << L"}";
        }
    };

    appendColumns(overlay);
    ss << L"],\"chartColumns\":[";
    appendColumns(chartOverlay);
    ss << L"]}";
    return ss.str();
}

void DataChannel::PostProjectInfo() {
    if (!m_postMessage || !m_catalog) {
        return;
    }
    std::wstringstream ss;
    ss << L"{\"op\":\"projectInfo\",\"activeTableId\":\"" << EscapeJson(Utf8ToWide(m_catalog->ActiveTableId()))
       << L"\",\"activeOverlayId\":\"" << EscapeJson(Utf8ToWide(m_catalog->ActiveOverlayId()))
       << L"\",\"logFilePath\":\"" << EscapeJson(AppLog::FilePath()) << L"\",\"tables\":[";
    for (size_t i = 0; i < m_catalog->Tables().size(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        const auto& table = m_catalog->Tables()[i];
        ss << L"{\"id\":\"" << EscapeJson(Utf8ToWide(table.id)) << L"\",\"displayName\":\""
           << EscapeJson(Utf8ToWide(table.displayName)) << L"\",\"kind\":\""
           << (table.kind == TableKind::Source   ? L"source"
               : table.kind == TableKind::Joined ? L"joined"
                                                 : L"result")
           << L"\",\"joinRelationshipId\":\"" << EscapeJson(Utf8ToWide(table.joinRelationshipId))
           << L"\",\"rowCount\":" << table.rowCount
           << L",\"hasFileOrigin\":" << (table.hasFileOrigin ? L"true" : L"false")
           << L",\"overlayNeedsReview\":" << (table.overlayNeedsReview ? L"true" : L"false")
           << L",\"physicalColumns\":[";
        for (size_t c = 0; c < table.physicalColumns.size(); ++c) {
            if (c > 0) {
                ss << L",";
            }
            ss << L"\"" << EscapeJson(Utf8ToWide(table.physicalColumns[c])) << L"\"";
        }
        ss << L"],\"overlays\":[";
        for (size_t o = 0; o < table.overlays.size(); ++o) {
            if (o > 0) {
                ss << L",";
            }
            const auto& overlay = table.overlays[o];
            ss << L"{\"id\":\"" << EscapeJson(Utf8ToWide(overlay.id)) << L"\",\"name\":\""
               << EscapeJson(Utf8ToWide(overlay.name)) << L"\",\"context\":\""
               << EscapeJson(Utf8ToWide(OverlayContextToString(overlay.context))) << L"\",\"isDefault\":"
               << (overlay.isDefault ? L"true" : L"false") << L",\"columns\":[";
            for (size_t col = 0; col < overlay.columns.size(); ++col) {
                if (col > 0) {
                    ss << L",";
                }
                const auto& spec = overlay.columns[col];
                ss << L"{\"physical\":\"" << EscapeJson(Utf8ToWide(spec.physical)) << L"\",\"logical\":\""
                   << EscapeJson(Utf8ToWide(spec.logical)) << L"\",\"type\":\""
                   << ColumnTypeToString(OverlayColumnTypeToColumnType(spec.type)) << L"\"";
                if (spec.isDatetime) {
                    ss << L",\"isDatetime\":true";
                }
                ss << L"}";
            }
            ss << L"]}";
        }
        ss << L"]}";
    }
    ss << L"],\"relationships\":[";
    for (size_t r = 0; r < m_catalog->Relationships().size(); ++r) {
        if (r > 0) {
            ss << L",";
        }
        const auto& rel = m_catalog->Relationships()[r];
        const TableAsset* fromTable = m_catalog->FindTable(rel.fromTableId);
        const TableAsset* toTable = m_catalog->FindTable(rel.toTableId);
        ss << L"{\"id\":\"" << EscapeJson(Utf8ToWide(rel.id)) << L"\",\"from\":\"" << EscapeJson(Utf8ToWide(rel.fromTableId))
           << L"\",\"to\":\"" << EscapeJson(Utf8ToWide(rel.toTableId)) << L"\",\"fromOverlayId\":\""
           << EscapeJson(Utf8ToWide(rel.fromOverlayId)) << L"\",\"toOverlayId\":\""
           << EscapeJson(Utf8ToWide(rel.toOverlayId)) << L"\",\"fromName\":\""
           << EscapeJson(fromTable ? Utf8ToWide(fromTable->displayName) : Utf8ToWide(rel.fromTableId))
           << L"\",\"toName\":\"" << EscapeJson(toTable ? Utf8ToWide(toTable->displayName) : Utf8ToWide(rel.toTableId))
           << L"\",\"kind\":\""
           << (rel.kind == RelationshipKind::JoinOn       ? L"join_on"
               : rel.kind == RelationshipKind::DerivedFrom ? L"derived_from"
                                                           : L"row_map")
           << L"\",\"joinSpec\":";
        if (rel.kind == RelationshipKind::JoinOn) {
            ss << JoinSpecSummaryJson(DataCatalog::ParseJoinSpec(rel.payloadJson));
        } else {
            ss << L"null";
        }
        ss << L"}";
    }
    ss << L"]}";
    m_postMessage(ss.str());
}

void DataChannel::PostDatasetInfo(const std::wstring& datasetId, const std::wstring& overlayId) {
    if (m_postMessage) {
        m_postMessage(BuildDatasetInfoJson(datasetId, overlayId));
    }
}

void DataChannel::InvalidateGridFilterCache() {
    m_gridFilterActive = false;
    m_cachedGridFilter = {};
    m_filteredRowIndices.clear();
}

const std::vector<size_t>& DataChannel::EnsureFilteredRowIndices(const ColumnTable& table,
                                                                 const GridRowFilter& filter) {
    const auto sameFilter = [&]() {
        return m_cachedGridFilter.groupByColumn == filter.groupByColumn &&
               m_cachedGridFilter.groupValue == filter.groupValue &&
               m_cachedGridFilter.splitByColumn == filter.splitByColumn &&
               m_cachedGridFilter.splitValue == filter.splitValue &&
               m_cachedGridFilter.hasRange == filter.hasRange &&
               m_cachedGridFilter.rangeColumn == filter.rangeColumn &&
               m_cachedGridFilter.rangeMin == filter.rangeMin &&
               m_cachedGridFilter.rangeMax == filter.rangeMax;
    };

    if (!m_gridFilterActive || !sameFilter()) {
        m_cachedGridFilter = filter;
        m_filteredRowIndices = BuildFilteredRowIndices(table, filter);
        m_gridFilterActive = true;
    }
    return m_filteredRowIndices;
}

void DataChannel::PublishDataset(const std::wstring& datasetId) {
    InvalidateGridFilterCache();
    const std::wstring resolvedId =
        datasetId.empty() ? Utf8ToWide(m_catalog ? m_catalog->DefaultTableId() : std::string{}) : datasetId;
    const std::string tableId = ResolveTableId(resolvedId);
    const std::wstring activeOverlay =
        m_catalog ? Utf8ToWide(m_catalog->ActiveOverlayId()) : std::wstring{};
    const std::wstring gridOverlay = Utf8ToWide(ResolveGridOverlayId(activeOverlay, tableId));
    PostProjectInfo();
    PostDatasetInfo(resolvedId, gridOverlay);
    PostGridSlice(resolvedId, 0, kDefaultGridSliceRows, nullptr, gridOverlay);
}

void DataChannel::LoadDemoDataset(size_t rowCount) {
    if (!m_catalog) {
        return;
    }
    m_catalog->LoadDemoTable(rowCount);
    PublishDataset(Utf8ToWide(m_catalog->DefaultTableId()));
}

std::wstring DataChannel::BuildDatasetReadyJson(const std::wstring& datasetId, const std::wstring& purpose,
                                                uint64_t rowCount, uint64_t sequence, size_t byteLength,
                                                size_t sliceOffset, size_t sliceCount,
                                                const std::vector<ColumnDescriptor>& columns,
                                                const std::wstring& chartXColumn,
                                                const std::vector<std::wstring>& chartYColumns,
                                                const std::wstring& chartXSemantic,
                                                const std::wstring& chartType,
                                                const std::vector<uint32_t>& chartPointRows,
                                                const std::vector<std::wstring>& pointCategories,
                                                bool chartXIsRowIndex,
                                                bool summary,
                                                const std::wstring& aggLabel,
                                                const std::wstring& chartGroupByColumn,
                                                const std::wstring& chartSplitByColumn,
                                                bool gridFilterActive,
                                                size_t filteredTotal,
                                                const std::wstring& filterGroupBy,
                                                const std::wstring& filterGroupValue,
                                                const std::wstring& filterSplitBy,
                                                const std::wstring& filterSplitValue,
                                                const std::vector<uint32_t>& sourceRowIndices,
                                                const std::wstring& filterRangeColumn,
                                                double filterRangeMin,
                                                double filterRangeMax,
                                                bool filterHasRange,
                                                int64_t highlightFilteredRow) {
    std::wstringstream ss;
    ss << L"{\"op\":\"datasetReady\",\"datasetId\":\"" << EscapeJson(datasetId) << L"\""
       << L",\"purpose\":\"" << purpose << L"\""
       << L",\"bufferKind\":\"columnar-v1\""
       << L",\"byteLength\":" << byteLength << L",\"rowCount\":" << rowCount << L",\"sequence\":" << sequence
       << L",\"slice\":{\"offset\":" << sliceOffset << L",\"count\":" << sliceCount << L"},\"columns\":[";

    for (size_t i = 0; i < columns.size(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        ss << L"{\"name\":\"" << EscapeJson(Utf8ToWide(columns[i].name)) << L"\",\"type\":\"" << ColumnTypeToString(columns[i].type) << L"\",\"offset\":"
           << columns[i].byteOffset << L",\"length\":" << columns[i].byteLength;
        if (columns[i].isDatetime) {
            ss << L",\"semantic\":\"datetime\"";
        }
        ss << L"}";
    }
    ss << L"]";

    if (!chartXColumn.empty() || !chartYColumns.empty()) {
        ss << L",\"chart\":{\"xColumn\":\"" << EscapeJson(chartXColumn) << L"\"";
        if (!chartYColumns.empty()) {
            ss << L",\"yColumns\":[";
            for (size_t i = 0; i < chartYColumns.size(); ++i) {
                if (i > 0) {
                    ss << L",";
                }
                ss << L"\"" << EscapeJson(chartYColumns[i]) << L"\"";
            }
            ss << L"]";
            if (chartYColumns.size() == 1) {
                ss << L",\"yColumn\":\"" << EscapeJson(chartYColumns[0]) << L"\"";
            }
        }
        if (!chartType.empty()) {
            ss << L",\"chartType\":\"" << EscapeJson(chartType) << L"\"";
        }
        if (!chartXSemantic.empty()) {
            ss << L",\"xSemantic\":\"" << chartXSemantic << L"\"";
        }
        if (chartXIsRowIndex) {
            ss << L",\"xIsRowIndex\":true";
        }
        if (!chartPointRows.empty()) {
            ss << L",\"pointRows\":[";
            for (size_t i = 0; i < chartPointRows.size(); ++i) {
                if (i > 0) {
                    ss << L",";
                }
                ss << chartPointRows[i];
            }
            ss << L"]";
        }
        if (!pointCategories.empty()) {
            ss << L",\"pointCategories\":[";
            for (size_t i = 0; i < pointCategories.size(); ++i) {
                if (i > 0) {
                    ss << L",";
                }
                ss << L"\"" << EscapeJson(pointCategories[i]) << L"\"";
            }
            ss << L"]";
        }
        if (summary) {
            ss << L",\"summary\":true";
            if (!aggLabel.empty()) {
                ss << L",\"aggLabel\":\"" << EscapeJson(aggLabel) << L"\"";
            }
        }
        if (!chartGroupByColumn.empty()) {
            ss << L",\"groupByColumn\":\"" << EscapeJson(chartGroupByColumn) << L"\"";
        }
        if (!chartSplitByColumn.empty()) {
            ss << L",\"splitByColumn\":\"" << EscapeJson(chartSplitByColumn) << L"\"";
        }
        ss << L"}";
    }

    if (purpose == L"grid" && gridFilterActive) {
        ss << L",\"filteredTotal\":" << filteredTotal;
        ss << L",\"filter\":{\"groupBy\":\"" << EscapeJson(filterGroupBy) << L"\""
           << L",\"groupValue\":\"" << EscapeJson(filterGroupValue) << L"\"";
        if (!filterSplitBy.empty()) {
            ss << L",\"splitBy\":\"" << EscapeJson(filterSplitBy) << L"\""
               << L",\"splitValue\":\"" << EscapeJson(filterSplitValue) << L"\"";
        }
        if (filterHasRange && !filterRangeColumn.empty()) {
            ss << L",\"rangeColumn\":\"" << EscapeJson(filterRangeColumn) << L"\""
               << L",\"rangeMin\":" << filterRangeMin << L",\"rangeMax\":" << filterRangeMax;
        }
        ss << L"}";
        if (highlightFilteredRow >= 0) {
            ss << L",\"highlightFilteredRow\":" << highlightFilteredRow;
        }
        if (!sourceRowIndices.empty()) {
            ss << L",\"sourceRowIndices\":[";
            for (size_t i = 0; i < sourceRowIndices.size(); ++i) {
                if (i > 0) {
                    ss << L",";
                }
                ss << sourceRowIndices[i];
            }
            ss << L"]";
        }
    } else if (purpose == L"grid" && highlightFilteredRow >= 0) {
        ss << L",\"highlightFilteredRow\":" << highlightFilteredRow;
    }

    ss << L"}";
    return ss.str();
}

void DataChannel::PostColumnarBuffer(PooledBuffer* slot, size_t /*byteLength*/, const std::wstring& metadataJson) {
    COREWEBVIEW2_SHARED_BUFFER_ACCESS access = COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY;
    if (FAILED(m_webview->PostSharedBufferToScript(slot->shared.Get(), access, metadataJson.c_str()))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("PostSharedBufferToScript failed");
    }
}

void DataChannel::PostChartDataset(const std::wstring& datasetId, size_t offset, size_t count,
                                   const ChartRequest& chart) {
    const std::string tableId = ResolveTableId(datasetId);
    const std::string resolvedOverlay =
        chart.overlayId.empty() ? ResolveOverlayId(L"", tableId, "chart") : chart.overlayId;
    ColumnTable table = LoadTable(tableId, resolvedOverlay);
    if (table.RowCount() == 0) {
        return;
    }

    size_t sliceOffset = offset;
    size_t sliceCount = count;

    if (count == 0) {
        sliceOffset = 0;
        sliceCount = table.RowCount();
    } else {
        sliceCount = (std::min)(count, table.RowCount() - (std::min)(offset, table.RowCount()));
    }

    int categoryCol = -1;
    std::vector<int> valueCols;

    if (chart.hasConfig && !chart.categoryColumn.empty() && !chart.valueColumns.empty()) {
        categoryCol = table.FindColumnIndexByName(chart.categoryColumn);
        for (const std::string& name : chart.valueColumns) {
            const int idx = table.FindColumnIndexByName(name);
            if (idx >= 0 && idx != categoryCol) {
                valueCols.push_back(idx);
            }
        }
    }

    if (categoryCol < 0 || valueCols.empty()) {
        ResolveDefaultChartColumns(table, categoryCol, valueCols);
    }

    if (valueCols.empty()) {
        return;
    }

    const auto& categoryMeta =
        categoryCol >= 0 ? table.ColumnMetaAt(static_cast<size_t>(categoryCol)) : ColumnMeta{};
    std::wstring xName = categoryCol >= 0 ? Utf8ToWide(categoryMeta.name) : L"row";
    std::wstring xSemantic;
    bool useRowIndexX = false;

    std::vector<double> xValues;
    if (categoryCol >= 0) {
        switch (categoryMeta.type) {
        case ColumnType::F64:
            ExtractF64Slice(table, categoryCol, sliceOffset, sliceCount, xValues);
            xSemantic = categoryMeta.isDatetime ? L"datetime" : L"linear";
            break;
        case ColumnType::I32:
            ExtractI32AsF64Slice(table, categoryCol, sliceOffset, sliceCount, xValues);
            xSemantic = L"linear";
            break;
        case ColumnType::Utf8:
            useRowIndexX = true;
            xSemantic = L"category";
            BuildRowIndexX(sliceOffset, sliceCount, xValues);
            break;
        default:
            break;
        }
    } else {
        BuildRowIndexX(sliceOffset, sliceCount, xValues);
    }

    std::vector<std::vector<double>> ySeries;
    std::vector<std::wstring> yNames;
    ySeries.reserve(valueCols.size());
    yNames.reserve(valueCols.size());

    for (int yCol : valueCols) {
        const auto& yMeta = table.ColumnMetaAt(static_cast<size_t>(yCol));
        yNames.push_back(Utf8ToWide(yMeta.name));
        std::vector<double> yValues;
        if (yMeta.type == ColumnType::F64) {
            ExtractF64Slice(table, yCol, sliceOffset, sliceCount, yValues);
        } else {
            ExtractI32AsF64Slice(table, yCol, sliceOffset, sliceCount, yValues);
        }
        ySeries.push_back(std::move(yValues));
    }

    const size_t n = (std::min)(xValues.size(), ySeries.empty() ? 0 : ySeries[0].size());
    if (n == 0) {
        return;
    }

    DownsampleResult ds = DownsampleMinMax(xValues.data(), ySeries[0].data(), n, kChartTargetPoints);

    std::vector<std::vector<double>> downsampledY;
    downsampledY.reserve(ySeries.size());
    for (size_t s = 0; s < ySeries.size(); ++s) {
        if (s == 0) {
            downsampledY.push_back(ds.values);
            continue;
        }
        DownsampleResult dsY =
            DownsampleMinMax(xValues.data(), ySeries[s].data(), n, kChartTargetPoints);
        downsampledY.push_back(std::move(dsY.values));
    }

    std::vector<std::wstring> pointCategories;
    if (useRowIndexX && categoryCol >= 0 && !ds.rowIndices.empty()) {
        pointCategories.reserve(ds.rowIndices.size());
        for (uint32_t rowIndex : ds.rowIndices) {
            pointCategories.push_back(Utf8ToWide(ReadUtf8Cell(table, categoryCol, sliceOffset + rowIndex)));
        }
    }

    ColumnarHeader header{};
    header.rowCount = ds.timestamps.size();
    header.columnCount = static_cast<uint32_t>(1 + downsampledY.size());
    header.columns.reserve(header.columnCount);

    size_t blobOffset = 0;
    header.columns.push_back(
        {ToUtf8(xName), ColumnType::F64, xSemantic == L"datetime", blobOffset, ds.timestamps.size() * sizeof(double)});
    blobOffset += ds.timestamps.size() * sizeof(double);

    for (size_t s = 0; s < downsampledY.size(); ++s) {
        header.columns.push_back({ToUtf8(yNames[s]), ColumnType::F64, false, blobOffset,
                                  downsampledY[s].size() * sizeof(double)});
        blobOffset += downsampledY[s].size() * sizeof(double);
    }

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    std::vector<const void*> blobs;
    blobs.reserve(1 + downsampledY.size());
    blobs.push_back(ds.timestamps.data());
    for (const auto& ys : downsampledY) {
        blobs.push_back(ys.data());
    }
    WriteColumnarBuffer(base, totalBytes, header, blobs);

    std::vector<uint32_t> chartPointRows;
    if (m_catalog) {
        const TableAsset* asset = m_catalog->FindTable(tableId);
        const SchemaOverlay* overlay = asset ? m_catalog->ResolveOverlay(*asset, resolvedOverlay) : nullptr;
        if (overlay) {
            const std::vector<int64_t> sliceRowIds =
                m_catalog->Store().QueryRowIds(overlay->viewName, sliceOffset, sliceCount);
            chartPointRows.reserve(ds.rowIndices.size());
            for (uint32_t rowIndex : ds.rowIndices) {
                if (rowIndex < sliceRowIds.size()) {
                    chartPointRows.push_back(static_cast<uint32_t>(sliceRowIds[rowIndex]));
                }
            }
        }
    }
    if (chartPointRows.empty()) {
        chartPointRows = ds.rowIndices;
        for (uint32_t& rowIndex : chartPointRows) {
            rowIndex += static_cast<uint32_t>(sliceOffset);
        }
    }

    const std::wstring chartType = chart.hasConfig && !chart.chartType.empty() ? Utf8ToWide(chart.chartType)
                                                                               : L"line";
    const uint64_t seq = ++m_sequence;
    const bool xIsRowIndex = useRowIndexX || categoryCol < 0;
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, sliceOffset,
                                            sliceCount, header.columns, xName, yNames, xSemantic, chartType,
                                            chartPointRows, pointCategories, xIsRowIndex);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostComponentsChart(const std::wstring& datasetId, size_t offset, size_t count,
                                      const ChartRequest& chart) {
    const std::string tableId = ResolveTableId(datasetId);
    ColumnTable table = LoadTable(tableId, ResolveOverlayId(L"", tableId, "chart"));
    if (table.RowCount() == 0) {
        return;
    }

    size_t sliceOffset = offset;
    size_t sliceCount = count;
    if (count == 0) {
        sliceOffset = 0;
        sliceCount = table.RowCount();
    } else {
        sliceCount = (std::min)(count, table.RowCount() - (std::min)(offset, table.RowCount()));
    }

    int indexCol = -1;
    if (!chart.indexColumn.empty()) {
        indexCol = table.FindColumnIndexByName(chart.indexColumn);
    }

    std::vector<double> xValues;
    std::wstring xName = L"period";
    std::wstring xSemantic = L"linear";

    if (indexCol >= 0) {
        const auto& indexMeta = table.ColumnMetaAt(static_cast<size_t>(indexCol));
        xName = Utf8ToWide(indexMeta.name);
        switch (indexMeta.type) {
        case ColumnType::F64:
            ExtractF64Slice(table, indexCol, sliceOffset, sliceCount, xValues);
            xSemantic = indexMeta.isDatetime ? L"datetime" : L"linear";
            break;
        case ColumnType::I32:
            ExtractI32AsF64Slice(table, indexCol, sliceOffset, sliceCount, xValues);
            xSemantic = L"linear";
            break;
        default:
            indexCol = -1;
            break;
        }
    }
    if (indexCol < 0) {
        BuildRowIndexX(sliceOffset, sliceCount, xValues);
        xName = L"period";
        xSemantic = L"linear";
    }

    std::vector<std::vector<double>> ySeries;
    std::vector<std::wstring> yNames;

    if (chart.transposeHeaders) {
        for (const std::string& name : chart.valueColumns) {
            const int yCol = table.FindColumnIndexByName(name);
            if (yCol < 0 || yCol == indexCol) {
                continue;
            }
            const auto& yMeta = table.ColumnMetaAt(static_cast<size_t>(yCol));
            if (yMeta.type != ColumnType::F64 && yMeta.type != ColumnType::I32) {
                continue;
            }
            yNames.push_back(Utf8ToWide(yMeta.name));
            std::vector<double> yValues;
            if (yMeta.type == ColumnType::F64) {
                ExtractF64Slice(table, yCol, sliceOffset, sliceCount, yValues);
            } else {
                ExtractI32AsF64Slice(table, yCol, sliceOffset, sliceCount, yValues);
            }
            ySeries.push_back(std::move(yValues));
        }
    } else {
        const int componentCol = table.FindColumnIndexByName(chart.categoryColumn);
        if (componentCol < 0 || chart.valueColumns.empty()) {
            return;
        }
        const int valueCol = table.FindColumnIndexByName(chart.valueColumns[0]);
        if (valueCol < 0) {
            return;
        }

        std::vector<std::string> componentOrder;
        std::vector<std::vector<double>> groupedY;
        std::vector<std::vector<double>> groupedX;

        for (size_t row = 0; row < sliceCount; ++row) {
            const size_t absoluteRow = sliceOffset + row;
            const std::string component = ReadUtf8Cell(table, componentCol, absoluteRow);
            if (component.empty()) {
                continue;
            }

            double yValue = 0.0;
            const auto& valueMeta = table.ColumnMetaAt(static_cast<size_t>(valueCol));
            if (valueMeta.type == ColumnType::F64) {
                const auto* data = table.F64Data(static_cast<size_t>(valueCol));
                if (!data || absoluteRow >= data->size()) {
                    continue;
                }
                yValue = (*data)[absoluteRow];
            } else if (valueMeta.type == ColumnType::I32) {
                const auto* data = table.I32Data(static_cast<size_t>(valueCol));
                if (!data || absoluteRow >= data->size()) {
                    continue;
                }
                yValue = static_cast<double>((*data)[absoluteRow]);
            } else {
                continue;
            }

            const double xValue = row < xValues.size() ? xValues[row] : static_cast<double>(absoluteRow);
            auto it = std::find(componentOrder.begin(), componentOrder.end(), component);
            size_t seriesIndex = 0;
            if (it == componentOrder.end()) {
                componentOrder.push_back(component);
                groupedY.emplace_back();
                groupedX.emplace_back();
                seriesIndex = groupedY.size() - 1;
            } else {
                seriesIndex = static_cast<size_t>(it - componentOrder.begin());
            }
            groupedX[seriesIndex].push_back(xValue);
            groupedY[seriesIndex].push_back(yValue);
        }

        yNames.reserve(componentOrder.size());
        ySeries.reserve(componentOrder.size());
        for (size_t i = 0; i < componentOrder.size(); ++i) {
            yNames.push_back(Utf8ToWide(componentOrder[i]));
            ySeries.push_back(std::move(groupedY[i]));
            if (i == 0) {
                xValues = std::move(groupedX[i]);
            }
        }
    }

    if (ySeries.empty()) {
        return;
    }

    const size_t n = (std::min)(xValues.size(), ySeries.empty() ? 0 : ySeries[0].size());
    if (n == 0) {
        return;
    }

    DownsampleResult ds = DownsampleMinMax(xValues.data(), ySeries[0].data(), n, kChartTargetPoints);

    std::vector<std::vector<double>> downsampledY;
    downsampledY.reserve(ySeries.size());
    for (size_t s = 0; s < ySeries.size(); ++s) {
        if (s == 0) {
            downsampledY.push_back(ds.values);
            continue;
        }
        DownsampleResult dsY =
            DownsampleMinMax(xValues.data(), ySeries[s].data(), n, kChartTargetPoints);
        downsampledY.push_back(std::move(dsY.values));
    }

    ColumnarHeader header{};
    header.rowCount = ds.timestamps.size();
    header.columnCount = static_cast<uint32_t>(1 + downsampledY.size());
    header.columns.reserve(header.columnCount);

    size_t blobOffset = 0;
    header.columns.push_back(
        {ToUtf8(xName), ColumnType::F64, xSemantic == L"datetime", blobOffset, ds.timestamps.size() * sizeof(double)});
    blobOffset += ds.timestamps.size() * sizeof(double);

    for (size_t s = 0; s < downsampledY.size(); ++s) {
        header.columns.push_back({ToUtf8(yNames[s]), ColumnType::F64, false, blobOffset,
                                  downsampledY[s].size() * sizeof(double)});
        blobOffset += downsampledY[s].size() * sizeof(double);
    }

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    std::vector<const void*> blobs;
    blobs.reserve(1 + downsampledY.size());
    blobs.push_back(ds.timestamps.data());
    for (const auto& ys : downsampledY) {
        blobs.push_back(ys.data());
    }
    WriteColumnarBuffer(base, totalBytes, header, blobs);

    const std::string resolvedOverlay = ResolveOverlayId(L"", tableId, "chart");
    std::vector<uint32_t> chartPointRows;
    if (m_catalog) {
        const TableAsset* asset = m_catalog->FindTable(tableId);
        const SchemaOverlay* overlay = asset ? m_catalog->ResolveOverlay(*asset, resolvedOverlay) : nullptr;
        if (overlay) {
            const std::vector<int64_t> sliceRowIds =
                m_catalog->Store().QueryRowIds(overlay->viewName, sliceOffset, sliceCount);
            chartPointRows.reserve(ds.rowIndices.size());
            for (uint32_t rowIndex : ds.rowIndices) {
                if (rowIndex < sliceRowIds.size()) {
                    chartPointRows.push_back(static_cast<uint32_t>(sliceRowIds[rowIndex]));
                }
            }
        }
    }
    if (chartPointRows.empty()) {
        chartPointRows = ds.rowIndices;
        for (uint32_t& rowIndex : chartPointRows) {
            rowIndex += static_cast<uint32_t>(sliceOffset);
        }
    }

    const std::wstring chartType = chart.hasConfig && !chart.chartType.empty() ? Utf8ToWide(chart.chartType)
                                                                               : L"componentsFaceted";
    const uint64_t seq = ++m_sequence;
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, sliceOffset,
                                            sliceCount, header.columns, xName, yNames, xSemantic, chartType,
                                            chartPointRows, {}, true);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostSummaryChart(const std::wstring& datasetId, const ChartRequest& chart) {
    const auto postError = [this](const std::string& detail) { PostChartError("Chart", detail); };

    const std::string tableId = ResolveTableId(datasetId);
    const std::string resolvedOverlay =
        chart.overlayId.empty() ? ResolveOverlayId(L"", tableId, "chart") : chart.overlayId;
    ColumnTable table = LoadTable(tableId, resolvedOverlay);
    if (table.RowCount() == 0) {
        postError("No data loaded");
        return;
    }
    if (chart.groupBy.empty()) {
        postError("No group-by column selected");
        return;
    }
    if (chart.valueColumns.empty()) {
        postError("No value columns selected");
        return;
    }

    AggregateSpec spec{};
    spec.groupByCol = table.FindColumnIndexByName(chart.groupBy);
    if (spec.groupByCol < 0) {
        postError("Group-by column not found: " + chart.groupBy);
        return;
    }
    if (!chart.splitBy.empty()) {
        spec.splitByCol = table.FindColumnIndexByName(chart.splitBy);
        if (spec.splitByCol < 0) {
            postError("Split-by column not found: " + chart.splitBy);
            return;
        }
    }
    for (size_t i = 0; i < chart.valueColumns.size(); ++i) {
        const int col = table.FindColumnIndexByName(chart.valueColumns[i]);
        if (col < 0) {
            postError("Value column not found: " + chart.valueColumns[i]);
            return;
        }
        const AggFunc func = ParseAggFunc(i < chart.aggFuncs.size() ? chart.aggFuncs[i] : "sum");
        spec.values.emplace_back(col, func);
    }

    const AggregateResult agg = ComputeAggregate(table, spec);
    if (!agg.ok) {
        postError(agg.error);
        return;
    }

    // Buffer layout: column 0 = group index (f64), columns 1..N = one f64 column per series.
    const size_t groupCount = agg.categories.size();
    std::vector<double> groupIndexValues(groupCount);
    for (size_t i = 0; i < groupCount; ++i) {
        groupIndexValues[i] = static_cast<double>(i);
    }

    const std::wstring xName = Utf8ToWide(chart.groupBy);
    std::vector<std::wstring> yNames;
    yNames.reserve(agg.seriesNames.size());
    for (const auto& name : agg.seriesNames) {
        yNames.push_back(Utf8ToWide(name));
    }

    std::vector<std::wstring> pointCategories;
    pointCategories.reserve(groupCount);
    for (const auto& category : agg.categories) {
        pointCategories.push_back(Utf8ToWide(category));
    }

    ColumnarHeader header{};
    header.rowCount = groupCount;
    header.columnCount = static_cast<uint32_t>(1 + agg.seriesValues.size());
    header.columns.reserve(header.columnCount);

    size_t blobOffset = 0;
    header.columns.push_back({chart.groupBy, ColumnType::F64, false, blobOffset, groupCount * sizeof(double)});
    blobOffset += groupCount * sizeof(double);
    for (size_t s = 0; s < agg.seriesValues.size(); ++s) {
        header.columns.push_back(
            {agg.seriesNames[s], ColumnType::F64, false, blobOffset, groupCount * sizeof(double)});
        blobOffset += groupCount * sizeof(double);
    }

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    std::vector<const void*> blobs;
    blobs.reserve(1 + agg.seriesValues.size());
    blobs.push_back(groupIndexValues.data());
    for (const auto& series : agg.seriesValues) {
        blobs.push_back(series.data());
    }
    WriteColumnarBuffer(base, totalBytes, header, blobs);

    // Human-readable description, e.g. "Sum of Days by Ward, split by Gender".
    std::string aggLabelUtf8;
    {
        const size_t describedValues = chart.splitBy.empty() ? spec.values.size() : 1;
        for (size_t i = 0; i < describedValues; ++i) {
            if (i > 0) {
                aggLabelUtf8 += ", ";
            }
            const auto& meta = table.ColumnMetaAt(static_cast<size_t>(spec.values[i].first));
            aggLabelUtf8 += AggFuncLabel(spec.values[i].second) + " of " + meta.name;
        }
        aggLabelUtf8 += " by " + chart.groupBy;
        if (!chart.splitBy.empty()) {
            aggLabelUtf8 += ", split by " + chart.splitBy;
        }
        if (agg.truncated) {
            aggLabelUtf8 += " (top " + std::to_string(spec.maxCategories) + ")";
        }
    }

    const std::wstring chartType = !chart.chartType.empty() ? Utf8ToWide(chart.chartType) : L"column";
    const uint64_t seq = ++m_sequence;
    const std::wstring splitByWide = chart.splitBy.empty() ? L"" : Utf8ToWide(chart.splitBy);
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, 0,
                                            table.RowCount(), header.columns, xName, yNames, L"category",
                                            chartType, {}, pointCategories, false, true, Utf8ToWide(aggLabelUtf8),
                                            Utf8ToWide(chart.groupBy), splitByWide);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostGridSlice(const std::wstring& datasetId, size_t offset, size_t count,
                                const GridRowFilter* filter, const std::wstring& overlayId,
                                const std::wstring& filterRangeOverlayId) {
    if (!m_catalog) {
        return;
    }

    const std::string tableId = ResolveTableId(datasetId);
    const TableAsset* asset = m_catalog->FindTable(tableId);
    if (!asset || asset->rowCount == 0) {
        return;
    }

    if (count == 0) {
        count = kDefaultGridSliceRows;
    }

    const std::string resolvedOverlay = ResolveGridOverlayId(overlayId, tableId);
    const bool hasGroupFilter = filter != nullptr && !filter->groupByColumn.empty() && !filter->groupValue.empty();
    const bool hasRangeFilter = filter != nullptr && filter->hasRange && !filter->rangeColumn.empty();
    const bool hasSourceRowsFilter = filter != nullptr && filter->hasSourceRows && !filter->sourceRows.empty();
    const bool useFilter = hasGroupFilter || hasRangeFilter || hasSourceRowsFilter;

    ColumnTable sliceTable;
    size_t sliceOffset = offset;
    size_t filteredTotal = asset->rowCount;
    std::vector<uint32_t> sourceRowIndices;
    int64_t highlightFilteredRow = -1;

    if (useFilter) {
        const std::string filterEvalOverlay = hasRangeFilter && !filterRangeOverlayId.empty()
                                                  ? ToUtf8(filterRangeOverlayId)
                                              : hasRangeFilter
                                                  ? ResolveOverlayId(L"", tableId, "chart")
                                                  : resolvedOverlay;
        ColumnTable full = m_catalog->GetFullTable(tableId, filterEvalOverlay);
        const SchemaOverlay* filterOverlayPtr = m_catalog->ResolveOverlay(*asset, filterEvalOverlay);
        std::vector<int64_t> evalRowIds;
        if (filterOverlayPtr) {
            evalRowIds = m_catalog->Store().QueryRowIds(filterOverlayPtr->viewName, 0, 0);
        }
        const std::vector<size_t> filteredIndices =
            BuildFilteredRowIndices(full, *filter, evalRowIds.empty() ? nullptr : &evalRowIds);
        filteredTotal = filteredIndices.size();
        if (filteredTotal == 0) {
            if (m_postMessage) {
                std::ostringstream diag;
                if (hasSourceRowsFilter) {
                    diag << "sourceRows=" << filter->sourceRows.size();
                }
                if (hasRangeFilter) {
                    diag << "column=" << filter->rangeColumn << " overlay=" << filterEvalOverlay;
                    diag << " range=[" << filter->rangeMin << "," << filter->rangeMax << "]";
                    const int colIdx = FindColumnIndexFlexible(full, filter->rangeColumn);
                    if (colIdx < 0) {
                        diag << " (column not found)";
                    } else {
                        double vmin = std::numeric_limits<double>::infinity();
                        double vmax = -std::numeric_limits<double>::infinity();
                        const auto* values = full.F64Data(static_cast<size_t>(colIdx));
                        if (values) {
                            for (double v : *values) {
                                if (std::isfinite(v)) {
                                    vmin = (std::min)(vmin, v);
                                    vmax = (std::max)(vmax, v);
                                }
                            }
                        }
                        if (std::isfinite(vmin) && std::isfinite(vmax)) {
                            diag << " dataRange=[" << vmin << "," << vmax << "]";
                        }
                    }
                }
                AppLog::Error("Grid", "No rows match filter: " + diag.str());
                PostChartError("Grid", "No rows match the selected filter");
            }
            return;
        }

        if (filter->highlightSourceRow >= 0) {
            const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*asset, resolvedOverlay);
            if (overlay) {
                const std::vector<int64_t> allRowIds =
                    m_catalog->Store().QueryRowIds(overlay->viewName, 0, 0);
                for (size_t i = 0; i < filteredIndices.size(); ++i) {
                    const size_t rowIndex = filteredIndices[i];
                    if (rowIndex < allRowIds.size() &&
                        allRowIds[rowIndex] == filter->highlightSourceRow) {
                        highlightFilteredRow = static_cast<int64_t>(i);
                        break;
                    }
                }
            }
            if (highlightFilteredRow < 0) {
                for (size_t i = 0; i < filteredIndices.size(); ++i) {
                    if (filteredIndices[i] == static_cast<size_t>(filter->highlightSourceRow)) {
                        highlightFilteredRow = static_cast<int64_t>(i);
                        break;
                    }
                }
            }
            if (highlightFilteredRow < 0) {
                AppLog::Warn("Grid",
                             "highlightSourceRow=" + std::to_string(filter->highlightSourceRow) +
                                 " not in filtered set (filteredTotal=" + std::to_string(filteredTotal) + ")");
            }
        }

        sliceTable = m_catalog->GetSliceFiltered(tableId, resolvedOverlay, offset, count, *filter,
                                                 sourceRowIndices, filterEvalOverlay);
    } else {
        InvalidateGridFilterCache();
        std::vector<int64_t> rowIds;
        sliceTable = m_catalog->GetSlice(tableId, resolvedOverlay, offset, count, &rowIds);
        sourceRowIndices.reserve(rowIds.size());
        for (int64_t rowId : rowIds) {
            sourceRowIndices.push_back(static_cast<uint32_t>(rowId));
        }

        if (filter != nullptr && filter->highlightSourceRow >= 0) {
            const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*asset, resolvedOverlay);
            if (overlay) {
                const std::vector<int64_t> allRowIds =
                    m_catalog->Store().QueryRowIds(overlay->viewName, 0, 0);
                for (size_t i = 0; i < sourceRowIndices.size(); ++i) {
                    if (sourceRowIndices[i] == static_cast<uint32_t>(filter->highlightSourceRow)) {
                        highlightFilteredRow = static_cast<int64_t>(offset + i);
                        break;
                    }
                }
                if (highlightFilteredRow < 0) {
                    for (size_t rowIndex = 0; rowIndex < allRowIds.size(); ++rowIndex) {
                        if (allRowIds[rowIndex] == filter->highlightSourceRow) {
                            highlightFilteredRow = static_cast<int64_t>(rowIndex);
                            break;
                        }
                    }
                }
            }
            if (highlightFilteredRow < 0) {
                AppLog::Warn("Grid",
                             "highlightSourceRow=" + std::to_string(filter->highlightSourceRow) + " not found");
            }
        }
    }

    if (sliceTable.RowCount() == 0) {
        return;
    }

    ColumnSlice slice = sliceTable.CopySlice({0, sliceTable.RowCount()});

    ColumnarHeader header{};
    header.rowCount = slice.rowCount;
    header.columnCount = static_cast<uint32_t>(slice.descriptors.size());
    header.columns = slice.descriptors;

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    WriteColumnarBuffer(base, totalBytes, header, slice.blobPtrs);

    const uint64_t seq = ++m_sequence;
    const std::wstring filterGroupBy = useFilter ? Utf8ToWide(filter->groupByColumn) : L"";
    const std::wstring filterGroupValue = useFilter ? Utf8ToWide(filter->groupValue) : L"";
    const std::wstring filterSplitBy = useFilter ? Utf8ToWide(filter->splitByColumn) : L"";
    const std::wstring filterSplitValue = useFilter ? Utf8ToWide(filter->splitValue) : L"";
    const std::wstring filterRangeColumn = hasRangeFilter ? Utf8ToWide(filter->rangeColumn) : L"";
    const double filterRangeMin = hasRangeFilter ? filter->rangeMin : 0;
    const double filterRangeMax = hasRangeFilter ? filter->rangeMax : 0;
    const auto meta = BuildDatasetReadyJson(
        datasetId, L"grid", header.rowCount, seq, totalBytes, sliceOffset,
        static_cast<size_t>(header.rowCount), header.columns, L"", {}, L"", L"", {}, {}, false, false, L"", L"", L"",
        useFilter, filteredTotal, filterGroupBy, filterGroupValue, filterSplitBy, filterSplitValue,
        sourceRowIndices, filterRangeColumn, filterRangeMin, filterRangeMax, hasRangeFilter,
        highlightFilteredRow);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::EnsurePingPongBuffers() {
    const size_t capacity = 4 * 1024 * 1024;
    if (!m_pingPongAllocated) {
        auto makeBuffer = [&](PooledBuffer& target) {
            Microsoft::WRL::ComPtr<ICoreWebView2SharedBuffer> shared;
            if (FAILED(m_environment->CreateSharedBuffer(static_cast<UINT64>(capacity), &shared))) {
                throw std::runtime_error("CreateSharedBuffer for ping-pong failed");
            }
            target.shared = shared;
            target.capacity = capacity;
            target.inUse = true;
        };
        makeBuffer(m_pingBuffer);
        makeBuffer(m_pongBuffer);
        m_pingPongAllocated = true;
    }
}

void DataChannel::SendWriteBuffer(PooledBuffer& slot, const std::wstring& bufferId) {
    const std::wstring meta =
        L"{\"op\":\"readyToWrite\",\"bufferId\":\"" + bufferId +
        L"\",\"access\":\"read_write\",\"capacity\":" + std::to_wstring(slot.capacity) + L"}";
    m_webview->PostSharedBufferToScript(slot.shared.Get(), COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE,
                                        meta.c_str());
}

void DataChannel::PostWriteBuffers() {
    EnsurePingPongBuffers();
    SendWriteBuffer(m_pingBuffer, L"ping");
    SendWriteBuffer(m_pongBuffer, L"pong");
}

void DataChannel::OnWebMessage(const std::wstring& json) {
    const std::wstring op = ReadJsonOp(json);

    if (json.size() > 2 && op.empty() && json.front() == L'{') {
        const size_t previewLen = (std::min)(json.size(), static_cast<size_t>(120));
        AppLog::Warn("DataChannel", "WebMessage missing op, preview=" + ToUtf8(json.substr(0, previewLen)));
    }

    if (op == L"appLog") {
        const std::wstring level = ReadJsonString(json, L"level");
        const std::wstring context = ReadJsonString(json, L"context");
        const std::wstring message = ReadJsonString(json, L"message");
        const std::string category = context.empty() ? "UI" : ToUtf8(context);
        const std::string detail = ToUtf8(message);
        if (level == L"info") {
            AppLog::Info(category.c_str(), detail);
        } else if (level == L"warn") {
            AppLog::Warn(category.c_str(), detail);
        } else {
            AppLog::Error(category.c_str(), detail);
        }
        return;
    }

    if (!op.empty() && op != L"getSlice" && op != L"requestChart" && op != L"bufferFilled" &&
        op != L"consumed") {
        AppLog::Info("DataChannel", "WebMessage op=" + ToUtf8(op));
    }

    if (op == L"ready") {
        AppLog::Info("App", "UI bridge ready");
        PostProjectInfo();
        PostDatasetInfo(L"", L"");
        PostWriteBuffers();
        return;
    }

    if (json.find(L"\"op\":\"requestWriteBuffers\"") != std::wstring::npos) {
        PostWriteBuffers();
        return;
    }

    if (json.find(L"\"op\":\"getSlice\"") != std::wstring::npos) {
        size_t offset = 0;
        size_t count = kDefaultGridSliceRows;
        const std::wstring datasetId = ReadJsonString(json, L"datasetId");
        const std::wstring overlayId = ReadJsonString(json, L"overlayId");

        const auto readNum = [&](const wchar_t* key, size_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = static_cast<size_t>(_wtoi64(json.c_str() + pos + token.size()));
        };

        readNum(L"offset", offset);
        readNum(L"count", count);

        GridRowFilter filter{};
        const std::wstring filterGroupBy = ReadJsonString(json, L"filterGroupBy");
        const std::wstring filterGroupValue = ReadJsonString(json, L"filterGroupValue");
        if (!filterGroupBy.empty() && !filterGroupValue.empty()) {
            filter.groupByColumn = ToUtf8(filterGroupBy);
            filter.groupValue = ToUtf8(filterGroupValue);
            const std::wstring filterSplitBy = ReadJsonString(json, L"filterSplitBy");
            const std::wstring filterSplitValue = ReadJsonString(json, L"filterSplitValue");
            if (!filterSplitBy.empty() && !filterSplitValue.empty()) {
                filter.splitByColumn = ToUtf8(filterSplitBy);
                filter.splitValue = ToUtf8(filterSplitValue);
            }
        }

        const std::wstring filterRangeColumn = ReadJsonString(json, L"filterRangeColumn");
        double filterRangeMin = 0;
        double filterRangeMax = 0;
        if (!filterRangeColumn.empty() &&
            ReadJsonDouble(json, L"filterRangeMin", filterRangeMin) &&
            ReadJsonDouble(json, L"filterRangeMax", filterRangeMax)) {
            filter.hasRange = true;
            filter.rangeColumn = ToUtf8(filterRangeColumn);
            filter.rangeMin = filterRangeMin;
            filter.rangeMax = filterRangeMax;
        }

        int64_t highlightSourceRow = -1;
        if (ReadJsonInt64(json, L"highlightSourceRow", highlightSourceRow)) {
            filter.highlightSourceRow = highlightSourceRow;
        }

        const std::vector<uint32_t> filterSourceRows = ReadJsonUint32Array(json, L"filterSourceRows");
        if (!filterSourceRows.empty()) {
            filter.hasSourceRows = true;
            filter.sourceRows = filterSourceRows;
        }

        const bool hasFilter = (!filter.groupByColumn.empty() && !filter.groupValue.empty()) ||
                               filter.hasRange || filter.hasSourceRows;
        const std::wstring filterRangeOverlayId = ReadJsonString(json, L"filterRangeOverlayId");
        if (hasFilter || filter.highlightSourceRow >= 0) {
            PostGridSlice(datasetId, offset, count, &filter, overlayId, filterRangeOverlayId);
        } else {
            PostGridSlice(datasetId, offset, count, nullptr, overlayId);
        }
        return;
    }

    if (op == L"setActiveTable") {
        if (m_catalog) {
            const std::wstring tableId = ReadJsonString(json, L"tableId");
            const std::wstring overlayId = ReadJsonString(json, L"overlayId");
            AppLog::Info("DataChannel",
                         "setActiveTable table=" + ToUtf8(tableId) + " overlay=" + ToUtf8(overlayId));
            m_catalog->SetActiveTable(ToUtf8(tableId), ToUtf8(overlayId));
            PostProjectInfo();
            PublishDataset(tableId.empty() ? Utf8ToWide(m_catalog->DefaultTableId()) : tableId);
        }
        return;
    }

    if (op == L"setOverlay") {
        if (m_catalog) {
            const std::wstring tableId = ReadJsonString(json, L"tableId");
            const std::wstring overlayId = ReadJsonString(json, L"overlayId");
            const std::string resolvedTable = tableId.empty() ? m_catalog->ActiveTableId() : ToUtf8(tableId);
            m_catalog->SetOverlay(resolvedTable, ToUtf8(overlayId));
            PostProjectInfo();
            PublishDataset(Utf8ToWide(resolvedTable));
        }
        return;
    }

    if (op == L"updateOverlay") {
        if (!m_catalog) {
            return;
        }
        const std::wstring tableId = ReadJsonString(json, L"tableId");
        const std::wstring overlayId = ReadJsonString(json, L"overlayId");
        const std::wstring columnName = ReadJsonString(json, L"column");
        const std::wstring columnType = ReadJsonString(json, L"type");
        const std::wstring isDatetime = ReadJsonString(json, L"semantic");
        const std::string resolvedTable = tableId.empty() ? m_catalog->ActiveTableId() : ToUtf8(tableId);
        const std::string resolvedOverlay = overlayId.empty() ? m_catalog->ActiveOverlayId() : ToUtf8(overlayId);
        TableAsset* asset = m_catalog->FindTable(resolvedTable);
        if (!asset) {
            return;
        }
        SchemaOverlay* overlay = nullptr;
        for (auto& candidate : asset->overlays) {
            if (candidate.id == resolvedOverlay) {
                overlay = &candidate;
                break;
            }
        }
        if (!overlay) {
            return;
        }
        std::vector<OverlayColumnSpec> columns = overlay->columns;
        for (auto& col : columns) {
            if (col.logical != ToUtf8(columnName) && col.physical != ToUtf8(columnName)) {
                continue;
            }
            ApplyOverlayColumnEdit(col, ToUtf8(columnType), isDatetime == L"datetime");
            break;
        }
        if (m_catalog->UpdateOverlayColumns(resolvedTable, resolvedOverlay, columns)) {
            PublishDataset(Utf8ToWide(resolvedTable));
        }
        return;
    }

    if (op == L"updateOverlayBulk") {
        if (!m_catalog) {
            return;
        }
        const std::wstring tableId = ReadJsonString(json, L"tableId");
        const std::wstring overlayId = ReadJsonString(json, L"overlayId");
        const std::vector<std::string> columnNames = ReadJsonStringArray(json, L"columns");
        const std::vector<std::string> columnTypes = ReadJsonStringArray(json, L"types");
        const std::vector<std::string> semantics = ReadJsonStringArray(json, L"semantics");
        if (columnNames.empty()) {
            return;
        }
        const std::string resolvedTable = tableId.empty() ? m_catalog->ActiveTableId() : ToUtf8(tableId);
        const std::string resolvedOverlay = overlayId.empty() ? m_catalog->ActiveOverlayId() : ToUtf8(overlayId);
        TableAsset* asset = m_catalog->FindTable(resolvedTable);
        if (!asset) {
            return;
        }
        SchemaOverlay* overlay = nullptr;
        for (auto& candidate : asset->overlays) {
            if (candidate.id == resolvedOverlay) {
                overlay = &candidate;
                break;
            }
        }
        if (!overlay) {
            return;
        }
        std::vector<OverlayColumnSpec> columns = overlay->columns;
        for (size_t i = 0; i < columnNames.size(); ++i) {
            const std::string& name = columnNames[i];
            const std::string type = i < columnTypes.size() ? columnTypes[i] : std::string{};
            const bool isDatetime = i < semantics.size() && semantics[i] == "datetime";
            for (auto& col : columns) {
                if (col.logical != name && col.physical != name) {
                    continue;
                }
                ApplyOverlayColumnEdit(col, type, isDatetime);
                break;
            }
        }
        if (m_catalog->UpdateOverlayColumns(resolvedTable, resolvedOverlay, columns)) {
            PublishDataset(Utf8ToWide(resolvedTable));
            AppLog::Info("DataChannel", "updateOverlayBulk ok table=" + resolvedTable + " overlay=" +
                                             resolvedOverlay + " columns=" + std::to_string(columnNames.size()));
        }
        return;
    }

    if (json.find(L"\"op\":\"materializeSummary\"") != std::wstring::npos) {
        if (!m_catalog) {
            return;
        }
        const ChartRequest chart = ParseChartRequest(json);
        const std::string tableId = ResolveTableId(ReadJsonString(json, L"datasetId"));
        const std::string overlayId =
            chart.overlayId.empty() ? ResolveOverlayId(L"", tableId, "chart") : chart.overlayId;
        const TableAsset* asset = m_catalog->FindTable(tableId);
        if (!asset) {
            return;
        }
        const SchemaOverlay* overlay = m_catalog->ResolveOverlay(*asset, overlayId);
        if (!overlay || chart.groupBy.empty() || chart.valueColumns.empty()) {
            return;
        }
        std::ostringstream sql;
        sql << "SELECT " << EscapeSqlIdentifier(chart.groupBy);
        for (const std::string& valueCol : chart.valueColumns) {
            const std::string func = chart.aggFuncs.empty() ? "SUM" : chart.aggFuncs[0];
            std::string upper = func;
            for (char& c : upper) {
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            }
            sql << ", " << upper << "(" << EscapeSqlIdentifier(valueCol) << ") AS "
                << EscapeSqlIdentifier(valueCol);
        }
        sql << " FROM " << EscapeSqlIdentifier(overlay->viewName) << " GROUP BY "
            << EscapeSqlIdentifier(chart.groupBy);
        try {
            TableAsset& result = m_catalog->MaterializeResult(sql.str(), tableId, chart.groupBy + " summary");
            PublishDataset(Utf8ToWide(result.id));
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"materialized\",\"tableId\":\"" + EscapeJson(Utf8ToWide(result.id)) +
                              L"\"}");
            }
        } catch (...) {
            if (m_postMessage) {
            PostChartError("Materialize", "Materialize failed");
            }
        }
        return;
    }

    if (op == L"proposeJoinKeys") {
        if (!m_catalog || !m_postMessage) {
            AppLog::Warn("DataChannel", "proposeJoinKeys ignored — catalog or postMessage unavailable");
            return;
        }
        const std::wstring resultTableId = ReadJsonString(json, L"resultTableId");
        const std::wstring sourceTableId = ReadJsonString(json, L"sourceTableId");
        const std::string resultId = resultTableId.empty() ? m_catalog->ActiveTableId() : ToUtf8(resultTableId);
        const std::string sourceId = ToUtf8(sourceTableId);
        if (resultId.empty() || sourceId.empty()) {
            PostChartError("proposeJoinKeys", "resultTableId and sourceTableId required");
            return;
        }
        try {
            const JoinKeyProposals proposals = m_catalog->ProposeJoinKeys(resultId, sourceId);
            m_postMessage(BuildJoinKeysProposedJson(resultId, sourceId, proposals));
        } catch (...) {
            PostChartError("proposeJoinKeys", "proposeJoinKeys failed");
        }
        return;
    }

    if (op == L"linkToSource") {
        if (!m_catalog) {
            AppLog::Error("DataChannel", "linkToSource ignored — catalog unavailable");
            return;
        }
        const std::wstring resultTableId = ReadJsonString(json, L"resultTableId");
        const std::wstring sourceTableId = ReadJsonString(json, L"sourceTableId");
        const std::wstring toOverlayId = ReadJsonString(json, L"toOverlayId");
        const std::string resultId = resultTableId.empty() ? m_catalog->ActiveTableId() : ToUtf8(resultTableId);
        const std::string sourceId = ToUtf8(sourceTableId);
        if (resultId.empty() || sourceId.empty()) {
            PostChartError("linkToSource", "resultTableId and sourceTableId required");
            return;
        }
        try {
            const JoinSpec spec = ParseJoinSpecFromWeb(json);
            AppLog::Info("DataChannel",
                         "linkToSource result=" + resultId + " source=" + sourceId + " strategy=" +
                             DataCatalog::JoinStrategyToString(spec.strategy));
            const std::string relId =
                m_catalog->LinkResultToSource(resultId, sourceId, spec, ToUtf8(toOverlayId));
            TableAsset* joined = m_catalog->FindJoinedTableForRelationship(relId);
            if (joined) {
                m_catalog->SetActiveTable(joined->id, "ov_default");
            }
            PostProjectInfo();
            PublishDataset(joined ? Utf8ToWide(joined->id) : Utf8ToWide(resultId));
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"relationshipLinked\",\"relationshipId\":\"" + EscapeJson(Utf8ToWide(relId)) +
                              L"\",\"resultTableId\":\"" + EscapeJson(Utf8ToWide(resultId)) + L"\",\"sourceTableId\":\"" +
                              EscapeJson(Utf8ToWide(sourceId)) + L"\",\"joinedTableId\":\"" +
                              EscapeJson(joined ? Utf8ToWide(joined->id) : std::wstring{}) + L"\"}");
            }
            AppLog::Info("DataChannel",
                         "linkToSource ok relationship=" + relId +
                             (joined ? " joinedTable=" + joined->id : " joinedTable=<none>"));
        } catch (const std::exception& ex) {
            PostChartError("linkToSource", ex.what());
        } catch (...) {
            PostChartError("linkToSource", "linkToSource failed");
        }
        return;
    }

    if (op == L"updateRelationship") {
        if (!m_catalog) {
            return;
        }
        const std::wstring relationshipId = ReadJsonString(json, L"relationshipId");
        if (relationshipId.empty()) {
            return;
        }
        try {
            const JoinSpec spec = ParseJoinSpecFromWeb(json);
            if (m_catalog->UpdateRelationshipJoin(ToUtf8(relationshipId), spec)) {
                PostProjectInfo();
                if (m_postMessage) {
                    m_postMessage(L"{\"op\":\"relationshipUpdated\",\"relationshipId\":\"" +
                                  EscapeJson(relationshipId) + L"\"}");
                }
            }
        } catch (...) {
            if (m_postMessage) {
                PostChartError("updateRelationship", "updateRelationship failed");
            }
        }
        return;
    }

    if (op == L"unlinkRelationship") {
        if (!m_catalog) {
            return;
        }
        const std::wstring relationshipId = ReadJsonString(json, L"relationshipId");
        if (relationshipId.empty()) {
            return;
        }
        if (m_catalog->UnlinkResultFromSource(ToUtf8(relationshipId))) {
            // Unlinking can drop the joined view that was active; republish whatever is active now.
            PublishDataset(L"");
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"relationshipUnlinked\",\"relationshipId\":\"" + EscapeJson(relationshipId) +
                              L"\"}");
            }
        }
        return;
    }

    if (op == L"openJoinView") {
        if (!m_catalog) {
            return;
        }
        const std::wstring relationshipId = ReadJsonString(json, L"relationshipId");
        if (relationshipId.empty()) {
            PostChartError("openJoinView", "openJoinView requires relationshipId");
            return;
        }
        try {
            TableAsset& joined = m_catalog->EnsureJoinedTable(ToUtf8(relationshipId));
            m_catalog->SetActiveTable(joined.id, "ov_default");
            PublishDataset(Utf8ToWide(joined.id));
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"joinViewOpened\",\"tableId\":\"" + EscapeJson(Utf8ToWide(joined.id)) +
                              L"\",\"relationshipId\":\"" + EscapeJson(relationshipId) + L"\"}");
            }
        } catch (const std::exception& ex) {
            PostChartError("openJoinView", ex.what());
        } catch (...) {
            PostChartError("openJoinView", "openJoinView failed");
        }
        return;
    }

    if (json.find(L"\"op\":\"querySourceForResult\"") != std::wstring::npos) {
        if (!m_catalog) {
            return;
        }
        const std::wstring relationshipId = ReadJsonString(json, L"relationshipId");
        int64_t rowId = 0;
        size_t offset = 0;
        size_t count = kDefaultGridSliceRows;
        const auto readNum = [&](const wchar_t* key, size_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = static_cast<size_t>(_wtoi64(json.c_str() + pos + token.size()));
        };
        const auto readI64 = [&](const wchar_t* key, int64_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = _wtoi64(json.c_str() + pos + token.size());
        };
        readI64(L"rowId", rowId);
        readNum(L"offset", offset);
        readNum(L"count", count);
        try {
            const Relationship* relationship = nullptr;
            for (const auto& rel : m_catalog->Relationships()) {
                if (rel.id == ToUtf8(relationshipId)) {
                    relationship = &rel;
                    break;
                }
            }
            if (!relationship) {
                throw std::runtime_error("Relationship not found");
            }
            ColumnTable sourceRows =
                m_catalog->QuerySourceRowsForResultRow(ToUtf8(relationshipId), rowId, offset, count);
            if (sourceRows.RowCount() == 0) {
                if (m_postMessage) {
                    PostChartError("querySourceForResult", "No matching source rows");
                }
                return;
            }
            const ColumnSlice slice = sourceRows.CopySlice({0, sourceRows.RowCount()});
            ColumnarHeader header{};
            header.rowCount = slice.rowCount;
            header.columnCount = static_cast<uint32_t>(slice.descriptors.size());
            header.columns = slice.descriptors;
            const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
            PooledBuffer* slot = nullptr;
            auto shared = AcquireBuffer(totalBytes, &slot);
            BYTE* base = nullptr;
            if (FAILED(shared->get_Buffer(&base))) {
                ReleaseBuffer(slot);
                throw std::runtime_error("get_Buffer failed");
            }
            WriteColumnarBuffer(base, totalBytes, header, slice.blobPtrs);
            const uint64_t seq = ++m_sequence;
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"sourceDrillMeta\",\"sourceTableId\":\"" +
                              EscapeJson(Utf8ToWide(relationship->toTableId)) + L"\",\"resultRowId\":" +
                              std::to_wstring(rowId) + L",\"relationshipId\":\"" + EscapeJson(relationshipId) +
                              L"\",\"rowCount\":" + std::to_wstring(header.rowCount) + L"}");
            }
            const auto meta = BuildDatasetReadyJson(L"sourceDrill", L"grid", header.rowCount, seq, totalBytes, offset,
                                                    static_cast<size_t>(header.rowCount), header.columns);
            PostColumnarBuffer(slot, totalBytes, meta);
        } catch (const std::exception& ex) {
            PostChartError("querySourceForResult", ex.what());
        } catch (...) {
            PostChartError("querySourceForResult", "Source drill query failed");
        }
        return;
    }

    if (json.find(L"\"op\":\"queryRelated\"") != std::wstring::npos) {
        if (!m_catalog) {
            return;
        }
        const std::wstring relationshipId = ReadJsonString(json, L"relationshipId");
        int64_t rowId = 0;
        size_t offset = 0;
        size_t count = kDefaultGridSliceRows;
        const auto readNum = [&](const wchar_t* key, size_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = static_cast<size_t>(_wtoi64(json.c_str() + pos + token.size()));
        };
        const auto readI64 = [&](const wchar_t* key, int64_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = _wtoi64(json.c_str() + pos + token.size());
        };
        readI64(L"rowId", rowId);
        readNum(L"offset", offset);
        readNum(L"count", count);
        try {
            ColumnTable related =
                m_catalog->QueryRelatedRows(ToUtf8(relationshipId), rowId, offset, count);
            if (related.RowCount() == 0) {
                return;
            }
            const ColumnSlice slice = related.CopySlice({0, related.RowCount()});
            ColumnarHeader header{};
            header.rowCount = slice.rowCount;
            header.columnCount = static_cast<uint32_t>(slice.descriptors.size());
            header.columns = slice.descriptors;
            const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
            PooledBuffer* slot = nullptr;
            auto shared = AcquireBuffer(totalBytes, &slot);
            BYTE* base = nullptr;
            if (FAILED(shared->get_Buffer(&base))) {
                ReleaseBuffer(slot);
                throw std::runtime_error("get_Buffer failed");
            }
            WriteColumnarBuffer(base, totalBytes, header, slice.blobPtrs);
            const uint64_t seq = ++m_sequence;
            const auto meta = BuildDatasetReadyJson(L"related", L"grid", header.rowCount, seq, totalBytes, offset,
                                                    static_cast<size_t>(header.rowCount), header.columns);
            PostColumnarBuffer(slot, totalBytes, meta);
        } catch (...) {
            if (m_postMessage) {
                PostChartError("queryRelated", "Related query failed");
            }
        }
        return;
    }

    if (json.find(L"\"op\":\"requestChart\"") != std::wstring::npos) {
        size_t offset = 0;
        size_t count = kDefaultGridSliceRows;
        const std::wstring datasetId = ReadJsonString(json, L"datasetId");

        const auto readNum = [&](const wchar_t* key, size_t& out) {
            const std::wstring token = std::wstring(L"\"") + key + L"\":";
            const size_t pos = json.find(token);
            if (pos == std::wstring::npos) {
                return;
            }
            out = static_cast<size_t>(_wtoi64(json.c_str() + pos + token.size()));
        };

        readNum(L"offset", offset);
        readNum(L"count", count);
        const ChartRequest chart = ParseChartRequest(json);
        const std::wstring resolvedId =
            datasetId.empty() ? Utf8ToWide(m_catalog ? m_catalog->DefaultTableId() : std::string{}) : datasetId;
        if (chart.mode == "summary") {
            PostSummaryChart(resolvedId, chart);
        } else if (chart.mode == "components") {
            PostComponentsChart(resolvedId, offset, count, chart);
        } else {
            PostChartDataset(resolvedId, offset, count, chart);
        }
        return;
    }

    if (json.find(L"\"op\":\"bufferFilled\"") != std::wstring::npos) {
        std::wstring bufferId = L"ping";
        if (json.find(L"\"bufferId\":\"pong\"") != std::wstring::npos) {
            bufferId = L"pong";
        }

        PooledBuffer* slot = bufferId == L"pong" ? &m_pongBuffer : &m_pingBuffer;
        BYTE* base = nullptr;
        if (slot->shared && SUCCEEDED(slot->shared->get_Buffer(&base))) {
            const double first = *reinterpret_cast<double*>(base);
            const double second = *reinterpret_cast<double*>(base + sizeof(double));
            std::wstringstream ack;
            ack << L"{\"op\":\"ack\",\"bufferId\":\"" << bufferId << L"\",\"sample\":[" << first << L"," << second
                << L"]}";
            if (m_postMessage) {
                m_postMessage(ack.str());
            }
        }

        if (m_postMessage) {
            m_postMessage(L"{\"op\":\"readyToRead\",\"bufferId\":\"" + bufferId + L"\"}");
        }
        return;
    }

    if (json.find(L"\"op\":\"consumed\"") != std::wstring::npos) {
        std::lock_guard lock(m_mutex);
        for (auto& slot : m_pool) {
            if (slot.inUse && slot.shared) {
                slot.shared->Close();
                slot.shared.Reset();
                slot.capacity = 0;
                slot.inUse = false;
                break;
            }
        }
        return;
    }

    if (!op.empty() && op != L"getSlice" && op != L"requestChart" && op != L"bufferFilled" && op != L"consumed" &&
        op != L"ready" && op != L"requestWriteBuffers" && op != L"setActiveTable" && op != L"setOverlay" &&
        op != L"updateOverlay" && op != L"updateOverlayBulk" && op != L"materializeSummary" && op != L"querySourceForResult" &&
        op != L"queryRelated") {
        AppLog::Warn("DataChannel", "Unhandled WebMessage op=" + ToUtf8(op));
    }
}
