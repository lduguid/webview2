#include "DataCatalog.h"

#include "DefaultOverlayBuilder.h"
#include "DelimitedImporter.h"
#include "ProjectModel.h"
#include "XlsxImporter.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>

#include <objbase.h>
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

std::string SanitizeHeader(const std::string& raw, size_t index) {
    if (raw.empty()) {
        return "column_" + std::to_string(index + 1);
    }
    return raw;
}

RawImportData NormalizeRawImport(const RawImportData& input) {
    if (input.headers.empty() || input.rows.empty()) {
        throw std::runtime_error("Import has no data rows");
    }

    RawImportData data;
    const size_t columnCount = (std::max)(input.headers.size(), input.rows.front().size());
    data.headers.reserve(columnCount);
    for (size_t col = 0; col < columnCount; ++col) {
        const std::string header = col < input.headers.size() ? input.headers[col] : std::string{};
        data.headers.push_back(SanitizeHeader(header, col));
    }

    data.rows.reserve(input.rows.size());
    for (const auto& row : input.rows) {
        std::vector<std::string> normalized(columnCount);
        for (size_t col = 0; col < columnCount; ++col) {
            normalized[col] = col < row.size() ? row[col] : std::string{};
        }
        data.rows.push_back(std::move(normalized));
    }
    return data;
}

uint32_t MixSeed(size_t index) {
    return static_cast<uint32_t>(index * 2654435761u + 1013904223u);
}

double NextUnit(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return static_cast<double>(state & 0xFFFFu) / 65535.0;
}

std::vector<std::pair<std::string, std::string>> ParseJoinColumnPairs(const std::string& payloadJson) {
    std::vector<std::pair<std::string, std::string>> pairs;
    const std::string token = "\"columns\":";
    const size_t pos = payloadJson.find(token);
    if (pos == std::string::npos) {
        return pairs;
    }
    const size_t open = payloadJson.find('[', pos);
    if (open == std::string::npos) {
        return pairs;
    }
    size_t i = open + 1;
    while (i < payloadJson.size()) {
        while (i < payloadJson.size() && (payloadJson[i] == ' ' || payloadJson[i] == ',')) {
            ++i;
        }
        if (i >= payloadJson.size() || payloadJson[i] != '[') {
            break;
        }
        ++i;
        auto readString = [&]() -> std::string {
            while (i < payloadJson.size() && payloadJson[i] != '"') {
                ++i;
            }
            if (i >= payloadJson.size()) {
                return {};
            }
            ++i;
            std::string out;
            while (i < payloadJson.size()) {
                const char c = payloadJson[i++];
                if (c == '\\' && i < payloadJson.size()) {
                    out += payloadJson[i++];
                } else if (c == '"') {
                    break;
                } else {
                    out += c;
                }
            }
            return out;
        };
        const std::string left = readString();
        const std::string right = readString();
        if (!left.empty() && !right.empty()) {
            pairs.emplace_back(left, right);
        }
        while (i < payloadJson.size() && payloadJson[i] != ']') {
            ++i;
        }
        if (i < payloadJson.size()) {
            ++i;
        }
    }
    return pairs;
}

bool PhysicalColumnsMatch(const std::vector<std::string>& saved, const std::vector<std::string>& imported) {
    if (saved.size() != imported.size()) {
        return false;
    }
    for (size_t i = 0; i < saved.size(); ++i) {
        if (saved[i] != imported[i]) {
            return false;
        }
    }
    return true;
}

std::string OverlaySpecToJson(const SchemaOverlay& overlay) {
    std::ostringstream ss;
    ss << "{\"columns\":[";
    for (size_t i = 0; i < overlay.columns.size(); ++i) {
        if (i > 0) {
            ss << ",";
        }
        const auto& col = overlay.columns[i];
        ss << "{\"physical\":\"" << col.physical << "\",\"logical\":\"" << col.logical << "\",\"type\":\""
           << (col.type == OverlayColumnType::F64   ? "f64"
               : col.type == OverlayColumnType::I32 ? "i32"
                                                    : "utf8")
           << "\",\"semantic\":\"" << (col.isDatetime ? "datetime" : "") << "\",\"expr\":\"" << col.expr << "\"}";
    }
    ss << "]}";
    return ss.str();
}

std::string EscapeJsonPayload(const std::string& text) {
    std::string out;
    for (char c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        out += c;
    }
    return out;
}

std::string ReadJsonStringField(const std::string& json, const char* key) {
    const std::string token = std::string("\"") + key + "\":\"";
    const size_t pos = json.find(token);
    if (pos == std::string::npos) {
        return {};
    }
    size_t i = pos + token.size();
    std::string out;
    while (i < json.size()) {
        const char c = json[i++];
        if (c == '\\' && i < json.size()) {
            out += json[i++];
        } else if (c == '"') {
            break;
        } else {
            out += c;
        }
    }
    return out;
}

bool ColumnNameMatches(const std::string& left, const std::string& right) {
    return left == right;
}

std::string ResolveResultJoinColumn(const TableAsset& result, const std::string& name) {
    for (size_t i = 0; i < result.displayHeaders.size(); ++i) {
        if (ColumnNameMatches(result.displayHeaders[i], name) ||
            (i < result.sqlColumnNames.size() && ColumnNameMatches(result.sqlColumnNames[i], name))) {
            return result.displayHeaders[i];
        }
    }
    return name;
}

std::string ResolveSourceJoinColumn(const TableAsset& source, const std::string& name) {
    for (size_t i = 0; i < source.displayHeaders.size(); ++i) {
        if (ColumnNameMatches(source.displayHeaders[i], name) ||
            (i < source.sqlColumnNames.size() && ColumnNameMatches(source.sqlColumnNames[i], name))) {
            return source.displayHeaders[i];
        }
    }
    return name;
}

std::string ResolveOverlayLogicalColumn(const SchemaOverlay& overlay, const std::string& name) {
    for (const auto& col : overlay.columns) {
        if (ColumnNameMatches(col.logical, name) || ColumnNameMatches(col.physical, name)) {
            return col.logical;
        }
    }
    return name;
}

} // namespace

std::string DataCatalog::JoinStrategyToString(JoinStrategy strategy) {
    switch (strategy) {
    case JoinStrategy::SourceRowId:
        return "source_row_id";
    case JoinStrategy::RowIndex:
        return "row_index";
    case JoinStrategy::ColumnMatch:
    default:
        return "column_match";
    }
}

JoinStrategy DataCatalog::JoinStrategyFromString(const std::string& strategy) {
    if (strategy == "source_row_id") {
        return JoinStrategy::SourceRowId;
    }
    if (strategy == "row_index") {
        return JoinStrategy::RowIndex;
    }
    return JoinStrategy::ColumnMatch;
}

JoinSpec DataCatalog::ParseJoinSpec(const std::string& payloadJson) {
    JoinSpec spec{};
    const std::string strategy = ReadJsonStringField(payloadJson, "strategy");
    if (strategy.empty()) {
        spec.strategy = JoinStrategy::ColumnMatch;
        spec.columns = ParseJoinColumnPairs(payloadJson);
        return spec;
    }
    spec.strategy = JoinStrategyFromString(strategy);
    if (spec.strategy == JoinStrategy::ColumnMatch) {
        spec.columns = ParseJoinColumnPairs(payloadJson);
    } else if (spec.strategy == JoinStrategy::SourceRowId) {
        spec.resultColumn = ReadJsonStringField(payloadJson, "resultColumn");
        spec.sourceColumn = ReadJsonStringField(payloadJson, "sourceColumn");
        if (spec.sourceColumn.empty()) {
            spec.sourceColumn = "_row_id";
        }
    }
    return spec;
}

std::string DataCatalog::JoinSpecToPayloadJson(const JoinSpec& spec) {
    std::ostringstream ss;
    ss << "{\"strategy\":\"" << JoinStrategyToString(spec.strategy) << "\"";
    if (spec.strategy == JoinStrategy::ColumnMatch) {
        ss << ",\"columns\":[";
        for (size_t i = 0; i < spec.columns.size(); ++i) {
            if (i > 0) {
                ss << ",";
            }
            ss << "[\"" << EscapeJsonPayload(spec.columns[i].first) << "\",\""
               << EscapeJsonPayload(spec.columns[i].second) << "\"]";
        }
        ss << "]";
    } else if (spec.strategy == JoinStrategy::SourceRowId) {
        ss << ",\"resultColumn\":\"" << EscapeJsonPayload(spec.resultColumn) << "\"";
        ss << ",\"sourceColumn\":\"" << EscapeJsonPayload(spec.sourceColumn) << "\"";
    }
    ss << "}";
    return ss.str();
}

DataCatalog::DataCatalog() {
    OpenInMemoryProject();
}

void DataCatalog::OpenInMemoryProject() {
    m_store.OpenInMemory();
    m_tables.clear();
    m_relationships.clear();
    m_activeTableId.clear();
    m_activeOverlayId.clear();
    m_projectPath.clear();
    m_duckdbPath.clear();
    m_projectOpen = true;
}

std::string DataCatalog::GenerateId() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) {
        static std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<uint32_t> dist;
        std::ostringstream ss;
        ss << std::hex << dist(rng) << dist(rng);
        return ss.str();
    }

    std::ostringstream ss;
    ss << std::hex << guid.Data1 << guid.Data2 << guid.Data3;
    for (int i = 0; i < 8; ++i) {
        ss << static_cast<int>(guid.Data4[i]);
    }
    return ss.str();
}

std::string DataCatalog::RawTableName(const std::string& id) const {
    const std::string token = id.size() <= 8 ? id : id.substr(0, 8);
    return "t_" + token + "_raw";
}

int64_t DataCatalog::FileMtime(const std::wstring& path) const {
    try {
        const auto ftime = std::filesystem::last_write_time(path);
        return std::chrono::duration_cast<std::chrono::seconds>(ftime.time_since_epoch()).count();
    } catch (...) {
        return 0;
    }
}

std::wstring DataCatalog::RelativePath(const std::wstring& nwprojPath, const std::wstring& absolutePath) const {
    try {
        return std::filesystem::relative(absolutePath, std::filesystem::path(nwprojPath).parent_path()).wstring();
    } catch (...) {
        return absolutePath;
    }
}

std::wstring DataCatalog::AbsolutePath(const std::wstring& nwprojPath, const std::wstring& relativePath) const {
    return (std::filesystem::path(nwprojPath).parent_path() / relativePath).wstring();
}

std::string DataCatalog::InferFormat(const std::wstring& path) const {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    for (wchar_t& c : ext) {
        if (c >= L'A' && c <= L'Z') {
            c = static_cast<wchar_t>(c - L'A' + L'a');
        }
    }
    if (ext == L".xlsx") {
        return "xlsx";
    }
    if (ext == L".csv") {
        return "csv";
    }
    return "delimited";
}

void DataCatalog::InstallOverlays(TableAsset& asset, const std::vector<std::vector<std::string>>& sampleRows) {
    SchemaOverlay defaultOverlay =
        BuildDefaultOverlay(asset.id, asset.sqlColumnNames, asset.displayHeaders, sampleRows);
    SchemaOverlay chartOverlay = BuildChartOverlay(defaultOverlay, asset.id);
    SchemaOverlay rawOverlay = BuildRawTextOverlay(asset.id, asset.sqlColumnNames, asset.displayHeaders);
    asset.overlays = {defaultOverlay, chartOverlay, rawOverlay};
    RebuildOverlayViews(asset);
}

void DataCatalog::RebuildOverlayViews(TableAsset& asset) {
    for (auto& overlay : asset.overlays) {
        for (auto& col : overlay.columns) {
            if (col.type == OverlayColumnType::F64) {
                col.expr = BuildOverlayF64Expr(col.physical, col.isDatetime);
            }
        }
        m_store.CreateOrReplaceView(overlay.viewName, BuildOverlayViewSql(asset.rawDuckdbName, overlay));
    }
}

TableAsset& DataCatalog::RegisterImportedTable(const RawImportData& input, TableKind kind,
                                               const std::string& displayName, const FileOrigin* fileOrigin,
                                               const ComputedOrigin* computedOrigin) {
    const RawImportData data = NormalizeRawImport(input);

    TableAsset asset{};
    asset.id = GenerateId();
    asset.rawDuckdbName = RawTableName(asset.id);
    asset.kind = kind;
    asset.displayName = displayName;
    asset.displayHeaders = data.headers;
    asset.physicalColumns = data.headers;
    asset.sqlColumnNames.reserve(data.headers.size());
    for (size_t i = 0; i < data.headers.size(); ++i) {
        asset.sqlColumnNames.push_back(MakeSqlColumnName(data.headers[i], i));
    }

    if (fileOrigin) {
        asset.fileOrigin = *fileOrigin;
        asset.hasFileOrigin = true;
    }
    if (computedOrigin) {
        asset.computedOrigin = *computedOrigin;
        asset.hasComputedOrigin = true;
    }

    m_store.CreateRawTable(asset.rawDuckdbName, asset.sqlColumnNames);
    m_store.InsertRawRows(asset.rawDuckdbName, asset.sqlColumnNames, data.rows);
    asset.rowCount = data.rows.size();
    InstallOverlays(asset, data.rows);
    m_tables.push_back(asset);
    SetActiveTable(asset.id, "ov_default");
    SyncMetaToStore();
    return m_tables.back();
}

TableAsset& DataCatalog::ImportSource(const RawImportData& data, const std::wstring& path,
                                      const std::wstring& sheet) {
    FileOrigin origin{};
    origin.absolutePath = path;
    origin.sheet = sheet;
    origin.format = InferFormat(path);
    origin.sourceMtime = FileMtime(path);
    origin.relativePath = m_projectPath.empty() ? path : RelativePath(m_projectPath, path);

    std::string displayName = WideToUtf8(std::filesystem::path(path).stem().wstring());
    if (!sheet.empty()) {
        displayName += " · " + WideToUtf8(sheet);
    }
    return RegisterImportedTable(data, TableKind::Source, displayName, &origin, nullptr);
}

TableAsset& DataCatalog::ImportResultFile(const RawImportData& data, const std::wstring& path) {
    FileOrigin origin{};
    origin.absolutePath = path;
    origin.format = InferFormat(path);
    origin.sourceMtime = FileMtime(path);
    origin.relativePath = m_projectPath.empty() ? path : RelativePath(m_projectPath, path);

    const std::string displayName = WideToUtf8(std::filesystem::path(path).stem().wstring()) + " (result)";
    TableAsset& asset = RegisterImportedTable(data, TableKind::Result, displayName, &origin, nullptr);
    return asset;
}

Relationship* DataCatalog::FindJoinOnRelationship(const std::string& resultTableId, const std::string& sourceTableId) {
    for (auto& rel : m_relationships) {
        if (rel.kind == RelationshipKind::JoinOn && rel.fromTableId == resultTableId &&
            rel.toTableId == sourceTableId) {
            return &rel;
        }
    }
    return nullptr;
}

void DataCatalog::EnsureJoinOverlay(TableAsset& result, const TableAsset& source, const JoinSpec& spec) {
    SchemaOverlay* existing = nullptr;
    for (auto& overlay : result.overlays) {
        if (overlay.id == "ov_join") {
            existing = &overlay;
            break;
        }
    }

    SchemaOverlay joinOverlay =
        existing ? *existing : MakeOverlaySkeleton(result.id, "join", OverlayContext::Join, "Join", false);
    joinOverlay.columns.clear();
    joinOverlay.columnOrder.clear();

    for (size_t i = 0; i < result.sqlColumnNames.size(); ++i) {
        OverlayColumnSpec colSpec{};
        colSpec.physical = result.sqlColumnNames[i];
        colSpec.logical = result.displayHeaders[i];
        colSpec.type = OverlayColumnType::Utf8;
        colSpec.expr = EscapeSqlIdentifier(colSpec.physical);
        joinOverlay.columns.push_back(colSpec);
        joinOverlay.columnOrder.push_back(colSpec.logical);
    }

    if (existing) {
        *existing = joinOverlay;
    } else {
        result.overlays.push_back(joinOverlay);
    }
    RebuildOverlayViews(result);
}

std::string DataCatalog::BuildJoinedSelectSql(const Relationship& relationship) const {
    const TableAsset* result = FindTable(relationship.fromTableId);
    const TableAsset* source = FindTable(relationship.toTableId);
    if (!result || !source) {
        throw std::runtime_error("Joined tables not found");
    }
    const SchemaOverlay* resultOverlay = ResolveOverlay(*result, "ov_default", "default");
    const SchemaOverlay* sourceOverlay = ResolveOverlay(*source, "ov_default", "default");
    if (!resultOverlay || !sourceOverlay) {
        throw std::runtime_error("Default overlays not found");
    }

    const JoinSpec spec = ParseJoinSpec(relationship.payloadJson);

    std::vector<std::string> usedNames;
    const auto uniqueName = [&usedNames](const std::string& base) {
        std::string name = base;
        int suffix = 2;
        while (std::find(usedNames.begin(), usedNames.end(), name) != usedNames.end()) {
            name = base + " (" + std::to_string(suffix++) + ")";
        }
        usedNames.push_back(name);
        return name;
    };

    std::ostringstream sel;
    sel << "SELECT r._row_id AS \"_row_id\"";
    for (const auto& col : resultOverlay->columns) {
        sel << ", r." << EscapeSqlIdentifier(col.logical) << " AS "
            << EscapeSqlIdentifier(uniqueName(col.logical));
    }
    for (const auto& col : sourceOverlay->columns) {
        std::string alias = col.logical;
        if (std::find(usedNames.begin(), usedNames.end(), alias) != usedNames.end()) {
            alias += " (source)";
        }
        sel << ", s." << EscapeSqlIdentifier(col.logical) << " AS "
            << EscapeSqlIdentifier(uniqueName(alias));
    }

    std::ostringstream sql;
    if (spec.strategy == JoinStrategy::RowIndex) {
        sql << sel.str() << " FROM (SELECT *, ROW_NUMBER() OVER (ORDER BY _row_id) AS __join_idx FROM "
            << EscapeSqlIdentifier(resultOverlay->viewName)
            << ") r LEFT JOIN (SELECT *, ROW_NUMBER() OVER (ORDER BY _row_id) AS __join_idx FROM "
            << EscapeSqlIdentifier(sourceOverlay->viewName) << ") s ON r.__join_idx = s.__join_idx"
            << " ORDER BY r._row_id";
        return sql.str();
    }

    sql << sel.str() << " FROM " << EscapeSqlIdentifier(resultOverlay->viewName) << " r LEFT JOIN "
        << EscapeSqlIdentifier(sourceOverlay->viewName) << " s ON ";
    if (spec.strategy == JoinStrategy::SourceRowId) {
        const std::string resultCol =
            ResolveOverlayLogicalColumn(*resultOverlay, ResolveResultJoinColumn(*result, spec.resultColumn));
        sql << "TRY_CAST(r." << EscapeSqlIdentifier(resultCol) << " AS BIGINT) = s._row_id";
    } else {
        if (spec.columns.empty()) {
            throw std::runtime_error("Join columns not configured");
        }
        bool firstPair = true;
        for (const auto& pair : spec.columns) {
            if (!firstPair) {
                sql << " AND ";
            }
            firstPair = false;
            const std::string resultCol = ResolveOverlayLogicalColumn(
                *resultOverlay, ResolveResultJoinColumn(*result, pair.first));
            const std::string sourceCol = ResolveOverlayLogicalColumn(
                *sourceOverlay, ResolveSourceJoinColumn(*source, pair.second));
            sql << "CAST(r." << EscapeSqlIdentifier(resultCol) << " AS VARCHAR) = CAST(s."
                << EscapeSqlIdentifier(sourceCol) << " AS VARCHAR)";
        }
    }
    sql << " ORDER BY r._row_id";
    return sql.str();
}

void DataCatalog::RefreshJoinedTableData(TableAsset& joined, const Relationship& relationship) {
    const std::string sql = BuildJoinedSelectSql(relationship);
    m_store.DropTableIfExists(joined.rawDuckdbName);
    m_store.Exec("CREATE TABLE " + EscapeSqlIdentifier(joined.rawDuckdbName) + " AS " + sql);
    m_store.EnsureRowIdColumn(joined.rawDuckdbName);
    joined.computedOrigin.sql = sql;
    joined.rowCount = static_cast<size_t>(
        m_store.QueryScalarInt64("SELECT COUNT(*) FROM " + EscapeSqlIdentifier(joined.rawDuckdbName)));
    joined.sqlColumnNames = m_store.ListTableColumns(joined.rawDuckdbName);
    joined.displayHeaders = joined.sqlColumnNames;
    joined.physicalColumns = joined.sqlColumnNames;
    const std::vector<std::vector<std::string>> sampleRows =
        m_store.SampleTableRows(joined.rawDuckdbName, joined.sqlColumnNames, 100);
    InstallOverlays(joined, sampleRows);
    joined.stale = false;
}

TableAsset* DataCatalog::FindJoinedTableForRelationship(const std::string& relationshipId) {
    for (auto& table : m_tables) {
        if (table.kind == TableKind::Joined && table.joinRelationshipId == relationshipId) {
            return &table;
        }
    }
    return nullptr;
}

TableAsset& DataCatalog::EnsureJoinedTable(const std::string& relationshipId) {
    const Relationship* relationship = nullptr;
    for (const auto& rel : m_relationships) {
        if (rel.id == relationshipId) {
            relationship = &rel;
            break;
        }
    }
    if (!relationship || relationship->kind != RelationshipKind::JoinOn) {
        throw std::runtime_error("Join relationship not found");
    }

    if (TableAsset* existing = FindJoinedTableForRelationship(relationshipId)) {
        RefreshJoinedTableData(*existing, *relationship);
        SyncMetaToStore();
        return *existing;
    }

    const TableAsset* result = FindTable(relationship->fromTableId);
    const TableAsset* source = FindTable(relationship->toTableId);
    if (!result || !source) {
        throw std::runtime_error("Joined tables not found");
    }

    TableAsset asset{};
    asset.id = GenerateId();
    asset.rawDuckdbName = RawTableName(asset.id);
    asset.kind = TableKind::Joined;
    asset.displayName = result->displayName + " \xE2\x8B\x88 " + source->displayName;
    asset.hasComputedOrigin = true;
    asset.computedOrigin.parentTableId = relationship->fromTableId;
    asset.joinRelationshipId = relationshipId;
    RefreshJoinedTableData(asset, *relationship);
    m_tables.push_back(std::move(asset));
    SyncMetaToStore();
    return m_tables.back();
}

void DataCatalog::DropJoinedTablesForRelationship(const std::string& relationshipId) {
    for (auto it = m_tables.begin(); it != m_tables.end();) {
        if (it->kind == TableKind::Joined && it->joinRelationshipId == relationshipId) {
            for (const auto& overlay : it->overlays) {
                m_store.Exec("DROP VIEW IF EXISTS " + EscapeSqlIdentifier(overlay.viewName));
            }
            m_store.DropTableIfExists(it->rawDuckdbName);
            it = m_tables.erase(it);
        } else {
            ++it;
        }
    }
    if (!FindTable(m_activeTableId)) {
        m_activeTableId = m_tables.empty() ? std::string{} : m_tables.front().id;
        m_activeOverlayId = "ov_default";
    }
}

void DataCatalog::RemoveJoinOverlayIfUnused(TableAsset& result) {
    for (const auto& rel : m_relationships) {
        if (rel.kind == RelationshipKind::JoinOn && rel.fromTableId == result.id) {
            return;
        }
    }
    result.overlays.erase(
        std::remove_if(result.overlays.begin(), result.overlays.end(),
                       [](const SchemaOverlay& overlay) { return overlay.id == "ov_join"; }),
        result.overlays.end());
    RebuildOverlayViews(result);
}

JoinKeyProposals DataCatalog::ProposeJoinKeys(const std::string& resultTableId,
                                              const std::string& sourceTableId) const {
    JoinKeyProposals out{};
    const TableAsset* result = FindTable(resultTableId);
    const TableAsset* source = FindTable(sourceTableId);
    if (!result || !source || resultTableId == sourceTableId) {
        return out;
    }

    for (const auto& resultHeader : result->displayHeaders) {
        for (const auto& sourceHeader : source->displayHeaders) {
            if (resultHeader != sourceHeader) {
                continue;
            }
            JoinSpec spec{};
            spec.strategy = JoinStrategy::ColumnMatch;
            spec.columns.emplace_back(resultHeader, sourceHeader);
            out.proposals.push_back({spec, 100, "Matching column: " + resultHeader});
            break;
        }
    }

    const auto rowIdLike = [](const std::string& name) {
        return name == "_row_id" || name == "_parent_row_id" || name == "parent_row_id" ||
               name == "_source_row_id";
    };
    for (const auto& header : result->displayHeaders) {
        if (!rowIdLike(header)) {
            continue;
        }
        JoinSpec spec{};
        spec.strategy = JoinStrategy::SourceRowId;
        spec.resultColumn = header;
        spec.sourceColumn = "_row_id";
        out.proposals.push_back({spec, 90, "Result column holds parent row id: " + header});
    }

    if (result->rowCount == source->rowCount && result->rowCount > 0) {
        JoinSpec spec{};
        spec.strategy = JoinStrategy::RowIndex;
        out.proposals.push_back(
            {spec, 10, "Row order (same row count; assumes 1:1 positional alignment)"});
    }

    if (out.proposals.empty() && !result->displayHeaders.empty() && !source->displayHeaders.empty()) {
        JoinSpec spec{};
        spec.strategy = JoinStrategy::ColumnMatch;
        spec.columns.emplace_back(result->displayHeaders.front(), source->displayHeaders.front());
        out.proposals.push_back({spec, 1, "First columns (weak guess)"});
    }

    if (!out.proposals.empty()) {
        out.recommended = out.proposals.front().spec;
    }
    return out;
}

std::string DataCatalog::LinkResultToSource(const std::string& resultTableId, const std::string& sourceTableId,
                                            const JoinSpec& spec, const std::string& toOverlayId) {
    TableAsset* result = FindTable(resultTableId);
    const TableAsset* source = FindTable(sourceTableId);
    if (!result || !source || resultTableId == sourceTableId) {
        throw std::runtime_error("Invalid result/source tables");
    }
    if (spec.strategy == JoinStrategy::ColumnMatch && spec.columns.empty()) {
        throw std::runtime_error("Join columns required");
    }
    if (spec.strategy == JoinStrategy::SourceRowId && spec.resultColumn.empty()) {
        throw std::runtime_error("Result row id column required");
    }

    result->kind = TableKind::Result;
    EnsureJoinOverlay(*result, *source, spec);

    Relationship* existing = FindJoinOnRelationship(resultTableId, sourceTableId);
    if (existing) {
        existing->fromOverlayId = "ov_join";
        existing->toOverlayId = toOverlayId.empty() ? "ov_default" : toOverlayId;
        existing->payloadJson = JoinSpecToPayloadJson(spec);
        EnsureJoinedTable(existing->id);
        SyncMetaToStore();
        return existing->id;
    }

    Relationship relationship{};
    relationship.id = GenerateId();
    relationship.kind = RelationshipKind::JoinOn;
    relationship.fromTableId = resultTableId;
    relationship.toTableId = sourceTableId;
    relationship.fromOverlayId = "ov_join";
    relationship.toOverlayId = toOverlayId.empty() ? "ov_default" : toOverlayId;
    relationship.payloadJson = JoinSpecToPayloadJson(spec);
    AddRelationship(relationship);
    EnsureJoinedTable(relationship.id);
    SyncMetaToStore();
    return relationship.id;
}

bool DataCatalog::UpdateRelationshipJoin(const std::string& relationshipId, const JoinSpec& spec) {
    for (auto& rel : m_relationships) {
        if (rel.id != relationshipId || rel.kind != RelationshipKind::JoinOn) {
            continue;
        }
        TableAsset* result = FindTable(rel.fromTableId);
        const TableAsset* source = FindTable(rel.toTableId);
        if (!result || !source) {
            return false;
        }
        EnsureJoinOverlay(*result, *source, spec);
        rel.payloadJson = JoinSpecToPayloadJson(spec);
        EnsureJoinedTable(rel.id);
        SyncMetaToStore();
        return true;
    }
    return false;
}

bool DataCatalog::UnlinkResultFromSource(const std::string& relationshipId) {
    for (auto it = m_relationships.begin(); it != m_relationships.end(); ++it) {
        if (it->id != relationshipId || it->kind != RelationshipKind::JoinOn) {
            continue;
        }
        const std::string relationshipId = it->id;
        const std::string resultTableId = it->fromTableId;
        m_relationships.erase(it);
        DropJoinedTablesForRelationship(relationshipId);
        if (TableAsset* result = FindTable(resultTableId)) {
            RemoveJoinOverlayIfUnused(*result);
        }
        SyncMetaToStore();
        return true;
    }
    return false;
}

std::vector<const Relationship*> DataCatalog::RelationshipsForTable(const std::string& tableId,
                                                                     const std::string& direction) const {
    std::vector<const Relationship*> out;
    for (const auto& rel : m_relationships) {
        if (direction == "asResult" && rel.fromTableId == tableId) {
            out.push_back(&rel);
        } else if (direction == "asSource" && rel.toTableId == tableId) {
            out.push_back(&rel);
        } else if (direction == "all") {
            if (rel.fromTableId == tableId || rel.toTableId == tableId) {
                out.push_back(&rel);
            }
        }
    }
    return out;
}

TableAsset& DataCatalog::MaterializeResult(const std::string& sql, const std::string& parentTableId,
                                           const std::string& displayName) {
    const TableAsset* parent = FindTable(parentTableId);
    if (!parent) {
        throw std::runtime_error("Parent table not found");
    }
    const SchemaOverlay* parentOverlay = ResolveOverlay(*parent, {}, "default");

    TableAsset asset{};
    asset.id = GenerateId();
    asset.rawDuckdbName = RawTableName(asset.id);
    asset.kind = TableKind::Result;
    asset.displayName = displayName;
    asset.hasComputedOrigin = true;
    asset.computedOrigin.parentTableId = parentTableId;
    asset.computedOrigin.sql = sql;

    m_store.Exec("CREATE TABLE " + EscapeSqlIdentifier(asset.rawDuckdbName) + " AS " + sql);
    m_store.EnsureRowIdColumn(asset.rawDuckdbName);
    asset.rowCount = static_cast<size_t>(
        m_store.QueryScalarInt64("SELECT COUNT(*) FROM " + EscapeSqlIdentifier(asset.rawDuckdbName)));

    asset.sqlColumnNames = m_store.ListTableColumns(asset.rawDuckdbName);
    asset.displayHeaders = asset.sqlColumnNames;
    asset.physicalColumns = asset.sqlColumnNames;
    const std::vector<std::vector<std::string>> sampleRows =
        m_store.SampleTableRows(asset.rawDuckdbName, asset.sqlColumnNames, 100);
    InstallOverlays(asset, sampleRows);

    Relationship relationship{};
    relationship.id = GenerateId();
    relationship.kind = RelationshipKind::DerivedFrom;
    relationship.fromTableId = asset.id;
    relationship.toTableId = parentTableId;
    relationship.fromOverlayId = "ov_default";
    relationship.toOverlayId = parentOverlay ? parentOverlay->id : "ov_default";
    relationship.payloadJson = "{\"sql\":\"" + sql + "\"}";
    AddRelationship(relationship);

    m_tables.push_back(asset);
    SyncMetaToStore();
    return m_tables.back();
}

TableAsset& DataCatalog::LoadDemoTable(size_t rowCount) {
    RawImportData data;
    data.headers = {"timestamp", "value", "category"};
    data.rows.reserve(rowCount);
    const double baseTime = 1704067200000.0;
    for (size_t i = 0; i < rowCount; ++i) {
        uint32_t state = MixSeed(i);
        const double noise = NextUnit(state);
        const double spike = NextUnit(state);
        const double timestamp = baseTime + static_cast<double>(i) * 60000.0;
        const double value = 50.0 + noise * 400.0 + spike * 550.0 + static_cast<double>(i % 97);
        const int32_t category = static_cast<int32_t>(NextUnit(state) * 10.0);
        data.rows.push_back({std::to_string(timestamp), std::to_string(value), std::to_string(category)});
    }
    return RegisterImportedTable(data, TableKind::Source, "Demo Dataset", nullptr, nullptr);
}

const TableAsset* DataCatalog::FindTable(const std::string& id) const {
    for (const auto& table : m_tables) {
        if (table.id == id) {
            return &table;
        }
    }
    return nullptr;
}

TableAsset* DataCatalog::FindTable(const std::string& id) {
    return const_cast<TableAsset*>(static_cast<const DataCatalog*>(this)->FindTable(id));
}

const SchemaOverlay* DataCatalog::FindOverlay(const TableAsset& table, const std::string& overlayId) const {
    for (const auto& overlay : table.overlays) {
        if (overlay.id == overlayId) {
            return &overlay;
        }
    }
    return nullptr;
}

const SchemaOverlay* DataCatalog::ResolveOverlay(const TableAsset& table, const std::string& overlayId,
                                                 const std::string& contextHint) const {
    if (!overlayId.empty()) {
        if (const SchemaOverlay* found = FindOverlay(table, overlayId)) {
            return found;
        }
    }

    if (contextHint == "chart") {
        for (const auto& overlay : table.overlays) {
            if (overlay.context == OverlayContext::Chart) {
                return &overlay;
            }
        }
    }

    for (const auto& overlay : table.overlays) {
        if (overlay.isDefault) {
            return &overlay;
        }
    }
    return table.overlays.empty() ? nullptr : &table.overlays.front();
}

ColumnTable DataCatalog::GetSlice(const std::string& tableId, const std::string& overlayId, size_t offset,
                                  size_t count, std::vector<int64_t>* sourceRowIds) {
    const TableAsset* table = FindTable(tableId);
    if (!table) {
        throw std::runtime_error("Table not found");
    }
    const SchemaOverlay* overlay = ResolveOverlay(*table, overlayId);
    if (!overlay) {
        throw std::runtime_error("Overlay not found");
    }
    if (sourceRowIds) {
        *sourceRowIds = m_store.QueryRowIds(overlay->viewName, offset, count);
    }
    return m_store.QueryOverlayToColumnTable(overlay->viewName, *overlay, offset, count);
}

ColumnTable DataCatalog::GetSliceFiltered(const std::string& tableId, const std::string& overlayId, size_t offset,
                                          size_t count, const GridRowFilter& filter,
                                          std::vector<uint32_t>& sourceRowIndices,
                                          const std::string& filterOverlayId) {
    const TableAsset* table = FindTable(tableId);
    if (!table) {
        throw std::runtime_error("Table not found");
    }
    const SchemaOverlay* overlay = ResolveOverlay(*table, overlayId);
    if (!overlay) {
        throw std::runtime_error("Overlay not found");
    }

    const std::string resolvedFilterOverlay =
        filterOverlayId.empty() ? overlayId : filterOverlayId;
    const SchemaOverlay* filterOverlay = ResolveOverlay(*table, resolvedFilterOverlay);
    if (!filterOverlay) {
        throw std::runtime_error("Filter overlay not found");
    }

    ColumnTable fullForFilter =
        m_store.QueryFullOverlayToColumnTable(filterOverlay->viewName, *filterOverlay);
    ColumnTable fullForDisplay = overlay == filterOverlay
                                     ? fullForFilter
                                     : m_store.QueryFullOverlayToColumnTable(overlay->viewName, *overlay);
    const std::vector<int64_t> filterRowIds = m_store.QueryRowIds(filterOverlay->viewName, 0, 0);
    const std::vector<size_t> indices =
        BuildFilteredRowIndices(fullForFilter, filter, filterRowIds.empty() ? nullptr : &filterRowIds);
    sourceRowIndices.clear();

    ColumnTable sliceTable;
    for (const auto& col : overlay->columns) {
        sliceTable.AddColumn(col.logical, OverlayColumnTypeToColumnType(col.type), col.isDatetime);
    }

    const std::vector<int64_t> allRowIds = m_store.QueryRowIds(overlay->viewName, 0, 0);
    const size_t end = (std::min)(offset + count, indices.size());
    for (size_t i = offset; i < end; ++i) {
        const size_t rowIndex = indices[i];
        if (rowIndex < allRowIds.size()) {
            sourceRowIndices.push_back(static_cast<uint32_t>(allRowIds[rowIndex]));
        }
        for (size_t col = 0; col < overlay->columns.size(); ++col) {
            const auto& spec = overlay->columns[col];
            switch (spec.type) {
            case OverlayColumnType::F64: {
                const auto* values = fullForDisplay.F64Data(col);
                const double v = values && rowIndex < values->size() ? (*values)[rowIndex]
                                                                       : std::numeric_limits<double>::quiet_NaN();
                sliceTable.PushF64(col, v);
                break;
            }
            case OverlayColumnType::I32: {
                const auto* values = fullForDisplay.I32Data(col);
                const int32_t v = values && rowIndex < values->size() ? (*values)[rowIndex] : 0;
                sliceTable.PushI32(col, v);
                break;
            }
            case OverlayColumnType::Utf8:
            default: {
                const auto* offsets = fullForDisplay.Utf8Offsets(col);
                const auto* bytes = fullForDisplay.Utf8Bytes(col);
                std::string text;
                if (offsets && bytes && rowIndex + 1 < offsets->size()) {
                    const size_t start = (*offsets)[rowIndex];
                    const size_t endPos = (*offsets)[rowIndex + 1];
                    text.assign(bytes->data() + start, endPos - start);
                }
                sliceTable.PushUtf8(col, text);
                break;
            }
            }
        }
    }

    return sliceTable;
}

ColumnTable DataCatalog::GetFullTable(const std::string& tableId, const std::string& overlayId) {
    const TableAsset* table = FindTable(tableId);
    if (!table) {
        throw std::runtime_error("Table not found");
    }
    const SchemaOverlay* overlay = ResolveOverlay(*table, overlayId);
    if (!overlay) {
        throw std::runtime_error("Overlay not found");
    }
    return m_store.QueryFullOverlayToColumnTable(overlay->viewName, *overlay);
}

ColumnTable DataCatalog::QueryRelatedRows(const std::string& relationshipId, int64_t sourceRowId, size_t offset,
                                          size_t count) {
    const Relationship* relationship = nullptr;
    for (const auto& rel : m_relationships) {
        if (rel.id == relationshipId) {
            relationship = &rel;
            break;
        }
    }
    if (!relationship || relationship->kind != RelationshipKind::JoinOn) {
        throw std::runtime_error("Relationship not found");
    }

    const TableAsset* resultTable = FindTable(relationship->fromTableId);
    const TableAsset* sourceTable = FindTable(relationship->toTableId);
    if (!resultTable || !sourceTable) {
        throw std::runtime_error("Related table not found");
    }

    const SchemaOverlay* resultOverlay = ResolveOverlay(*resultTable, relationship->fromOverlayId, "join");
    const SchemaOverlay* sourceOverlay = ResolveOverlay(*sourceTable, relationship->toOverlayId, "join");
    if (!resultOverlay || !sourceOverlay) {
        throw std::runtime_error("Join overlay not found");
    }

    const JoinSpec joinSpec = ParseJoinSpec(relationship->payloadJson);

    auto selectList = [&]() {
        std::ostringstream ss;
        ss << "SELECT ";
        for (size_t i = 0; i < resultOverlay->columns.size(); ++i) {
            if (i > 0) {
                ss << ", ";
            }
            ss << EscapeSqlIdentifier(resultOverlay->columns[i].logical);
        }
        return ss.str();
    };

    if (joinSpec.strategy == JoinStrategy::RowIndex) {
        std::ostringstream sql;
        sql << selectList() << " FROM (SELECT *, ROW_NUMBER() OVER (ORDER BY _row_id) - 1 AS __join_idx FROM "
            << EscapeSqlIdentifier(resultOverlay->viewName) << ") r WHERE r.__join_idx = (SELECT ROW_NUMBER() OVER "
               "(ORDER BY _row_id) - 1 FROM "
            << EscapeSqlIdentifier(sourceOverlay->viewName) << " WHERE _row_id = " << sourceRowId
            << ") ORDER BY r._row_id LIMIT " << count << " OFFSET " << offset;
        return m_store.QuerySqlToColumnTable(sql.str(), *resultOverlay);
    }

    if (joinSpec.strategy == JoinStrategy::SourceRowId) {
        const std::string resultCol = ResolveResultJoinColumn(*resultTable, joinSpec.resultColumn);
        std::ostringstream sql;
        sql << selectList() << " FROM " << EscapeSqlIdentifier(resultOverlay->viewName) << " WHERE TRY_CAST("
            << EscapeSqlIdentifier(resultCol) << " AS BIGINT) = " << sourceRowId << " ORDER BY _row_id LIMIT "
            << count << " OFFSET " << offset;
        return m_store.QuerySqlToColumnTable(sql.str(), *resultOverlay);
    }

    if (joinSpec.columns.empty()) {
        throw std::runtime_error("Join columns not configured");
    }

    const auto& pair = joinSpec.columns.front();
    const std::string resultJoinColumn = pair.first;
    const std::string sourceJoinColumn = pair.second;

    std::ostringstream sourceSql;
    sourceSql << "SELECT CAST(" << EscapeSqlIdentifier(sourceJoinColumn) << " AS VARCHAR) FROM "
              << EscapeSqlIdentifier(sourceOverlay->viewName) << " WHERE _row_id = " << sourceRowId;
    const std::string joinValue = m_store.QueryScalarString(sourceSql.str());
    if (joinValue.empty()) {
        return {};
    }

    std::ostringstream filterSql;
    filterSql << selectList() << " FROM " << EscapeSqlIdentifier(resultOverlay->viewName) << " WHERE CAST("
              << EscapeSqlIdentifier(resultJoinColumn) << " AS VARCHAR) = '";
    for (char c : joinValue) {
        if (c == '\'') {
            filterSql << "''";
        } else {
            filterSql << c;
        }
    }
    filterSql << "' ORDER BY _row_id LIMIT " << count << " OFFSET " << offset;

    return m_store.QuerySqlToColumnTable(filterSql.str(), *resultOverlay);
}

ColumnTable DataCatalog::QuerySourceRowsForResultRow(const std::string& relationshipId, int64_t resultRowId,
                                                     size_t offset, size_t count) {
    const Relationship* relationship = nullptr;
    for (const auto& rel : m_relationships) {
        if (rel.id == relationshipId) {
            relationship = &rel;
            break;
        }
    }
    if (!relationship || relationship->kind != RelationshipKind::JoinOn) {
        throw std::runtime_error("Relationship not found");
    }

    const TableAsset* resultTable = FindTable(relationship->fromTableId);
    const TableAsset* sourceTable = FindTable(relationship->toTableId);
    if (!resultTable || !sourceTable) {
        throw std::runtime_error("Related table not found");
    }

    const SchemaOverlay* resultOverlay = ResolveOverlay(*resultTable, relationship->fromOverlayId, "join");
    const SchemaOverlay* sourceOverlay = ResolveOverlay(*sourceTable, relationship->toOverlayId, "join");
    if (!resultOverlay || !sourceOverlay) {
        throw std::runtime_error("Join overlay not found");
    }

    const JoinSpec joinSpec = ParseJoinSpec(relationship->payloadJson);

    auto selectSourceList = [&]() {
        std::ostringstream ss;
        ss << "SELECT ";
        for (size_t i = 0; i < sourceOverlay->columns.size(); ++i) {
            if (i > 0) {
                ss << ", ";
            }
            ss << EscapeSqlIdentifier(sourceOverlay->columns[i].logical);
        }
        return ss.str();
    };

    if (joinSpec.strategy == JoinStrategy::RowIndex) {
        std::ostringstream sql;
        sql << selectSourceList() << " FROM (SELECT *, ROW_NUMBER() OVER (ORDER BY _row_id) - 1 AS __join_idx FROM "
            << EscapeSqlIdentifier(sourceOverlay->viewName) << ") s WHERE s.__join_idx = (SELECT ROW_NUMBER() OVER "
               "(ORDER BY _row_id) - 1 FROM "
            << EscapeSqlIdentifier(resultOverlay->viewName) << " WHERE _row_id = " << resultRowId
            << ") ORDER BY s._row_id LIMIT " << count << " OFFSET " << offset;
        return m_store.QuerySqlToColumnTable(sql.str(), *sourceOverlay);
    }

    if (joinSpec.strategy == JoinStrategy::SourceRowId) {
        const std::string resultCol = ResolveResultJoinColumn(*resultTable, joinSpec.resultColumn);
        std::ostringstream resultSql;
        resultSql << "SELECT TRY_CAST(" << EscapeSqlIdentifier(resultCol) << " AS BIGINT) FROM "
                  << EscapeSqlIdentifier(resultOverlay->viewName) << " WHERE _row_id = " << resultRowId;
        const int64_t sourceRowId = m_store.QueryScalarInt64(resultSql.str());
        if (sourceRowId <= 0) {
            return {};
        }
        std::ostringstream sql;
        sql << selectSourceList() << " FROM " << EscapeSqlIdentifier(sourceOverlay->viewName)
            << " WHERE _row_id = " << sourceRowId << " LIMIT " << count << " OFFSET " << offset;
        return m_store.QuerySqlToColumnTable(sql.str(), *sourceOverlay);
    }

    if (joinSpec.columns.empty()) {
        throw std::runtime_error("Join columns not configured");
    }

    const auto& pair = joinSpec.columns.front();
    const std::string resultJoinColumn = pair.first;
    const std::string sourceJoinColumn = pair.second;

    std::ostringstream resultSql;
    resultSql << "SELECT CAST(" << EscapeSqlIdentifier(resultJoinColumn) << " AS VARCHAR) FROM "
              << EscapeSqlIdentifier(resultOverlay->viewName) << " WHERE _row_id = " << resultRowId;
    const std::string joinValue = m_store.QueryScalarString(resultSql.str());
    if (joinValue.empty()) {
        return {};
    }

    std::ostringstream filterSql;
    filterSql << selectSourceList() << " FROM " << EscapeSqlIdentifier(sourceOverlay->viewName) << " WHERE CAST("
              << EscapeSqlIdentifier(sourceJoinColumn) << " AS VARCHAR) = '";
    for (char c : joinValue) {
        if (c == '\'') {
            filterSql << "''";
        } else {
            filterSql << c;
        }
    }
    filterSql << "' ORDER BY _row_id LIMIT " << count << " OFFSET " << offset;

    return m_store.QuerySqlToColumnTable(filterSql.str(), *sourceOverlay);
}

void DataCatalog::SetActiveTable(const std::string& tableId, const std::string& overlayId) {
    m_activeTableId = tableId;
    if (!overlayId.empty()) {
        if (const TableAsset* table = FindTable(tableId)) {
            if (FindOverlay(*table, overlayId)) {
                m_activeOverlayId = overlayId;
                return;
            }
        }
    }
    if (const TableAsset* table = FindTable(tableId)) {
        if (const SchemaOverlay* overlay = ResolveOverlay(*table, {})) {
            m_activeOverlayId = overlay->id;
        }
    }
}

void DataCatalog::SetOverlay(const std::string& tableId, const std::string& overlayId) {
    SetActiveTable(tableId, overlayId);
}

bool DataCatalog::UpdateOverlayColumns(const std::string& tableId, const std::string& overlayId,
                                       const std::vector<OverlayColumnSpec>& columns) {
    TableAsset* table = FindTable(tableId);
    if (!table) {
        return false;
    }
    for (auto& overlay : table->overlays) {
        if (overlay.id != overlayId) {
            continue;
        }
        overlay.columns = columns;
        overlay.columnOrder.clear();
        for (const auto& col : columns) {
            overlay.columnOrder.push_back(col.logical);
        }
        RebuildOverlayViews(*table);
        table->overlayNeedsReview = false;
        SyncMetaToStore();
        return true;
    }
    return false;
}

void DataCatalog::SyncMetaToStore() {
    if (!m_store.IsOpen()) {
        return;
    }
    m_store.ClearMetaTables();
    for (const auto& table : m_tables) {
        std::string originJson;
        int64_t sourceMtime = 0;
        if (table.hasFileOrigin) {
            originJson = "{\"type\":\"file\",\"relativePath\":\"" + WideToUtf8(table.fileOrigin.relativePath) +
                         "\",\"format\":\"" + table.fileOrigin.format + "\"}";
            sourceMtime = table.fileOrigin.sourceMtime;
        } else if (table.hasComputedOrigin) {
            originJson = "{\"type\":\"computed\",\"parentTableId\":\"" + table.computedOrigin.parentTableId +
                         "\",\"sql\":\"" + table.computedOrigin.sql + "\"}";
        }
        const std::string kindName = table.kind == TableKind::Source   ? "source"
                                     : table.kind == TableKind::Joined ? "joined"
                                                                       : "result";
        m_store.UpsertCatalogMeta(table.id, table.rawDuckdbName, kindName, table.displayName, originJson,
                                  sourceMtime, static_cast<int64_t>(table.rowCount));
        for (const auto& overlay : table.overlays) {
            m_store.UpsertOverlayMeta(overlay.id, table.id, overlay.name, OverlayContextToString(overlay.context),
                                      overlay.isDefault, overlay.viewName, OverlaySpecToJson(overlay));
        }
    }
    for (const auto& rel : m_relationships) {
        const std::string kind = rel.kind == RelationshipKind::JoinOn       ? "join_on"
                                 : rel.kind == RelationshipKind::DerivedFrom ? "derived_from"
                                                                             : "row_map";
        m_store.UpsertRelationshipMeta(rel.id, kind, rel.fromTableId, rel.toTableId, rel.payloadJson);
    }
}

std::string DataCatalog::DefaultTableId() const {
    if (!m_activeTableId.empty()) {
        return m_activeTableId;
    }
    return m_tables.empty() ? std::string{} : m_tables.front().id;
}

void DataCatalog::AddRelationship(const Relationship& relationship) {
    m_relationships.push_back(relationship);
}

void DataCatalog::ReplaceProjectState(std::vector<TableAsset> tables, std::vector<Relationship> relationships,
                                      const std::string& activeTableId, const std::string& activeOverlayId) {
    m_tables = std::move(tables);
    m_relationships = std::move(relationships);
    m_activeTableId = activeTableId;
    m_activeOverlayId = activeOverlayId;
    for (auto& table : m_tables) {
        RebuildOverlayViews(table);
    }
    if (m_activeTableId.empty() && !m_tables.empty()) {
        m_activeTableId = m_tables.front().id;
    }
    if (const TableAsset* table = FindTable(m_activeTableId)) {
        if (!FindOverlay(*table, m_activeOverlayId)) {
            if (const SchemaOverlay* overlay = ResolveOverlay(*table, {})) {
                m_activeOverlayId = overlay->id;
            }
        }
    }
    SyncMetaToStore();
}

bool DataCatalog::SaveProject(const std::wstring& nwprojPath) {
    m_projectPath = nwprojPath;
    m_duckdbPath = std::filesystem::path(nwprojPath).replace_extension(L".duckdb").wstring();

    if (m_store.FilePath().empty()) {
        std::string sqlPath = WideToUtf8(m_duckdbPath);
        for (char& c : sqlPath) {
            if (c == '\\') {
                c = '/';
            }
        }
        m_store.Exec("ATTACH '" + sqlPath + "' AS project_db");
        for (const auto& table : m_tables) {
            m_store.Exec("CREATE TABLE project_db." + EscapeSqlIdentifier(table.rawDuckdbName) + " AS SELECT * FROM " +
                         EscapeSqlIdentifier(table.rawDuckdbName));
        }
        m_store.Exec("DETACH project_db");
        m_store.OpenFile(m_duckdbPath);
    }

    if (!SaveProjectFile(*this, nwprojPath)) {
        return false;
    }

    SyncMetaToStore();
    m_store.Checkpoint();
    return true;
}

bool DataCatalog::LoadProject(const std::wstring& nwprojPath) {
    std::wstring error;
    if (!LoadProjectFile(*this, nwprojPath, error)) {
        return false;
    }
    m_projectPath = nwprojPath;
    m_duckdbPath = std::filesystem::path(nwprojPath).replace_extension(L".duckdb").wstring();
    if (std::filesystem::exists(m_duckdbPath)) {
        m_store.OpenFile(m_duckdbPath);
    } else {
        m_store.OpenInMemory();
    }
    m_projectOpen = true;
    RefreshFileBackedTables();
    return true;
}

void DataCatalog::RefreshFileBackedTables() {
    for (auto& table : m_tables) {
        if (!table.hasFileOrigin) {
            continue;
        }
        const std::wstring absolutePath =
            m_projectPath.empty() ? table.fileOrigin.absolutePath
                                  : AbsolutePath(m_projectPath, table.fileOrigin.relativePath);
        if (!std::filesystem::exists(absolutePath)) {
            table.stale = true;
            continue;
        }
        const int64_t mtime = FileMtime(absolutePath);
        if (mtime == table.fileOrigin.sourceMtime) {
            RebuildOverlayViews(table);
            continue;
        }

        ImportResult imported;
        if (table.fileOrigin.format == "xlsx") {
            imported = ImportRawXlsxFile(absolutePath, table.fileOrigin.sheet);
        } else {
            imported = ImportRawDelimitedFile(absolutePath);
        }
        if (!imported.ok()) {
            table.stale = true;
            continue;
        }

        const bool columnsMatch = PhysicalColumnsMatch(table.physicalColumns, imported.data.headers);
        if (!columnsMatch) {
            table.overlayNeedsReview = true;
        }

        m_store.DropTableIfExists(table.rawDuckdbName);
        table.fileOrigin.absolutePath = absolutePath;
        table.fileOrigin.sourceMtime = mtime;
        table.displayHeaders = imported.data.headers;
        table.physicalColumns = imported.data.headers;
        table.sqlColumnNames.clear();
        for (size_t i = 0; i < imported.data.headers.size(); ++i) {
            table.sqlColumnNames.push_back(MakeSqlColumnName(imported.data.headers[i], i));
        }
        m_store.CreateRawTable(table.rawDuckdbName, table.sqlColumnNames);
        m_store.InsertRawRows(table.rawDuckdbName, table.sqlColumnNames, imported.data.rows);
        table.rowCount = imported.data.rows.size();
        if (columnsMatch) {
            RebuildOverlayViews(table);
        } else {
            InstallOverlays(table, imported.data.rows);
        }
        table.stale = false;
        SyncMetaToStore();
    }
}
