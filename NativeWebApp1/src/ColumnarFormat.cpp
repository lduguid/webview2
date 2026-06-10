#include "ColumnarFormat.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace {

void WriteU32(uint8_t*& p, uint32_t v) {
    std::memcpy(p, &v, 4);
    p += 4;
}

void WriteU64(uint8_t*& p, uint64_t v) {
    std::memcpy(p, &v, 8);
    p += 8;
}

void WriteU8(uint8_t*& p, uint8_t v) {
    *p++ = v;
}

size_t AlignUp(size_t value, size_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

} // namespace

size_t ComputeDirectoryByteLength(const std::vector<ColumnDescriptor>& columns) {
    size_t bytes = 0;
    for (const auto& col : columns) {
        bytes += 2; // nameLen
        bytes += col.name.size();
        bytes += 1; // type
        bytes += 3; // padding to 8-byte align entry tail
        bytes += 8; // byteOffset
        bytes += 8; // byteLength
    }
    return bytes;
}

size_t ComputeBlobBase(const std::vector<ColumnDescriptor>& columns) {
    return AlignUp(kColumnarFixedHeaderSize + ComputeDirectoryByteLength(columns), kColumnBlobAlignment);
}

size_t ComputeTotalByteLength(const ColumnarHeader& header, const std::vector<ColumnDescriptor>& columns) {
    size_t dataBytes = 0;
    for (const auto& col : columns) {
        dataBytes = (std::max)(dataBytes, static_cast<size_t>(col.byteOffset + col.byteLength));
    }
    return ComputeBlobBase(columns) + dataBytes;
}

void WriteColumnarBuffer(uint8_t* dest, size_t capacity, const ColumnarHeader& header,
                         const std::vector<const void*>& columnData) {
    if (columnData.size() != header.columns.size()) {
        throw std::runtime_error("columnData size mismatch");
    }

    const size_t total = ComputeTotalByteLength(header, header.columns);
    if (capacity < total) {
        throw std::runtime_error("buffer too small for columnar payload");
    }

    uint8_t* p = dest;
    WriteU32(p, header.magic);
    WriteU32(p, header.version);
    WriteU64(p, header.rowCount);
    WriteU32(p, header.columnCount);
    WriteU32(p, static_cast<uint32_t>(ComputeDirectoryByteLength(header.columns)));

    const size_t dirEnd = kColumnarFixedHeaderSize + ComputeDirectoryByteLength(header.columns);
    const size_t blobBase = ComputeBlobBase(header.columns);
    for (size_t i = 0; i < header.columns.size(); ++i) {
        const auto& col = header.columns[i];
        const uint16_t nameLen = static_cast<uint16_t>(col.name.size());
        std::memcpy(p, &nameLen, 2);
        p += 2;
        std::memcpy(p, col.name.data(), col.name.size());
        p += col.name.size();
        WriteU8(p, static_cast<uint8_t>(col.type));
        p += 3; // padding
        WriteU64(p, col.byteOffset);
        WriteU64(p, col.byteLength);
    }

    if (blobBase > dirEnd) {
        std::memset(dest + dirEnd, 0, blobBase - dirEnd);
    }

    uint8_t* blob = dest + blobBase;
    for (size_t i = 0; i < header.columns.size(); ++i) {
        const auto& col = header.columns[i];
        std::memcpy(blob + col.byteOffset, columnData[i], static_cast<size_t>(col.byteLength));
    }
}
