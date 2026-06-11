#include "DataChannel.h"

#include "Aggregate.h"
#include "ColumnarFormat.h"
#include "Downsample.h"

#include <windows.h>

#include <algorithm>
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
    const std::wstring token = std::wstring(L"\"") + key + L"\":\"";
    const size_t pos = json.find(token);
    if (pos == std::wstring::npos) {
        return {};
    }
    size_t i = pos + token.size();
    std::wstring out;
    while (i < json.size()) {
        const wchar_t c = json[i];
        if (c == L'\\' && i + 1 < json.size()) {
            const wchar_t next = json[i + 1];
            if (next == L'\\' || next == L'"') {
                out += next;
                i += 2;
                continue;
            }
        }
        if (c == L'"') {
            break;
        }
        out += c;
        ++i;
    }
    return out;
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
                             Microsoft::WRL::ComPtr<ICoreWebView2> webview, DatasetStore* dataset) {
    m_dataset = dataset;
    if (FAILED(environment.As(&m_environment))) {
        throw std::runtime_error("ICoreWebView2Environment12 not available");
    }
    if (FAILED(webview.As(&m_webview))) {
        throw std::runtime_error("ICoreWebView2_17 not available");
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

std::wstring DataChannel::BuildDatasetInfoJson(const std::wstring& datasetId) const {
    const ColumnTable& table = m_dataset->Table();
    std::wstringstream ss;
    ss << L"{\"op\":\"datasetInfo\",\"datasetId\":\"" << EscapeJson(datasetId) << L"\""
       << L",\"rowCount\":" << table.RowCount() << L",\"columns\":[";

    for (size_t i = 0; i < table.ColumnCount(); ++i) {
        if (i > 0) {
            ss << L",";
        }
        const auto& meta = table.ColumnMetaAt(i);
        ss << L"{\"name\":\"" << EscapeJson(Utf8ToWide(meta.name)) << L"\""
           << L",\"type\":\"" << ColumnTypeToString(meta.type) << L"\"";
        if (meta.isDatetime) {
            ss << L",\"semantic\":\"datetime\"";
        }
        ss << L"}";
    }
    ss << L"]}";
    return ss.str();
}

void DataChannel::PostDatasetInfo(const std::wstring& datasetId) {
    if (m_postMessage) {
        m_postMessage(BuildDatasetInfoJson(datasetId));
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
               m_cachedGridFilter.splitValue == filter.splitValue;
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
    PostDatasetInfo(datasetId);
    PostGridSlice(datasetId, 0, kDefaultGridSliceRows);
}

void DataChannel::LoadDemoDataset(size_t rowCount) {
    if (!m_dataset) {
        return;
    }
    m_dataset->GenerateDemo(rowCount);
    PublishDataset(DatasetStore::kDefaultId);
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
                                                const std::vector<uint32_t>& sourceRowIndices) {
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
        ss << L"}";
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
    const ColumnTable& table = m_dataset->Table();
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

    std::vector<uint32_t> chartPointRows = ds.rowIndices;
    for (uint32_t& rowIndex : chartPointRows) {
        rowIndex += static_cast<uint32_t>(sliceOffset);
    }

    const std::wstring chartType = chart.hasConfig && !chart.chartType.empty() ? Utf8ToWide(chart.chartType)
                                                                               : L"line";
    const uint64_t seq = ++m_sequence;
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, sliceOffset,
                                            sliceCount, header.columns, xName, yNames, xSemantic, chartType,
                                            chartPointRows, pointCategories);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostComponentsChart(const std::wstring& datasetId, size_t offset, size_t count,
                                      const ChartRequest& chart) {
    const ColumnTable& table = m_dataset->Table();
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

    std::vector<uint32_t> chartPointRows = ds.rowIndices;
    for (uint32_t& rowIndex : chartPointRows) {
        rowIndex += static_cast<uint32_t>(sliceOffset);
    }

    const std::wstring chartType = chart.hasConfig && !chart.chartType.empty() ? Utf8ToWide(chart.chartType)
                                                                               : L"componentsFaceted";
    const uint64_t seq = ++m_sequence;
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, sliceOffset,
                                            sliceCount, header.columns, xName, yNames, xSemantic, chartType,
                                            chartPointRows, {}, false, L"", L"", L"");
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostSummaryChart(const std::wstring& datasetId, const ChartRequest& chart) {
    const auto postError = [this](const std::string& detail) {
        if (m_postMessage) {
            m_postMessage(L"{\"op\":\"chartError\",\"detail\":\"" + EscapeJson(Utf8ToWide(detail)) +
                          L"\"}");
        }
    };

    const ColumnTable& table = m_dataset->Table();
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
                                            chartType, {}, pointCategories, true, Utf8ToWide(aggLabelUtf8),
                                            Utf8ToWide(chart.groupBy), splitByWide);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostGridSlice(const std::wstring& datasetId, size_t offset, size_t count,
                                const GridRowFilter* filter) {
    const ColumnTable& table = m_dataset->Table();
    if (table.RowCount() == 0) {
        return;
    }

    if (count == 0) {
        count = kDefaultGridSliceRows;
    }

    const bool useFilter = filter != nullptr && !filter->groupByColumn.empty() && !filter->groupValue.empty();

    ColumnSlice slice{};
    size_t sliceOffset = offset;
    size_t sliceCount = 0;
    size_t filteredTotal = table.RowCount();
    std::vector<uint32_t> sourceRowIndices;

    if (useFilter) {
        const std::vector<size_t>& indices = EnsureFilteredRowIndices(table, *filter);
        filteredTotal = indices.size();
        if (filteredTotal == 0) {
            if (m_postMessage) {
                m_postMessage(L"{\"op\":\"chartError\",\"detail\":\"No rows match the selected filter\"}");
            }
            return;
        }
        sliceCount = (std::min)(count, filteredTotal - (std::min)(offset, filteredTotal));
        slice = table.CopySliceByIndices(indices, offset, sliceCount);
        sourceRowIndices.reserve(sliceCount);
        for (size_t i = 0; i < sliceCount; ++i) {
            sourceRowIndices.push_back(static_cast<uint32_t>(indices[offset + i]));
        }
    } else {
        InvalidateGridFilterCache();
        sliceCount = (std::min)(count, table.RowCount() - (std::min)(offset, table.RowCount()));
        slice = table.CopySlice({offset, sliceCount});
    }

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
    const auto meta = BuildDatasetReadyJson(
        datasetId, L"grid", header.rowCount, seq, totalBytes, sliceOffset,
        static_cast<size_t>(header.rowCount), header.columns, L"", {}, L"", L"", {}, {}, false, L"", L"", L"",
        useFilter, filteredTotal, filterGroupBy, filterGroupValue, filterSplitBy, filterSplitValue,
        sourceRowIndices);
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
    if (json.find(L"\"op\":\"ready\"") != std::wstring::npos) {
        PostDatasetInfo(DatasetStore::kDefaultId);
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
        std::wstring datasetId = DatasetStore::kDefaultId;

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
            PostGridSlice(datasetId, offset, count, &filter);
        } else {
            PostGridSlice(datasetId, offset, count);
        }
        return;
    }

    if (json.find(L"\"op\":\"requestChart\"") != std::wstring::npos) {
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

        readNum(L"offset", offset);
        readNum(L"count", count);
        const ChartRequest chart = ParseChartRequest(json);
        if (chart.mode == "summary") {
            PostSummaryChart(DatasetStore::kDefaultId, chart);
        } else if (chart.mode == "components") {
            PostComponentsChart(DatasetStore::kDefaultId, offset, count, chart);
        } else {
            PostChartDataset(DatasetStore::kDefaultId, offset, count, chart);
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
}
