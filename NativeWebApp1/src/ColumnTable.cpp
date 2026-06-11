#include "ColumnTable.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace {

size_t AlignUp(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

void AppendAlignedBlob(std::vector<std::vector<uint8_t>>& storage, std::vector<ColumnDescriptor>& descriptors,
                       std::vector<const void*>& ptrs, const std::string& name, ColumnType type, bool isDatetime,
                       const void* data, size_t byteLength) {
    size_t offset = 0;
    if (!descriptors.empty()) {
        const auto& last = descriptors.back();
        offset = AlignUp(static_cast<size_t>(last.byteOffset + last.byteLength), kColumnBlobAlignment);
    }

    std::vector<uint8_t> blob(byteLength);
    if (byteLength > 0 && data) {
        std::memcpy(blob.data(), data, byteLength);
    }

    ColumnDescriptor desc{};
    desc.name = name;
    desc.type = type;
    desc.isDatetime = isDatetime;
    desc.byteOffset = offset;
    desc.byteLength = byteLength;

    descriptors.push_back(desc);
    storage.push_back(std::move(blob));
    ptrs.push_back(storage.back().data());
}

} // namespace

void ColumnTable::Clear() {
    m_rowCount = 0;
    m_columns.clear();
}

const ColumnMeta& ColumnTable::ColumnMetaAt(size_t columnIndex) const {
    return At(columnIndex).meta;
}

void ColumnTable::AddColumn(const std::string& name, ColumnType type, bool isDatetime) {
    Column col{};
    col.meta.name = name;
    col.meta.type = type;
    col.meta.isDatetime = isDatetime;
    if (type == ColumnType::Utf8) {
        col.utf8Offsets.push_back(0);
    }
    m_columns.push_back(std::move(col));
}

void ColumnTable::ReserveRows(size_t rowCount) {
    m_rowCount = 0;
    for (auto& col : m_columns) {
        switch (col.meta.type) {
        case ColumnType::F64:
            col.f64.clear();
            col.f64.reserve(rowCount);
            break;
        case ColumnType::I32:
            col.i32.clear();
            col.i32.reserve(rowCount);
            break;
        case ColumnType::Utf8:
            col.utf8Offsets.clear();
            col.utf8Offsets.push_back(0);
            col.utf8Bytes.clear();
            col.utf8Bytes.reserve(rowCount * 16);
            break;
        }
    }
}

ColumnTable::Column& ColumnTable::At(size_t columnIndex) {
    if (columnIndex >= m_columns.size()) {
        throw std::out_of_range("ColumnTable column index out of range");
    }
    return m_columns[columnIndex];
}

const ColumnTable::Column& ColumnTable::At(size_t columnIndex) const {
    if (columnIndex >= m_columns.size()) {
        throw std::out_of_range("ColumnTable column index out of range");
    }
    return m_columns[columnIndex];
}

void ColumnTable::PushF64(size_t columnIndex, double value) {
    auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::F64) {
        throw std::runtime_error("Column type mismatch (expected f64)");
    }
    col.f64.push_back(value);
    m_rowCount = (std::max)(m_rowCount, col.f64.size());
}

void ColumnTable::PushI32(size_t columnIndex, int32_t value) {
    auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::I32) {
        throw std::runtime_error("Column type mismatch (expected i32)");
    }
    col.i32.push_back(value);
    m_rowCount = (std::max)(m_rowCount, col.i32.size());
}

void ColumnTable::PushUtf8(size_t columnIndex, const std::string& value) {
    auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::Utf8) {
        throw std::runtime_error("Column type mismatch (expected utf8)");
    }
    col.utf8Bytes.insert(col.utf8Bytes.end(), value.begin(), value.end());
    col.utf8Offsets.push_back(static_cast<uint32_t>(col.utf8Bytes.size()));
    m_rowCount = (std::max)(m_rowCount, col.utf8Offsets.size() - 1);
}

int ColumnTable::FindChartXColumnIndex() const {
    for (size_t i = 0; i < m_columns.size(); ++i) {
        if (m_columns[i].meta.type == ColumnType::F64 && m_columns[i].meta.isDatetime) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int ColumnTable::FindChartYColumnIndex() const {
    for (size_t i = 0; i < m_columns.size(); ++i) {
        const auto& meta = m_columns[i].meta;
        if (meta.type == ColumnType::F64 && !meta.isDatetime) {
            return static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < m_columns.size(); ++i) {
        if (m_columns[i].meta.type == ColumnType::I32) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int ColumnTable::FindColumnIndexByName(const std::string& name) const {
    for (size_t i = 0; i < m_columns.size(); ++i) {
        if (m_columns[i].meta.name == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

const std::vector<double>* ColumnTable::F64Data(size_t columnIndex) const {
    const auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::F64) {
        return nullptr;
    }
    return &col.f64;
}

const std::vector<int32_t>* ColumnTable::I32Data(size_t columnIndex) const {
    const auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::I32) {
        return nullptr;
    }
    return &col.i32;
}

const std::vector<uint32_t>* ColumnTable::Utf8Offsets(size_t columnIndex) const {
    const auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::Utf8) {
        return nullptr;
    }
    return &col.utf8Offsets;
}

const std::vector<char>* ColumnTable::Utf8Bytes(size_t columnIndex) const {
    const auto& col = At(columnIndex);
    if (col.meta.type != ColumnType::Utf8) {
        return nullptr;
    }
    return &col.utf8Bytes;
}

size_t ComputeUtf8BlobByteLength(size_t rowCount, size_t utf8ByteCount) {
    return (rowCount + 1) * sizeof(uint32_t) + utf8ByteCount;
}

void WriteUtf8Blob(uint8_t* dest, size_t capacity, const uint32_t* offsets, size_t rowCount,
                   const char* bytes, size_t utf8ByteCount, size_t sliceStart, size_t sliceCount) {
    const size_t byteStart = offsets[sliceStart];
    const size_t byteEnd = offsets[sliceStart + sliceCount];
    const size_t outBytes = byteEnd - byteStart;
    const size_t total = ComputeUtf8BlobByteLength(sliceCount, outBytes);
    if (capacity < total) {
        throw std::runtime_error("utf8 blob buffer too small");
    }

    uint32_t* outOffsets = reinterpret_cast<uint32_t*>(dest);
    for (size_t i = 0; i <= sliceCount; ++i) {
        outOffsets[i] = static_cast<uint32_t>(offsets[sliceStart + i] - byteStart);
    }
    if (outBytes > 0) {
        std::memcpy(dest + (sliceCount + 1) * sizeof(uint32_t), bytes + byteStart, outBytes);
    }
}

ColumnSlice ColumnTable::CopySlice(const DatasetRowSlice& slice) const {
    const size_t end = (std::min)(slice.offset + slice.count, m_rowCount);
    const size_t start = (std::min)(slice.offset, end);
    const size_t n = end - start;

    ColumnSlice result{};
    result.rowCount = n;

    for (const auto& col : m_columns) {
        switch (col.meta.type) {
        case ColumnType::F64: {
            const size_t bytes = n * sizeof(double);
            std::vector<double> tmp;
            if (n > 0) {
                tmp.assign(col.f64.begin() + static_cast<std::ptrdiff_t>(start),
                           col.f64.begin() + static_cast<std::ptrdiff_t>(end));
            }
            AppendAlignedBlob(result.blobStorage, result.descriptors, result.blobPtrs, col.meta.name,
                              ColumnType::F64, col.meta.isDatetime, tmp.data(), bytes);
            break;
        }
        case ColumnType::I32: {
            const size_t bytes = n * sizeof(int32_t);
            std::vector<int32_t> tmp;
            if (n > 0) {
                tmp.assign(col.i32.begin() + static_cast<std::ptrdiff_t>(start),
                           col.i32.begin() + static_cast<std::ptrdiff_t>(end));
            }
            AppendAlignedBlob(result.blobStorage, result.descriptors, result.blobPtrs, col.meta.name,
                              ColumnType::I32, false, tmp.data(), bytes);
            break;
        }
        case ColumnType::Utf8: {
            const size_t outBytes =
                n > 0 ? col.utf8Offsets[start + n] - col.utf8Offsets[start] : 0;
            const size_t bytes = ComputeUtf8BlobByteLength(n, outBytes);
            std::vector<uint8_t> blob(bytes);
            if (n > 0) {
                WriteUtf8Blob(blob.data(), blob.size(), col.utf8Offsets.data(), n, col.utf8Bytes.data(),
                              col.utf8Bytes.size(), start, n);
            } else {
                uint32_t zero = 0;
                std::memcpy(blob.data(), &zero, sizeof(zero));
            }
            size_t offset = 0;
            if (!result.descriptors.empty()) {
                const auto& last = result.descriptors.back();
                offset = AlignUp(static_cast<size_t>(last.byteOffset + last.byteLength), kColumnBlobAlignment);
            }
            ColumnDescriptor desc{};
            desc.name = col.meta.name;
            desc.type = ColumnType::Utf8;
            desc.byteOffset = offset;
            desc.byteLength = bytes;
            result.descriptors.push_back(desc);
            result.blobStorage.push_back(std::move(blob));
            result.blobPtrs.push_back(result.blobStorage.back().data());
            break;
        }
        }
    }

    return result;
}

ColumnSlice ColumnTable::CopySliceByIndices(const std::vector<size_t>& rowIndices, size_t offset,
                                            size_t count) const {
    const size_t available = rowIndices.size() > offset ? rowIndices.size() - offset : 0;
    const size_t n = (std::min)(count, available);

    ColumnSlice result{};
    result.rowCount = n;
    if (n == 0) {
        return result;
    }

    for (const auto& col : m_columns) {
        switch (col.meta.type) {
        case ColumnType::F64: {
            std::vector<double> tmp(n);
            for (size_t i = 0; i < n; ++i) {
                const size_t src = rowIndices[offset + i];
                tmp[i] = src < col.f64.size() ? col.f64[src] : 0.0;
            }
            AppendAlignedBlob(result.blobStorage, result.descriptors, result.blobPtrs, col.meta.name,
                              ColumnType::F64, col.meta.isDatetime, tmp.data(), n * sizeof(double));
            break;
        }
        case ColumnType::I32: {
            std::vector<int32_t> tmp(n);
            for (size_t i = 0; i < n; ++i) {
                const size_t src = rowIndices[offset + i];
                tmp[i] = src < col.i32.size() ? col.i32[src] : 0;
            }
            AppendAlignedBlob(result.blobStorage, result.descriptors, result.blobPtrs, col.meta.name,
                              ColumnType::I32, false, tmp.data(), n * sizeof(int32_t));
            break;
        }
        case ColumnType::Utf8: {
            std::vector<uint32_t> newOffsets(n + 1);
            newOffsets[0] = 0;
            std::vector<char> newBytes;
            for (size_t i = 0; i < n; ++i) {
                const size_t src = rowIndices[offset + i];
                const size_t byteStart = src < col.utf8Offsets.size() ? col.utf8Offsets[src] : 0;
                const size_t byteEnd =
                    src + 1 < col.utf8Offsets.size() ? col.utf8Offsets[src + 1] : byteStart;
                if (byteEnd > byteStart) {
                    newBytes.insert(newBytes.end(), col.utf8Bytes.begin() + static_cast<std::ptrdiff_t>(byteStart),
                                    col.utf8Bytes.begin() + static_cast<std::ptrdiff_t>(byteEnd));
                }
                newOffsets[i + 1] = static_cast<uint32_t>(newBytes.size());
            }
            const size_t bytes = ComputeUtf8BlobByteLength(n, newBytes.size());
            std::vector<uint8_t> blob(bytes);
            if (n > 0) {
                WriteUtf8Blob(blob.data(), blob.size(), newOffsets.data(), n, newBytes.data(), newBytes.size(), 0,
                              n);
            } else {
                uint32_t zero = 0;
                std::memcpy(blob.data(), &zero, sizeof(zero));
            }
            size_t blobOffset = 0;
            if (!result.descriptors.empty()) {
                const auto& last = result.descriptors.back();
                blobOffset = AlignUp(static_cast<size_t>(last.byteOffset + last.byteLength), kColumnBlobAlignment);
            }
            ColumnDescriptor desc{};
            desc.name = col.meta.name;
            desc.type = ColumnType::Utf8;
            desc.byteOffset = blobOffset;
            desc.byteLength = bytes;
            result.descriptors.push_back(desc);
            result.blobStorage.push_back(std::move(blob));
            result.blobPtrs.push_back(result.blobStorage.back().data());
            break;
        }
        }
    }

    return result;
}
