#include "SchemaOverlay.h"

#include <cctype>
#include <sstream>

ColumnType OverlayColumnTypeToColumnType(OverlayColumnType type) {
    switch (type) {
    case OverlayColumnType::F64:
        return ColumnType::F64;
    case OverlayColumnType::I32:
        return ColumnType::I32;
    case OverlayColumnType::Utf8:
    default:
        return ColumnType::Utf8;
    }
}

std::string OverlayContextToString(OverlayContext context) {
    switch (context) {
    case OverlayContext::Chart:
        return "chart";
    case OverlayContext::Join:
        return "join";
    case OverlayContext::RawText:
        return "raw_text";
    case OverlayContext::General:
    default:
        return "general";
    }
}

OverlayContext OverlayContextFromString(const std::string& context) {
    if (context == "chart") {
        return OverlayContext::Chart;
    }
    if (context == "join") {
        return OverlayContext::Join;
    }
    if (context == "raw_text") {
        return OverlayContext::RawText;
    }
    return OverlayContext::General;
}

OverlayColumnType OverlayColumnTypeFromString(const std::string& type) {
    if (type == "f64") {
        return OverlayColumnType::F64;
    }
    if (type == "i32") {
        return OverlayColumnType::I32;
    }
    return OverlayColumnType::Utf8;
}

std::string EscapeSqlIdentifier(const std::string& name) {
    std::string out = "\"";
    for (char c : name) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out += c;
        }
    }
    out += "\"";
    return out;
}

namespace {

bool IsSimpleIdentifier(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    if (!(std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_')) {
        return false;
    }
    for (size_t i = 1; i < name.size(); ++i) {
        const char c = name[i];
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
            return false;
        }
    }
    return true;
}

} // namespace

std::string MakeSqlColumnName(const std::string& header, size_t index) {
    if (IsSimpleIdentifier(header)) {
        return header;
    }
    return "c" + std::to_string(index);
}

std::string BuildOverlayViewSql(const std::string& rawTableName, const SchemaOverlay& overlay) {
    std::ostringstream ss;
    ss << "SELECT _row_id";
    for (const auto& col : overlay.columns) {
        ss << ", " << col.expr << " AS " << EscapeSqlIdentifier(col.logical);
    }
    ss << " FROM " << EscapeSqlIdentifier(rawTableName);
    return ss.str();
}

std::string BuildCreateViewSql(const std::string& rawTableName, const SchemaOverlay& overlay) {
    std::ostringstream ss;
    ss << "CREATE OR REPLACE VIEW " << EscapeSqlIdentifier(overlay.viewName) << " AS "
       << BuildOverlayViewSql(rawTableName, overlay);
    return ss.str();
}
