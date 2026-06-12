#pragma once

#include "ColumnTable.h"

#include <string>
#include <vector>

enum class AggFunc {
    Count,
    Sum,
    Avg,
    Min,
    Max,
};

// Parses "count"/"sum"/"avg"/"min"/"max"; defaults to Sum on unknown input.
AggFunc ParseAggFunc(const std::string& name);
std::string AggFuncLabel(AggFunc func);

struct AggregateSpec {
    int groupByCol = -1;
    int splitByCol = -1; // -1 = no split
    // value column index + aggregate function. With splitByCol >= 0, only the
    // first entry is used (one value column, one series per split value).
    std::vector<std::pair<int, AggFunc>> values;

    size_t maxCategories = 200;
    size_t maxSplitValues = 12;
};

struct AggregateResult {
    bool ok = false;
    std::string error;
    bool truncated = false; // category list capped at maxCategories

    std::vector<std::string> categories;            // group labels, one per output row
    std::vector<std::string> seriesNames;           // one per output series
    std::vector<std::vector<double>> seriesValues;  // [series][category]
};

// Reads one cell of any column type as a display string (used for group keys).
std::string ReadCellAsString(const ColumnTable& table, int columnIndex, size_t rowIndex);

AggregateResult ComputeAggregate(const ColumnTable& table, const AggregateSpec& spec);

struct GridRowFilter {
    std::string groupByColumn;
    std::string groupValue;
    std::string splitByColumn;
    std::string splitValue;
    bool hasRange = false;
    std::string rangeColumn;
    double rangeMin = 0;
    double rangeMax = 0;
    int64_t highlightSourceRow = -1;
    bool hasSourceRows = false;
    std::vector<uint32_t> sourceRows;
};

bool RowMatchesGridFilter(const ColumnTable& table, size_t rowIndex, const GridRowFilter& filter);
int FindColumnIndexFlexible(const ColumnTable& table, const std::string& name);
std::vector<size_t> BuildFilteredRowIndices(const ColumnTable& table, const GridRowFilter& filter,
                                            const std::vector<int64_t>* allRowIds = nullptr);
