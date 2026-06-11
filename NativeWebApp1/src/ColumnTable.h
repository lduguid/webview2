#pragma once

#include "ColumnarFormat.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct DatasetRowSlice {
    size_t offset = 0;
    size_t count = 0;
};

struct ColumnMeta {
    std::string name;
    ColumnType type = ColumnType::F64;
    bool isDatetime = false;
};

struct ColumnSlice {
    size_t rowCount = 0;
    std::vector<ColumnDescriptor> descriptors;
    std::vector<std::vector<uint8_t>> blobStorage;
    std::vector<const void*> blobPtrs;
};

class ColumnTable {
public:
    void Clear();

    size_t RowCount() const { return m_rowCount; }
    size_t ColumnCount() const { return m_columns.size(); }
    const ColumnMeta& ColumnMetaAt(size_t columnIndex) const;

    void AddColumn(const std::string& name, ColumnType type, bool isDatetime = false);
    void ReserveRows(size_t rowCount);

    void PushF64(size_t columnIndex, double value);
    void PushI32(size_t columnIndex, int32_t value);
    void PushUtf8(size_t columnIndex, const std::string& value);

    ColumnSlice CopySlice(const DatasetRowSlice& slice) const;
    ColumnSlice CopySliceByIndices(const std::vector<size_t>& rowIndices, size_t offset, size_t count) const;

    int FindChartXColumnIndex() const;
    int FindChartYColumnIndex() const;
    int FindColumnIndexByName(const std::string& name) const;

    const std::vector<double>* F64Data(size_t columnIndex) const;
    const std::vector<int32_t>* I32Data(size_t columnIndex) const;
    const std::vector<uint32_t>* Utf8Offsets(size_t columnIndex) const;
    const std::vector<char>* Utf8Bytes(size_t columnIndex) const;

private:
    struct Column {
        ColumnMeta meta;
        std::vector<double> f64;
        std::vector<int32_t> i32;
        std::vector<uint32_t> utf8Offsets;
        std::vector<char> utf8Bytes;
    };

    Column& At(size_t columnIndex);
    const Column& At(size_t columnIndex) const;

    size_t m_rowCount = 0;
    std::vector<Column> m_columns;
};

size_t ComputeUtf8BlobByteLength(size_t rowCount, size_t utf8ByteCount);
void WriteUtf8Blob(uint8_t* dest, size_t capacity, const uint32_t* offsets, size_t rowCount,
                   const char* bytes, size_t utf8ByteCount, size_t sliceStart, size_t sliceCount);
