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
    m_timestamps.resize(rowCount);
    m_values.resize(rowCount);
    m_categories.resize(rowCount);

    const double baseTime = 1704067200000.0; // 2024-01-01 UTC ms
    for (size_t i = 0; i < rowCount; ++i) {
        m_timestamps[i] = baseTime + static_cast<double>(i) * 60000.0;

        uint32_t state = MixSeed(i);
        const double noise = NextUnit(state);
        const double spike = NextUnit(state);
        m_values[i] = 50.0 + noise * 400.0 + spike * 550.0 + static_cast<double>(i % 97);

        m_categories[i] = static_cast<int32_t>(NextUnit(state) * 10.0);
    }
}

void DatasetStore::CopySlice(const DatasetRowSlice& slice, std::vector<double>& timestamps,
                             std::vector<double>& values, std::vector<int32_t>& categories) const {
    const size_t end = std::min(slice.offset + slice.count, RowCount());
    const size_t start = std::min(slice.offset, end);
    const size_t n = end - start;

    timestamps.assign(m_timestamps.begin() + static_cast<std::ptrdiff_t>(start),
                      m_timestamps.begin() + static_cast<std::ptrdiff_t>(end));
    values.assign(m_values.begin() + static_cast<std::ptrdiff_t>(start),
                  m_values.begin() + static_cast<std::ptrdiff_t>(end));
    categories.assign(m_categories.begin() + static_cast<std::ptrdiff_t>(start),
                      m_categories.begin() + static_cast<std::ptrdiff_t>(end));
}
