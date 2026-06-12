#pragma once

#include "ColumnarFormat.h"
#include "DataCatalog.h"
#include "Aggregate.h"

#include <WebView2.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct ChartRequest {
    std::string mode = "raw"; // "raw", "summary", or "components"
    std::string categoryColumn;
    std::vector<std::string> valueColumns;
    std::string chartType = "line";
    bool hasConfig = false;

    // Summary mode only.
    std::string groupBy;
    std::string splitBy;                // optional second category
    std::vector<std::string> aggFuncs;  // parallel to valueColumns ("sum"/"avg"/...)

    std::string overlayId;

    // Components mode (time-series decomposition / trend panels).
    std::string indexColumn;     // empty = row index on X
    bool transposeHeaders = true; // wide layout: column headers become series names
};

class DataChannel {
public:
    static constexpr size_t kMaxSliceBytes = 32 * 1024 * 1024;
    static constexpr size_t kDefaultGridSliceRows = 5000;
    static constexpr size_t kChartTargetPoints = 1200;

    using PostMessageFn = std::function<void(const std::wstring& json)>;

    void SetPostMessage(PostMessageFn fn) { m_postMessage = std::move(fn); }

    void Initialize(Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment,
                    Microsoft::WRL::ComPtr<ICoreWebView2> webview, DataCatalog* catalog);

    void PostProjectInfo();
    void PostDatasetInfo(const std::wstring& datasetId, const std::wstring& overlayId = L"");
    void PublishDataset(const std::wstring& datasetId);
    void LoadDemoDataset(size_t rowCount = 100000);
    void PostChartDataset(const std::wstring& datasetId, size_t offset = 0, size_t count = 0,
                          const ChartRequest& chart = ChartRequest{});
    void PostSummaryChart(const std::wstring& datasetId, const ChartRequest& chart);
    void PostComponentsChart(const std::wstring& datasetId, size_t offset, size_t count,
                             const ChartRequest& chart);
    void PostGridSlice(const std::wstring& datasetId, size_t offset, size_t count,
                       const GridRowFilter* filter = nullptr, const std::wstring& overlayId = L"",
                       const std::wstring& filterRangeOverlayId = L"");
    void PostWriteBuffers();

    void OnWebMessage(const std::wstring& json);

private:
    struct PooledBuffer {
        Microsoft::WRL::ComPtr<ICoreWebView2SharedBuffer> shared;
        size_t capacity = 0;
        bool inUse = false;
    };

    Microsoft::WRL::ComPtr<ICoreWebView2SharedBuffer> AcquireBuffer(size_t minBytes, PooledBuffer** outSlot);
    void ReleaseBuffer(PooledBuffer* slot);

    void PostColumnarBuffer(PooledBuffer* slot, size_t byteLength, const std::wstring& metadataJson);
    void EnsurePingPongBuffers();
    void SendWriteBuffer(PooledBuffer& slot, const std::wstring& bufferId);

    std::wstring BuildDatasetReadyJson(const std::wstring& datasetId, const std::wstring& purpose,
                                       uint64_t rowCount, uint64_t sequence, size_t byteLength,
                                       size_t sliceOffset, size_t sliceCount,
                                       const std::vector<ColumnDescriptor>& columns,
                                       const std::wstring& chartXColumn = L"",
                                       const std::vector<std::wstring>& chartYColumns = {},
                                       const std::wstring& chartXSemantic = L"",
                                       const std::wstring& chartType = L"line",
                                       const std::vector<uint32_t>& chartPointRows = {},
                                       const std::vector<std::wstring>& pointCategories = {},
                                       bool chartXIsRowIndex = false,
                                       bool summary = false,
                                       const std::wstring& aggLabel = L"",
                                       const std::wstring& chartGroupByColumn = L"",
                                       const std::wstring& chartSplitByColumn = L"",
                                       bool gridFilterActive = false,
                                       size_t filteredTotal = 0,
                                       const std::wstring& filterGroupBy = L"",
                                       const std::wstring& filterGroupValue = L"",
                                       const std::wstring& filterSplitBy = L"",
                                       const std::wstring& filterSplitValue = L"",
                                       const std::vector<uint32_t>& sourceRowIndices = {},
                                       const std::wstring& filterRangeColumn = L"",
                                       double filterRangeMin = 0,
                                       double filterRangeMax = 0,
                                       bool filterHasRange = false,
                                       int64_t highlightFilteredRow = -1);

    std::wstring BuildDatasetInfoJson(const std::wstring& datasetId, const std::wstring& overlayId) const;

    std::string ResolveTableId(const std::wstring& datasetId) const;
    std::string ResolveOverlayId(const std::wstring& overlayId, const std::string& tableId,
                                   const std::string& contextHint = {}) const;
    std::string ResolveGridOverlayId(const std::wstring& overlayId, const std::string& tableId) const;
    ColumnTable LoadTable(const std::string& tableId, const std::string& overlayId,
                          const std::string& contextHint = {}) const;

    void PostChartError(const char* context, const std::string& detail);

    DataCatalog* m_catalog = nullptr;
    PostMessageFn m_postMessage;
    Microsoft::WRL::ComPtr<ICoreWebView2Environment12> m_environment;
    Microsoft::WRL::ComPtr<ICoreWebView2_17> m_webview;

    std::mutex m_mutex;
    std::vector<PooledBuffer> m_pool;
    uint64_t m_sequence = 0;

    PooledBuffer m_pingBuffer;
    PooledBuffer m_pongBuffer;
    bool m_pingPongAllocated = false;

    GridRowFilter m_cachedGridFilter{};
    std::vector<size_t> m_filteredRowIndices;
    bool m_gridFilterActive = false;

    void InvalidateGridFilterCache();
    const std::vector<size_t>& EnsureFilteredRowIndices(const ColumnTable& table, const GridRowFilter& filter);
};
