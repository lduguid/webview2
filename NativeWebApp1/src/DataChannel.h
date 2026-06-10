#pragma once

#include "ColumnarFormat.h"
#include "DatasetStore.h"

#include <WebView2.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class DataChannel {
public:
    static constexpr size_t kMaxSliceBytes = 32 * 1024 * 1024;
    static constexpr size_t kDefaultGridSliceRows = 5000;
    static constexpr size_t kChartTargetPoints = 1200;

    using PostMessageFn = std::function<void(const std::wstring& json)>;

    void SetPostMessage(PostMessageFn fn) { m_postMessage = std::move(fn); }

    void Initialize(Microsoft::WRL::ComPtr<ICoreWebView2Environment> environment,
                    Microsoft::WRL::ComPtr<ICoreWebView2> webview, DatasetStore* dataset);

    void PostChartDataset(const std::wstring& datasetId, size_t offset = 0, size_t count = 0);
    void PostGridSlice(const std::wstring& datasetId, size_t offset, size_t count);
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
                                       const std::vector<ColumnDescriptor>& columns);

    DatasetStore* m_dataset = nullptr;
    PostMessageFn m_postMessage;
    Microsoft::WRL::ComPtr<ICoreWebView2Environment12> m_environment;
    Microsoft::WRL::ComPtr<ICoreWebView2_17> m_webview;

    std::mutex m_mutex;
    std::vector<PooledBuffer> m_pool;
    uint64_t m_sequence = 0;

    PooledBuffer m_pingBuffer;
    PooledBuffer m_pongBuffer;
    bool m_pingPongAllocated = false;
};
