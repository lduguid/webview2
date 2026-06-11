#include "Aggregate.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <limits>
#include <numeric>
#include <unordered_map>

namespace {

struct Accum {
    uint64_t count = 0;
    double sum = 0.0;
    double minValue = std::numeric_limits<double>::infinity();
    double maxValue = -std::numeric_limits<double>::infinity();

    void Add(double v) {
        ++count;
        sum += v;
        minValue = (std::min)(minValue, v);
        maxValue = (std::max)(maxValue, v);
    }

    double Result(AggFunc func) const {
        if (count == 0) {
            return std::numeric_limits<double>::quiet_NaN();
        }
        switch (func) {
        case AggFunc::Count: return static_cast<double>(count);
        case AggFunc::Sum: return sum;
        case AggFunc::Avg: return sum / static_cast<double>(count);
        case AggFunc::Min: return minValue;
        case AggFunc::Max: return maxValue;
        default: return sum;
        }
    }
};

std::string FormatNumberKey(double value) {
    if (std::floor(value) == value && std::abs(value) < 1e15) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(value));
        return buf;
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%g", value);
    return buf;
}

std::string FormatDatetimeKey(double epochMs) {
    const time_t seconds = static_cast<time_t>(epochMs / 1000.0);
    std::tm tmValue{};
    if (gmtime_s(&tmValue, &seconds) != 0) {
        return FormatNumberKey(epochMs);
    }
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmValue.tm_year + 1900, tmValue.tm_mon + 1,
                  tmValue.tm_mday);
    return buf;
}

double ReadNumericCell(const ColumnTable& table, int columnIndex, size_t rowIndex, bool& valid) {
    valid = false;
    const auto& meta = table.ColumnMetaAt(static_cast<size_t>(columnIndex));
    if (meta.type == ColumnType::F64) {
        const auto* data = table.F64Data(static_cast<size_t>(columnIndex));
        if (data && rowIndex < data->size()) {
            const double v = (*data)[rowIndex];
            if (std::isfinite(v)) {
                valid = true;
                return v;
            }
        }
    } else if (meta.type == ColumnType::I32) {
        const auto* data = table.I32Data(static_cast<size_t>(columnIndex));
        if (data && rowIndex < data->size()) {
            valid = true;
            return static_cast<double>((*data)[rowIndex]);
        }
    }
    return 0.0;
}

} // namespace

AggFunc ParseAggFunc(const std::string& name) {
    if (name == "count") return AggFunc::Count;
    if (name == "avg") return AggFunc::Avg;
    if (name == "min") return AggFunc::Min;
    if (name == "max") return AggFunc::Max;
    return AggFunc::Sum;
}

std::string AggFuncLabel(AggFunc func) {
    switch (func) {
    case AggFunc::Count: return "Count";
    case AggFunc::Sum: return "Sum";
    case AggFunc::Avg: return "Avg";
    case AggFunc::Min: return "Min";
    case AggFunc::Max: return "Max";
    default: return "Sum";
    }
}

std::string ReadCellAsString(const ColumnTable& table, int columnIndex, size_t rowIndex) {
    if (columnIndex < 0 || static_cast<size_t>(columnIndex) >= table.ColumnCount()) {
        return {};
    }
    const auto& meta = table.ColumnMetaAt(static_cast<size_t>(columnIndex));

    switch (meta.type) {
    case ColumnType::Utf8: {
        const auto* offsets = table.Utf8Offsets(static_cast<size_t>(columnIndex));
        const auto* bytes = table.Utf8Bytes(static_cast<size_t>(columnIndex));
        if (!offsets || !bytes || rowIndex + 1 >= offsets->size()) {
            return {};
        }
        const size_t start = (*offsets)[rowIndex];
        const size_t end = (*offsets)[rowIndex + 1];
        if (end <= start) {
            return {};
        }
        return std::string(bytes->data() + static_cast<std::ptrdiff_t>(start),
                           bytes->data() + static_cast<std::ptrdiff_t>(end));
    }
    case ColumnType::F64: {
        const auto* data = table.F64Data(static_cast<size_t>(columnIndex));
        if (!data || rowIndex >= data->size()) {
            return {};
        }
        const double v = (*data)[rowIndex];
        if (!std::isfinite(v)) {
            return {};
        }
        return meta.isDatetime ? FormatDatetimeKey(v) : FormatNumberKey(v);
    }
    case ColumnType::I32: {
        const auto* data = table.I32Data(static_cast<size_t>(columnIndex));
        if (!data || rowIndex >= data->size()) {
            return {};
        }
        return FormatNumberKey(static_cast<double>((*data)[rowIndex]));
    }
    default:
        return {};
    }
}

AggregateResult ComputeAggregate(const ColumnTable& table, const AggregateSpec& spec) {
    AggregateResult result;

    if (spec.groupByCol < 0 || static_cast<size_t>(spec.groupByCol) >= table.ColumnCount()) {
        result.error = "Group-by column not found";
        return result;
    }
    if (spec.values.empty()) {
        result.error = "No value columns selected";
        return result;
    }
    for (const auto& [col, func] : spec.values) {
        if (col < 0 || static_cast<size_t>(col) >= table.ColumnCount()) {
            result.error = "Value column not found";
            return result;
        }
        const auto& meta = table.ColumnMetaAt(static_cast<size_t>(col));
        if (meta.type != ColumnType::F64 && meta.type != ColumnType::I32) {
            result.error = "Value column \"" + meta.name + "\" is not numeric";
            return result;
        }
    }

    const bool hasSplit = spec.splitByCol >= 0;
    if (hasSplit && static_cast<size_t>(spec.splitByCol) >= table.ColumnCount()) {
        result.error = "Split-by column not found";
        return result;
    }
    if (hasSplit && spec.splitByCol == spec.groupByCol) {
        result.error = "Split-by column must differ from group-by column";
        return result;
    }

    // With a split column, only the first value/agg pair is used.
    const std::vector<std::pair<int, AggFunc>> values =
        hasSplit ? std::vector<std::pair<int, AggFunc>>{spec.values.front()} : spec.values;

    std::unordered_map<std::string, size_t> groupIndex;
    std::vector<std::string> groupLabels;
    std::unordered_map<std::string, size_t> splitIndex;
    std::vector<std::string> splitLabels;

    // accums[seriesIdx][groupIdx]; series = split values, or value/agg pairs.
    std::vector<std::vector<Accum>> accums;
    if (!hasSplit) {
        accums.resize(values.size());
    }

    const size_t rowCount = table.RowCount();
    for (size_t row = 0; row < rowCount; ++row) {
        std::string groupKey = ReadCellAsString(table, spec.groupByCol, row);
        if (groupKey.empty()) {
            groupKey = "(blank)";
        }

        size_t gIdx;
        auto gIt = groupIndex.find(groupKey);
        if (gIt == groupIndex.end()) {
            gIdx = groupLabels.size();
            groupIndex.emplace(groupKey, gIdx);
            groupLabels.push_back(groupKey);
            for (auto& seriesAccums : accums) {
                seriesAccums.resize(groupLabels.size());
            }
        } else {
            gIdx = gIt->second;
        }

        size_t seriesBase = 0;
        if (hasSplit) {
            std::string splitKey = ReadCellAsString(table, spec.splitByCol, row);
            if (splitKey.empty()) {
                splitKey = "(blank)";
            }
            auto sIt = splitIndex.find(splitKey);
            if (sIt == splitIndex.end()) {
                if (splitLabels.size() >= spec.maxSplitValues) {
                    result.error = "Split-by column has too many distinct values (max " +
                                   std::to_string(spec.maxSplitValues) + ")";
                    return result;
                }
                seriesBase = splitLabels.size();
                splitIndex.emplace(splitKey, seriesBase);
                splitLabels.push_back(splitKey);
                accums.emplace_back(groupLabels.size());
            } else {
                seriesBase = sIt->second;
            }
        }

        for (size_t v = 0; v < values.size(); ++v) {
            const auto& [col, func] = values[v];
            bool valid = false;
            const double value = ReadNumericCell(table, col, row, valid);
            if (!valid && func != AggFunc::Count) {
                continue;
            }
            const size_t seriesIdx = hasSplit ? seriesBase : v;
            // Ensure group slot exists (split series created before later groups).
            if (accums[seriesIdx].size() < groupLabels.size()) {
                accums[seriesIdx].resize(groupLabels.size());
            }
            accums[seriesIdx][gIdx].Add(valid ? value : 0.0);
        }
    }

    if (groupLabels.empty()) {
        result.error = "No data to aggregate";
        return result;
    }

    // Normalize accumulator sizes.
    for (auto& seriesAccums : accums) {
        seriesAccums.resize(groupLabels.size());
    }

    // Series names.
    if (hasSplit) {
        result.seriesNames = splitLabels;
    } else {
        for (const auto& [col, func] : values) {
            const auto& meta = table.ColumnMetaAt(static_cast<size_t>(col));
            result.seriesNames.push_back(AggFuncLabel(func) + " of " + meta.name);
        }
    }

    // Materialize values.
    std::vector<std::vector<double>> seriesValues(accums.size());
    for (size_t s = 0; s < accums.size(); ++s) {
        const AggFunc func = hasSplit ? values.front().second : values[s].second;
        seriesValues[s].resize(groupLabels.size());
        for (size_t g = 0; g < groupLabels.size(); ++g) {
            seriesValues[s][g] = accums[s][g].Result(func);
        }
    }

    // Sort groups by first series value descending (NaN sorts last).
    std::vector<size_t> order(groupLabels.size());
    std::iota(order.begin(), order.end(), 0);
    const auto& primary = seriesValues[0];
    std::stable_sort(order.begin(), order.end(), [&primary](size_t a, size_t b) {
        const double va = primary[a];
        const double vb = primary[b];
        const bool aValid = std::isfinite(va);
        const bool bValid = std::isfinite(vb);
        if (aValid != bValid) {
            return aValid;
        }
        return va > vb;
    });

    size_t outCount = order.size();
    if (outCount > spec.maxCategories) {
        outCount = spec.maxCategories;
        result.truncated = true;
    }

    result.categories.reserve(outCount);
    result.seriesValues.assign(seriesValues.size(), {});
    for (auto& sv : result.seriesValues) {
        sv.reserve(outCount);
    }
    for (size_t i = 0; i < outCount; ++i) {
        const size_t idx = order[i];
        result.categories.push_back(groupLabels[idx]);
        for (size_t s = 0; s < seriesValues.size(); ++s) {
            result.seriesValues[s].push_back(seriesValues[s][idx]);
        }
    }

    result.ok = true;
    return result;
}

namespace {

std::string NormalizeCategoryKey(const std::string& raw) {
    return raw.empty() ? "(blank)" : raw;
}

bool CellMatchesFilterValue(const ColumnTable& table, int columnIndex, size_t rowIndex,
                            const std::string& expected) {
    return NormalizeCategoryKey(ReadCellAsString(table, columnIndex, rowIndex)) == expected;
}

} // namespace

bool RowMatchesGridFilter(const ColumnTable& table, size_t rowIndex, const GridRowFilter& filter) {
    if (filter.groupByColumn.empty()) {
        return true;
    }
    const int groupCol = table.FindColumnIndexByName(filter.groupByColumn);
    if (groupCol < 0) {
        return false;
    }
    if (!CellMatchesFilterValue(table, groupCol, rowIndex, filter.groupValue)) {
        return false;
    }
    if (!filter.splitByColumn.empty() && !filter.splitValue.empty()) {
        const int splitCol = table.FindColumnIndexByName(filter.splitByColumn);
        if (splitCol < 0) {
            return false;
        }
        if (!CellMatchesFilterValue(table, splitCol, rowIndex, filter.splitValue)) {
            return false;
        }
    }
    return true;
}

std::vector<size_t> BuildFilteredRowIndices(const ColumnTable& table, const GridRowFilter& filter) {
    std::vector<size_t> indices;
    if (filter.groupByColumn.empty() || filter.groupValue.empty()) {
        indices.reserve(table.RowCount());
        for (size_t i = 0; i < table.RowCount(); ++i) {
            indices.push_back(i);
        }
        return indices;
    }

    indices.reserve(table.RowCount() / 4 + 1);
    for (size_t i = 0; i < table.RowCount(); ++i) {
        if (RowMatchesGridFilter(table, i, filter)) {
            indices.push_back(i);
        }
    }
    return indices;
}
