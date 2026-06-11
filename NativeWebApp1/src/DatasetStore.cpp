#include "DatasetStore.h"

#include <cstdint>

namespace {

uint32_t MixSeed(size_t index) {
    return static_cast<uint32_t>(index * 2654435761u + 1013904223u);
}

double NextUnit(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<double>(state & 0xFFFFu) / 65535.0;
}

} // namespace

void DatasetStore::GenerateDemo(size_t rowCount) {
    m_table.Clear();
    m_table.AddColumn("timestamp", ColumnType::F64, true);
    m_table.AddColumn("value", ColumnType::F64, false);
    m_table.AddColumn("category", ColumnType::I32, false);
    m_table.ReserveRows(rowCount);

    const double baseTime = 1704067200000.0; // 2024-01-01 UTC ms
    for (size_t i = 0; i < rowCount; ++i) {
        m_table.PushF64(0, baseTime + static_cast<double>(i) * 60000.0);

        uint32_t state = MixSeed(i);
        const double noise = NextUnit(state);
        const double spike = NextUnit(state);
        m_table.PushF64(1, 50.0 + noise * 400.0 + spike * 550.0 + static_cast<double>(i % 97));
        m_table.PushI32(2, static_cast<int32_t>(NextUnit(state) * 10.0));
    }
}
