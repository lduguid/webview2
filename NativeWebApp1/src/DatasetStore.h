#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct DatasetRowSlice {
    size_t offset = 0;
    size_t count = 0;
};

class DatasetStore {
public:
    static constexpr const wchar_t* kDefaultId = L"sales-demo";

    void GenerateDemo(size_t rowCount);
    size_t RowCount() const { return m_timestamps.size(); }

    const std::vector<double>& Timestamps() const { return m_timestamps; }
    const std::vector<double>& Values() const { return m_values; }
    const std::vector<int32_t>& Categories() const { return m_categories; }

    void CopySlice(const DatasetRowSlice& slice, std::vector<double>& timestamps, std::vector<double>& values,
                   std::vector<int32_t>& categories) const;

private:
    std::vector<double> m_timestamps;
    std::vector<double> m_values;
    std::vector<int32_t> m_categories;
};
