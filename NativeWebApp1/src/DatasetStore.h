#pragma once

#include "ColumnTable.h"

#include <cstddef>
#include <string>

class DatasetStore {
public:
    static constexpr const wchar_t* kDefaultId = L"sales-demo";

    void GenerateDemo(size_t rowCount);
    size_t RowCount() const { return m_table.RowCount(); }

    ColumnTable& Table() { return m_table; }
    const ColumnTable& Table() const { return m_table; }
    void SetTable(ColumnTable table) { m_table = std::move(table); }

private:
    ColumnTable m_table;
};
