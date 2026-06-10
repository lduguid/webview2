#include "DataChannel.h"

#include "ColumnarFormat.h"
#include "Downsample.h"

#include <windows.h>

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

std::wstring ColumnTypeToString(ColumnType type) {
    switch (type) {
    case ColumnType::F64: return L"f64";
    case ColumnType::I32: return L"i32";
    case ColumnType::Utf8: return L"utf8";
    default: return L"unknown";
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

std::wstring DataChannel::BuildDatasetReadyJson(const std::wstring& datasetId, const std::wstring& purpose,
                                                uint64_t rowCount, uint64_t sequence, size_t byteLength,
                                                size_t sliceOffset, size_t sliceCount,
                                                const std::vector<ColumnDescriptor>& columns) {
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
        ss << L"{\"name\":\"" << EscapeJson(std::wstring(columns[i].name.begin(), columns[i].name.end()))
           << L"\",\"type\":\"" << ColumnTypeToString(columns[i].type) << L"\",\"offset\":" << columns[i].byteOffset
           << L",\"length\":" << columns[i].byteLength << L"}";
    }
    ss << L"]}";
    return ss.str();
}

void DataChannel::PostColumnarBuffer(PooledBuffer* slot, size_t /*byteLength*/, const std::wstring& metadataJson) {
    COREWEBVIEW2_SHARED_BUFFER_ACCESS access = COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY;
    if (FAILED(m_webview->PostSharedBufferToScript(slot->shared.Get(), access, metadataJson.c_str()))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("PostSharedBufferToScript failed");
    }
}

void DataChannel::PostChartDataset(const std::wstring& datasetId, size_t offset, size_t count) {
    DownsampleResult ds{};
    size_t sliceOffset = offset;
    size_t sliceCount = count;

    if (count == 0) {
        ds = DownsampleMinMax(m_dataset->Timestamps().data(), m_dataset->Values().data(), m_dataset->RowCount(),
                              kChartTargetPoints);
        sliceOffset = 0;
        sliceCount = m_dataset->RowCount();
    } else {
        count = (std::min)(count, m_dataset->RowCount() - (std::min)(offset, m_dataset->RowCount()));
        std::vector<double> timestamps;
        std::vector<double> values;
        std::vector<int32_t> categories;
        m_dataset->CopySlice({offset, count}, timestamps, values, categories);
        ds = DownsampleMinMax(timestamps.data(), values.data(), timestamps.size(), kChartTargetPoints);
        sliceCount = timestamps.size();
    }

    ColumnarHeader header{};
    header.rowCount = ds.timestamps.size();
    header.columnCount = 2;
    header.columns = {
        {"timestamp", ColumnType::F64, 0, ds.timestamps.size() * sizeof(double)},
        {"value", ColumnType::F64, ds.timestamps.size() * sizeof(double), ds.values.size() * sizeof(double)},
    };

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    const std::vector<const void*> blobs = {ds.timestamps.data(), ds.values.data()};
    WriteColumnarBuffer(base, totalBytes, header, blobs);

    const uint64_t seq = ++m_sequence;
    const auto meta = BuildDatasetReadyJson(datasetId, L"chart", header.rowCount, seq, totalBytes, sliceOffset,
                                            sliceCount, header.columns);
    PostColumnarBuffer(slot, totalBytes, meta);
}

void DataChannel::PostGridSlice(const std::wstring& datasetId, size_t offset, size_t count) {
    if (count == 0) {
        count = kDefaultGridSliceRows;
    }
    count = (std::min)(count, m_dataset->RowCount() - (std::min)(offset, m_dataset->RowCount()));

    std::vector<double> timestamps;
    std::vector<double> values;
    std::vector<int32_t> categories;
    m_dataset->CopySlice({offset, count}, timestamps, values, categories);

    ColumnarHeader header{};
    header.rowCount = timestamps.size();
    header.columnCount = 3;
    const size_t tsBytes = timestamps.size() * sizeof(double);
    const size_t valBytes = values.size() * sizeof(double);
    const size_t catBytes = categories.size() * sizeof(int32_t);
    header.columns = {
        {"timestamp", ColumnType::F64, 0, tsBytes},
        {"value", ColumnType::F64, tsBytes, valBytes},
        {"category", ColumnType::I32, tsBytes + valBytes, catBytes},
    };

    const size_t totalBytes = ComputeTotalByteLength(header, header.columns);
    PooledBuffer* slot = nullptr;
    auto shared = AcquireBuffer(totalBytes, &slot);

    BYTE* base = nullptr;
    if (FAILED(shared->get_Buffer(&base))) {
        ReleaseBuffer(slot);
        throw std::runtime_error("get_Buffer failed");
    }

    const std::vector<const void*> blobs = {timestamps.data(), values.data(), categories.data()};
    WriteColumnarBuffer(base, totalBytes, header, blobs);

    const uint64_t seq = ++m_sequence;
    const auto meta = BuildDatasetReadyJson(datasetId, L"grid", header.rowCount, seq, totalBytes, offset,
                                            static_cast<size_t>(header.rowCount), header.columns);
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
        PostGridSlice(DatasetStore::kDefaultId, 0, kDefaultGridSliceRows);
        PostChartDataset(DatasetStore::kDefaultId, 0, 0);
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
        PostGridSlice(datasetId, offset, count);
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
        PostChartDataset(DatasetStore::kDefaultId, offset, count);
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
