#include "ProjectModel.h"

#include <filesystem>
#include <fstream>
#include <sstream>

#include <windows.h>

namespace {

std::string WideToUtf8(const std::wstring& text) {
    if (text.empty()) {
        return {};
    }
    const int byteCount =
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (byteCount <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(byteCount), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), byteCount, nullptr,
                        nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& text) {
    if (text.empty()) {
        return {};
    }
    const int wcharCount = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (wcharCount <= 0) {
        return std::wstring(text.begin(), text.end());
    }
    std::wstring out(static_cast<size_t>(wcharCount), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), wcharCount);
    return out;
}

std::string EscapeJson(const std::string& value) {
    std::string out;
    for (char c : value) {
        switch (c) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        default:
            out += c;
            break;
        }
    }
    return out;
}

std::string ReadJsonString(const std::string& json, const std::string& key) {
    const std::string token = "\"" + key + "\":\"";
    const size_t pos = json.find(token);
    if (pos == std::string::npos) {
        return {};
    }
    size_t i = pos + token.size();
    std::string out;
    while (i < json.size()) {
        const char c = json[i++];
        if (c == '"') {
            break;
        }
        if (c == '\\' && i < json.size()) {
            out += json[i++];
        } else {
            out += c;
        }
    }
    return out;
}

int64_t ReadJsonInt64(const std::string& json, const std::string& key) {
    const std::string token = "\"" + key + "\":";
    const size_t pos = json.find(token);
    if (pos == std::string::npos) {
        return 0;
    }
    size_t i = pos + token.size();
    while (i < json.size() && (json[i] == ' ' || json[i] == '\t')) {
        ++i;
    }
    return _strtoi64(json.c_str() + i, nullptr, 10);
}

bool ReadJsonBool(const std::string& json, const std::string& key, bool defaultValue) {
    const std::string token = "\"" + key + "\":";
    const size_t pos = json.find(token);
    if (pos == std::string::npos) {
        return defaultValue;
    }
    const size_t valueStart = pos + token.size();
    if (json.compare(valueStart, 4, "true") == 0) {
        return true;
    }
    if (json.compare(valueStart, 5, "false") == 0) {
        return false;
    }
    return defaultValue;
}

size_t FindMatchingBrace(const std::string& json, size_t openPos) {
    int depth = 0;
    for (size_t i = openPos; i < json.size(); ++i) {
        if (json[i] == '{') {
            ++depth;
        } else if (json[i] == '}') {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::string::npos;
}

size_t FindMatchingBracket(const std::string& json, size_t openPos) {
    int depth = 0;
    for (size_t i = openPos; i < json.size(); ++i) {
        if (json[i] == '[') {
            ++depth;
        } else if (json[i] == ']') {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return std::string::npos;
}

std::vector<std::string> ParseJsonStringArray(const std::string& objectJson, const std::string& key) {
    std::vector<std::string> out;
    const std::string token = "\"" + key + "\":";
    const size_t pos = objectJson.find(token);
    if (pos == std::string::npos) {
        return out;
    }
    const size_t open = objectJson.find('[', pos);
    if (open == std::string::npos) {
        return out;
    }
    const size_t close = FindMatchingBracket(objectJson, open);
    if (close == std::string::npos) {
        return out;
    }
    size_t i = open + 1;
    while (i < close) {
        while (i < close && (objectJson[i] == ' ' || objectJson[i] == ',' || objectJson[i] == '\n')) {
            ++i;
        }
        if (i >= close || objectJson[i] != '"') {
            break;
        }
        ++i;
        std::string item;
        while (i < close) {
            const char c = objectJson[i++];
            if (c == '\\' && i < close) {
                item += objectJson[i++];
            } else if (c == '"') {
                break;
            } else {
                item += c;
            }
        }
        out.push_back(item);
    }
    return out;
}

OverlayColumnSpec ParseOverlayColumn(const std::string& objectJson) {
    OverlayColumnSpec spec{};
    spec.physical = ReadJsonString(objectJson, "physical");
    spec.logical = ReadJsonString(objectJson, "logical");
    if (spec.logical.empty()) {
        spec.logical = spec.physical;
    }
    const std::string type = ReadJsonString(objectJson, "type");
    spec.type = OverlayColumnTypeFromString(type);
    spec.isDatetime = ReadJsonString(objectJson, "semantic") == "datetime";
    spec.expr = ReadJsonString(objectJson, "expr");
    if (spec.expr.empty() && !spec.physical.empty()) {
        spec.expr = EscapeSqlIdentifier(spec.physical);
    }
    return spec;
}

SchemaOverlay ParseOverlay(const std::string& objectJson) {
    SchemaOverlay overlay{};
    overlay.id = ReadJsonString(objectJson, "id");
    overlay.name = ReadJsonString(objectJson, "name");
    overlay.context = OverlayContextFromString(ReadJsonString(objectJson, "context"));
    overlay.isDefault = ReadJsonBool(objectJson, "isDefault", false);
    overlay.viewName = ReadJsonString(objectJson, "viewName");

    const std::string token = "\"columns\":";
    const size_t pos = objectJson.find(token);
    if (pos != std::string::npos) {
        const size_t open = objectJson.find('[', pos);
        const size_t close = open == std::string::npos ? std::string::npos : FindMatchingBracket(objectJson, open);
        if (open != std::string::npos && close != std::string::npos) {
            size_t i = open + 1;
            while (i < close) {
                while (i < close && objectJson[i] != '{') {
                    ++i;
                }
                if (i >= close) {
                    break;
                }
                const size_t end = FindMatchingBrace(objectJson, i);
                if (end == std::string::npos) {
                    break;
                }
                const OverlayColumnSpec col = ParseOverlayColumn(objectJson.substr(i, end - i + 1));
                overlay.columns.push_back(col);
                overlay.columnOrder.push_back(col.logical);
                i = end + 1;
            }
        }
    }
    return overlay;
}

TableAsset ParseTableAsset(const std::string& objectJson, const std::wstring& nwprojPath) {
    TableAsset asset{};
    asset.id = ReadJsonString(objectJson, "id");
    asset.rawDuckdbName = ReadJsonString(objectJson, "rawDuckdbName");
    const std::string kind = ReadJsonString(objectJson, "kind");
    asset.kind = kind == "result"   ? TableKind::Result
                 : kind == "joined" ? TableKind::Joined
                                    : TableKind::Source;
    asset.joinRelationshipId = ReadJsonString(objectJson, "joinRelationshipId");
    asset.displayName = ReadJsonString(objectJson, "displayName");
    asset.rowCount = static_cast<size_t>(ReadJsonInt64(objectJson, "rowCount"));
    asset.physicalColumns = ParseJsonStringArray(objectJson, "physicalColumns");
    asset.displayHeaders = asset.physicalColumns;
    asset.sqlColumnNames.clear();
    for (size_t i = 0; i < asset.physicalColumns.size(); ++i) {
        asset.sqlColumnNames.push_back(MakeSqlColumnName(asset.physicalColumns[i], i));
    }

    const std::string originToken = "\"origin\":";
    const size_t originPos = objectJson.find(originToken);
    if (originPos != std::string::npos) {
        const size_t originOpen = objectJson.find('{', originPos);
        const size_t originClose =
            originOpen == std::string::npos ? std::string::npos : FindMatchingBrace(objectJson, originOpen);
        if (originOpen != std::string::npos && originClose != std::string::npos) {
            const std::string originJson = objectJson.substr(originOpen, originClose - originOpen + 1);
            const std::string originType = ReadJsonString(originJson, "type");
            if (originType == "file") {
                asset.hasFileOrigin = true;
                asset.fileOrigin.relativePath = Utf8ToWide(ReadJsonString(originJson, "relativePath"));
                asset.fileOrigin.sheet = Utf8ToWide(ReadJsonString(originJson, "sheet"));
                asset.fileOrigin.format = ReadJsonString(originJson, "format");
                asset.fileOrigin.sourceMtime = ReadJsonInt64(originJson, "sourceMtime");
                asset.fileOrigin.absolutePath =
                    (std::filesystem::path(nwprojPath).parent_path() / asset.fileOrigin.relativePath).wstring();
            } else if (originType == "computed") {
                asset.hasComputedOrigin = true;
                asset.computedOrigin.sql = ReadJsonString(originJson, "sql");
                asset.computedOrigin.parentTableId = ReadJsonString(originJson, "parentTableId");
            }
        }
    }

    const std::string overlayToken = "\"overlays\":";
    const size_t overlayPos = objectJson.find(overlayToken);
    if (overlayPos != std::string::npos) {
        const size_t open = objectJson.find('[', overlayPos);
        const size_t close = open == std::string::npos ? std::string::npos : FindMatchingBracket(objectJson, open);
        if (open != std::string::npos && close != std::string::npos) {
            size_t i = open + 1;
            while (i < close) {
                while (i < close && objectJson[i] != '{') {
                    ++i;
                }
                if (i >= close) {
                    break;
                }
                const size_t end = FindMatchingBrace(objectJson, i);
                if (end == std::string::npos) {
                    break;
                }
                asset.overlays.push_back(ParseOverlay(objectJson.substr(i, end - i + 1)));
                i = end + 1;
            }
        }
    }

    return asset;
}

Relationship ParseRelationship(const std::string& objectJson) {
    Relationship rel{};
    rel.id = ReadJsonString(objectJson, "id");
    const std::string kind = ReadJsonString(objectJson, "kind");
    if (kind == "join_on") {
        rel.kind = RelationshipKind::JoinOn;
    } else if (kind == "row_map") {
        rel.kind = RelationshipKind::RowMap;
    } else {
        rel.kind = RelationshipKind::DerivedFrom;
    }
    rel.fromTableId = ReadJsonString(objectJson, "from");
    rel.toTableId = ReadJsonString(objectJson, "to");
    rel.fromOverlayId = ReadJsonString(objectJson, "fromOverlayId");
    rel.toOverlayId = ReadJsonString(objectJson, "toOverlayId");
    rel.payloadJson = ReadJsonString(objectJson, "payloadJson");
    return rel;
}

void WriteOverlayJson(std::ostringstream& ss, const SchemaOverlay& overlay) {
    ss << "{\"id\":\"" << EscapeJson(overlay.id) << "\",\"name\":\"" << EscapeJson(overlay.name) << "\",\"context\":\""
       << OverlayContextToString(overlay.context) << "\",\"isDefault\":" << (overlay.isDefault ? "true" : "false")
       << ",\"viewName\":\"" << EscapeJson(overlay.viewName) << "\",\"columns\":[";
    for (size_t i = 0; i < overlay.columns.size(); ++i) {
        if (i > 0) {
            ss << ",";
        }
        const auto& col = overlay.columns[i];
        ss << "{\"physical\":\"" << EscapeJson(col.physical) << "\",\"logical\":\"" << EscapeJson(col.logical)
           << "\",\"type\":\"" << (col.type == OverlayColumnType::F64   ? "f64"
                                   : col.type == OverlayColumnType::I32 ? "i32"
                                                                        : "utf8")
           << "\",\"semantic\":\"" << (col.isDatetime ? "datetime" : "") << "\",\"expr\":\"" << EscapeJson(col.expr)
           << "\"}";
    }
    ss << "]}";
}

} // namespace

bool SaveProjectFile(const DataCatalog& catalog, const std::wstring& nwprojPath) {
    std::ostringstream ss;
    ss << "{\n  \"version\": 1,\n";
    ss << "  \"duckdbFile\": \""
       << EscapeJson(WideToUtf8(std::filesystem::path(nwprojPath).replace_extension(L".duckdb").filename().wstring()))
       << "\",\n";
    ss << "  \"activeTableId\": \"" << EscapeJson(catalog.ActiveTableId()) << "\",\n";
    ss << "  \"activeOverlayId\": \"" << EscapeJson(catalog.ActiveOverlayId()) << "\",\n";
    ss << "  \"tables\": [\n";

    for (size_t t = 0; t < catalog.Tables().size(); ++t) {
        const auto& table = catalog.Tables()[t];
        if (t > 0) {
            ss << ",\n";
        }
        ss << "    {\n";
        ss << "      \"id\": \"" << EscapeJson(table.id) << "\",\n";
        ss << "      \"rawDuckdbName\": \"" << EscapeJson(table.rawDuckdbName) << "\",\n";
        ss << "      \"kind\": \""
           << (table.kind == TableKind::Source   ? "source"
               : table.kind == TableKind::Joined ? "joined"
                                                 : "result")
           << "\",\n";
        if (!table.joinRelationshipId.empty()) {
            ss << "      \"joinRelationshipId\": \"" << EscapeJson(table.joinRelationshipId) << "\",\n";
        }
        ss << "      \"displayName\": \"" << EscapeJson(table.displayName) << "\",\n";
        ss << "      \"rowCount\": " << table.rowCount << ",\n";
        ss << "      \"overlayNeedsReview\": " << (table.overlayNeedsReview ? "true" : "false") << ",\n";
        if (table.hasFileOrigin) {
            ss << "      \"origin\": {\"type\":\"file\",\"relativePath\":\""
               << EscapeJson(WideToUtf8(table.fileOrigin.relativePath)) << "\",\"sheet\":\""
               << EscapeJson(WideToUtf8(table.fileOrigin.sheet)) << "\",\"format\":\""
               << EscapeJson(table.fileOrigin.format) << "\",\"sourceMtime\":" << table.fileOrigin.sourceMtime
               << "},\n";
        } else if (table.hasComputedOrigin) {
            ss << "      \"origin\": {\"type\":\"computed\",\"sql\":\"" << EscapeJson(table.computedOrigin.sql)
               << "\",\"parentTableId\":\"" << EscapeJson(table.computedOrigin.parentTableId) << "\"},\n";
        }
        ss << "      \"physicalColumns\": [";
        for (size_t i = 0; i < table.physicalColumns.size(); ++i) {
            if (i > 0) {
                ss << ",";
            }
            ss << "\"" << EscapeJson(table.physicalColumns[i]) << "\"";
        }
        ss << "],\n      \"overlays\": [";
        for (size_t i = 0; i < table.overlays.size(); ++i) {
            if (i > 0) {
                ss << ",";
            }
            WriteOverlayJson(ss, table.overlays[i]);
        }
        ss << "]\n    }";
    }

    ss << "\n  ],\n  \"relationships\": [\n";
    for (size_t r = 0; r < catalog.Relationships().size(); ++r) {
        const auto& rel = catalog.Relationships()[r];
        if (r > 0) {
            ss << ",\n";
        }
        ss << "    {\"id\":\"" << EscapeJson(rel.id) << "\",\"kind\":\""
           << (rel.kind == RelationshipKind::JoinOn       ? "join_on"
               : rel.kind == RelationshipKind::DerivedFrom ? "derived_from"
                                                           : "row_map")
           << "\",\"from\":\"" << EscapeJson(rel.fromTableId) << "\",\"to\":\"" << EscapeJson(rel.toTableId)
           << "\",\"fromOverlayId\":\"" << EscapeJson(rel.fromOverlayId) << "\",\"toOverlayId\":\""
           << EscapeJson(rel.toOverlayId) << "\",\"payloadJson\":\"" << EscapeJson(rel.payloadJson) << "\"}";
    }
    ss << "\n  ]\n}\n";

    std::ofstream out(std::filesystem::path(nwprojPath), std::ios::binary);
    if (!out) {
        return false;
    }
    const std::string payload = ss.str();
    out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    return static_cast<bool>(out);
}

bool LoadProjectFile(DataCatalog& catalog, const std::wstring& nwprojPath, std::wstring& error) {
    std::ifstream in(std::filesystem::path(nwprojPath), std::ios::binary);
    if (!in) {
        error = L"Failed to open project file";
        return false;
    }
    const std::string json((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    std::vector<TableAsset> tables;
    const std::string tablesToken = "\"tables\":";
    const size_t tablesPos = json.find(tablesToken);
    if (tablesPos != std::string::npos) {
        const size_t open = json.find('[', tablesPos);
        const size_t close = open == std::string::npos ? std::string::npos : FindMatchingBracket(json, open);
        if (open != std::string::npos && close != std::string::npos) {
            size_t i = open + 1;
            while (i < close) {
                while (i < close && json[i] != '{') {
                    ++i;
                }
                if (i >= close) {
                    break;
                }
                const size_t end = FindMatchingBrace(json, i);
                if (end == std::string::npos) {
                    break;
                }
                TableAsset asset = ParseTableAsset(json.substr(i, end - i + 1), nwprojPath);
                asset.overlayNeedsReview = ReadJsonBool(json.substr(i, end - i + 1), "overlayNeedsReview", false);
                if (!asset.id.empty()) {
                    tables.push_back(std::move(asset));
                }
                i = end + 1;
            }
        }
    }

    std::vector<Relationship> relationships;
    const std::string relToken = "\"relationships\":";
    const size_t relPos = json.find(relToken);
    if (relPos != std::string::npos) {
        const size_t open = json.find('[', relPos);
        const size_t close = open == std::string::npos ? std::string::npos : FindMatchingBracket(json, open);
        if (open != std::string::npos && close != std::string::npos) {
            size_t i = open + 1;
            while (i < close) {
                while (i < close && json[i] != '{') {
                    ++i;
                }
                if (i >= close) {
                    break;
                }
                const size_t end = FindMatchingBrace(json, i);
                if (end == std::string::npos) {
                    break;
                }
                Relationship rel = ParseRelationship(json.substr(i, end - i + 1));
                if (!rel.id.empty()) {
                    relationships.push_back(std::move(rel));
                }
                i = end + 1;
            }
        }
    }

    catalog.ReplaceProjectState(std::move(tables), std::move(relationships), ReadJsonString(json, "activeTableId"),
                                ReadJsonString(json, "activeOverlayId"));
    error.clear();
    return true;
}
