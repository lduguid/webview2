#include "DefaultOverlayBuilder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace {

enum class InferredKind { Utf8, F64, Datetime };

struct ColumnInference {
    InferredKind kind = InferredKind::Utf8;
};

bool TryParseDouble(const std::string& text, double& out) {
    if (text.empty()) {
        return false;
    }
    try {
        size_t consumed = 0;
        out = std::stod(text, &consumed);
        while (consumed < text.size() && std::isspace(static_cast<unsigned char>(text[consumed]))) {
            ++consumed;
        }
        return consumed == text.size();
    } catch (...) {
        return false;
    }
}

ColumnInference InferColumnFromSamples(const std::vector<std::string>& samples) {
    ColumnInference inf{};
    size_t numeric = 0;
    size_t datetimeLike = 0;
    size_t text = 0;

    for (const std::string& sample : samples) {
        if (sample.empty()) {
            continue;
        }
        double number = 0.0;
        if (TryParseDouble(sample, number)) {
            ++numeric;
            if (number >= 20000.0 && number <= 60000.0) {
                ++datetimeLike;
            }
        } else {
            ++text;
        }
    }

    if (numeric > 0 && numeric >= text) {
        inf.kind = datetimeLike > numeric / 2 ? InferredKind::Datetime : InferredKind::F64;
    }
    return inf;
}

std::string ShortTableToken(const std::string& tableId) {
    if (tableId.size() <= 8) {
        return tableId;
    }
    return tableId.substr(0, 8);
}

OverlayColumnSpec MakeColumnSpec(const std::string& sqlName, const std::string& logicalName,
                                 InferredKind kind) {
    OverlayColumnSpec spec{};
    spec.physical = sqlName;
    spec.logical = logicalName;
    const std::string quoted = EscapeSqlIdentifier(sqlName);

    if (kind == InferredKind::Utf8) {
        spec.type = OverlayColumnType::Utf8;
        spec.expr = quoted;
        return spec;
    }

    spec.type = OverlayColumnType::F64;
    spec.isDatetime = kind == InferredKind::Datetime;
    spec.expr = BuildOverlayF64Expr(sqlName, spec.isDatetime);
    return spec;
}

} // namespace

SchemaOverlay MakeOverlaySkeleton(const std::string& tableId, const std::string& suffix, OverlayContext context,
                                  const std::string& name, bool isDefault) {
    SchemaOverlay overlay{};
    overlay.id = "ov_" + suffix;
    overlay.name = name;
    overlay.context = context;
    overlay.isDefault = isDefault;
    if (tableId.size() <= 8) {
        overlay.viewName = "v_" + tableId + "_" + suffix;
    } else {
        overlay.viewName = "v_" + tableId.substr(0, 8) + "_" + suffix;
    }
    return overlay;
}

SchemaOverlay BuildDefaultOverlay(const std::string& tableId, const std::vector<std::string>& sqlColumnNames,
                                  const std::vector<std::string>& displayHeaders,
                                  const std::vector<std::vector<std::string>>& sampleRows) {
    SchemaOverlay overlay = MakeOverlaySkeleton(tableId, "default", OverlayContext::General, "Default", true);

    const size_t columnCount = sqlColumnNames.size();
    std::vector<std::vector<std::string>> columnSamples(columnCount);
    const size_t sampleEnd = (std::min)(sampleRows.size(), static_cast<size_t>(100));
    for (size_t row = 0; row < sampleEnd; ++row) {
        const auto& dataRow = sampleRows[row];
        for (size_t col = 0; col < columnCount; ++col) {
            if (col < dataRow.size() && !dataRow[col].empty()) {
                columnSamples[col].push_back(dataRow[col]);
            }
        }
    }

    overlay.columns.reserve(columnCount);
    overlay.columnOrder.reserve(columnCount);
    for (size_t col = 0; col < columnCount; ++col) {
        const auto inference = InferColumnFromSamples(columnSamples[col]);
        const std::string logical = col < displayHeaders.size() ? displayHeaders[col] : sqlColumnNames[col];
        overlay.columns.push_back(MakeColumnSpec(sqlColumnNames[col], logical, inference.kind));
        overlay.columnOrder.push_back(logical);
    }
    return overlay;
}

SchemaOverlay BuildChartOverlay(const SchemaOverlay& defaultOverlay, const std::string& tableId) {
    SchemaOverlay overlay = MakeOverlaySkeleton(tableId, "chart", OverlayContext::Chart, "Chart", false);
    for (const auto& col : defaultOverlay.columns) {
        if (col.type == OverlayColumnType::F64 || col.type == OverlayColumnType::I32) {
            overlay.columns.push_back(col);
            overlay.columnOrder.push_back(col.logical);
        }
    }
    if (overlay.columns.empty()) {
        overlay.columns = defaultOverlay.columns;
        overlay.columnOrder = defaultOverlay.columnOrder;
    }
    return overlay;
}

std::string BuildOverlayF64Expr(const std::string& physical, bool isDatetime) {
    const std::string quoted = EscapeSqlIdentifier(physical);
    if (isDatetime) {
        return "CASE WHEN TRY_CAST(" + quoted + " AS DOUBLE) IS NOT NULL THEN (TRY_CAST(" + quoted +
               " AS DOUBLE) - 25569.0) * 86400000.0 ELSE NULL END";
    }
    return "TRY_CAST(" + quoted + " AS DOUBLE)";
}

SchemaOverlay BuildRawTextOverlay(const std::string& tableId, const std::vector<std::string>& sqlColumnNames,
                                  const std::vector<std::string>& displayHeaders) {
    SchemaOverlay overlay = MakeOverlaySkeleton(tableId, "raw", OverlayContext::RawText, "Raw Text", false);
    for (size_t i = 0; i < sqlColumnNames.size(); ++i) {
        OverlayColumnSpec spec{};
        spec.physical = sqlColumnNames[i];
        spec.logical = i < displayHeaders.size() ? displayHeaders[i] : sqlColumnNames[i];
        spec.type = OverlayColumnType::Utf8;
        spec.expr = EscapeSqlIdentifier(sqlColumnNames[i]);
        overlay.columns.push_back(spec);
        overlay.columnOrder.push_back(spec.logical);
    }
    return overlay;
}
