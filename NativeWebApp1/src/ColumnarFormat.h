#pragma once

#include <cstdint>
#include <string>
#include <vector>

// columnar-v1 — shared layout for C++ encoder and JS worker decoder.
// [Header][Column directory][Column blobs]

constexpr uint32_t kColumnarMagic = 0x434F4C31u; // 'COL1'
constexpr uint32_t kColumnarVersion = 1;

enum class ColumnType : uint8_t {
    F64 = 0,
    I32 = 1,
    Utf8 = 2,
};

struct ColumnDescriptor {
    std::string name;
    ColumnType type = ColumnType::F64;
    bool isDatetime = false;
    uint64_t byteOffset = 0;
    uint64_t byteLength = 0;
};

struct ColumnarHeader {
    uint32_t magic = kColumnarMagic;
    uint32_t version = kColumnarVersion;
    uint64_t rowCount = 0;
    uint32_t columnCount = 0;
    uint32_t directoryByteLength = 0;
    std::vector<ColumnDescriptor> columns;
};

// Fixed header size written at buffer offset 0.
constexpr size_t kColumnarFixedHeaderSize = 24; // magic, version, rowCount, columnCount, directoryByteLength
constexpr size_t kColumnBlobAlignment = 8;

size_t ComputeDirectoryByteLength(const std::vector<ColumnDescriptor>& columns);
size_t ComputeBlobBase(const std::vector<ColumnDescriptor>& columns);
size_t ComputeTotalByteLength(const ColumnarHeader& header, const std::vector<ColumnDescriptor>& columns);
void WriteColumnarBuffer(uint8_t* dest, size_t capacity, const ColumnarHeader& header,
                         const std::vector<const void*>& columnData);
