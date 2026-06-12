#pragma once

#include "ColumnarFormat.h"

#include <string>
#include <vector>

enum class OverlayContext {
    General,
    Chart,
    Join,
    RawText,
};

enum class OverlayColumnType {
    F64,
    I32,
    Utf8,
};

struct OverlayColumnSpec {
    std::string physical;
    std::string logical;
    OverlayColumnType type = OverlayColumnType::Utf8;
    bool isDatetime = false;
    std::string expr;
};

struct SchemaOverlay {
    std::string id;
    std::string name;
    OverlayContext context = OverlayContext::General;
    bool isDefault = false;
    std::string viewName;
    std::vector<OverlayColumnSpec> columns;
    std::vector<std::string> columnOrder;
};

ColumnType OverlayColumnTypeToColumnType(OverlayColumnType type);
OverlayColumnType OverlayColumnTypeFromString(const std::string& type);
std::string OverlayContextToString(OverlayContext context);
OverlayContext OverlayContextFromString(const std::string& context);
std::string EscapeSqlIdentifier(const std::string& name);
std::string MakeSqlColumnName(const std::string& header, size_t index);
std::string BuildOverlayViewSql(const std::string& rawTableName, const SchemaOverlay& overlay);
std::string BuildCreateViewSql(const std::string& rawTableName, const SchemaOverlay& overlay);
