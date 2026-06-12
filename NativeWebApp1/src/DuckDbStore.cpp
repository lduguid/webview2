#include "DuckDbStore.h"

#include "AppLog.h"

#include <duckdb.hpp>

#include <filesystem>
#include <limits>
#include <sstream>
#include <stdexcept>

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

std::string BuildSelectSql(const std::string& viewName, const SchemaOverlay& overlay, size_t offset, size_t count,
                           const std::string& extraWhere = {}) {
    std::ostringstream ss;
    ss << "SELECT ";
    for (size_t i = 0; i < overlay.columns.size(); ++i) {
        if (i > 0) {
            ss << ", ";
        }
        ss << EscapeSqlIdentifier(overlay.columns[i].logical);
    }
    ss << " FROM " << EscapeSqlIdentifier(viewName);
    if (!extraWhere.empty()) {
        ss << " WHERE " << extraWhere;
    }
    ss << " ORDER BY _row_id";
    if (count > 0) {
        ss << " LIMIT " << count << " OFFSET " << offset;
    }
    return ss.str();
}

void AppendValueToColumn(ColumnTable& table, size_t columnIndex, const OverlayColumnSpec& spec,
                         const duckdb::Value& value) {
    if (value.IsNull()) {
        switch (spec.type) {
        case OverlayColumnType::F64:
            table.PushF64(columnIndex, std::numeric_limits<double>::quiet_NaN());
            break;
        case OverlayColumnType::I32:
            table.PushI32(columnIndex, 0);
            break;
        case OverlayColumnType::Utf8:
        default:
            table.PushUtf8(columnIndex, "");
            break;
        }
        return;
    }

    switch (spec.type) {
    case OverlayColumnType::F64:
        table.PushF64(columnIndex, value.DefaultCastAs(duckdb::LogicalType::DOUBLE).GetValue<double>());
        break;
    case OverlayColumnType::I32:
        table.PushI32(columnIndex,
                      static_cast<int32_t>(value.DefaultCastAs(duckdb::LogicalType::INTEGER).GetValue<int32_t>()));
        break;
    case OverlayColumnType::Utf8:
    default:
        table.PushUtf8(columnIndex, value.DefaultCastAs(duckdb::LogicalType::VARCHAR).ToString());
        break;
    }
}

ColumnTable ResultToColumnTable(duckdb::Connection& conn, const std::string& sql, const SchemaOverlay& overlay) {
    auto result = conn.Query(sql);
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }

    ColumnTable table;
    for (const auto& col : overlay.columns) {
        table.AddColumn(col.logical, OverlayColumnTypeToColumnType(col.type), col.isDatetime);
    }

    while (true) {
        auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
            break;
        }

        for (duckdb::idx_t row = 0; row < chunk->size(); ++row) {
            for (size_t col = 0; col < overlay.columns.size(); ++col) {
                AppendValueToColumn(table, col, overlay.columns[col], chunk->GetValue(col, row));
            }
        }
    }

    return table;
}

} // namespace

struct DuckDbStore::Impl {
    std::unique_ptr<duckdb::DuckDB> db;
    std::unique_ptr<duckdb::Connection> conn;
};

DuckDbStore::DuckDbStore() : m_impl(std::make_unique<Impl>()) {}

DuckDbStore::~DuckDbStore() = default;

bool DuckDbStore::IsOpen() const {
    return m_open;
}

std::wstring DuckDbStore::FilePath() const {
    return m_filePath;
}

void DuckDbStore::OpenInMemory() {
    std::lock_guard lock(m_mutex);
    m_impl->db = std::make_unique<duckdb::DuckDB>(nullptr);
    m_impl->conn = std::make_unique<duckdb::Connection>(*m_impl->db);
    m_open = true;
    m_filePath.clear();
    EnsureMetaTables();
}

void DuckDbStore::OpenFile(const std::wstring& path) {
    std::lock_guard lock(m_mutex);
    const std::string utf8Path = WideToUtf8(path);
    m_impl->db = std::make_unique<duckdb::DuckDB>(utf8Path);
    m_impl->conn = std::make_unique<duckdb::Connection>(*m_impl->db);
    m_open = true;
    m_filePath = path;
    EnsureMetaTables();
}

void DuckDbStore::Checkpoint() {
    std::lock_guard lock(m_mutex);
    if (!m_open || m_filePath.empty()) {
        return;
    }
    m_impl->conn->Query("CHECKPOINT");
}

void DuckDbStore::EnsureMetaTables() {
    Exec(R"(
CREATE TABLE IF NOT EXISTS _catalog (
  id TEXT PRIMARY KEY,
  duckdb_name TEXT NOT NULL,
  kind TEXT NOT NULL,
  display_name TEXT,
  origin_json TEXT,
  source_mtime BIGINT,
  row_count BIGINT
);
CREATE TABLE IF NOT EXISTS _relationships (
  id TEXT PRIMARY KEY,
  kind TEXT NOT NULL,
  from_table_id TEXT,
  to_table_id TEXT,
  payload_json TEXT
);
CREATE TABLE IF NOT EXISTS _overlays (
  id TEXT PRIMARY KEY,
  table_id TEXT NOT NULL,
  name TEXT NOT NULL,
  context TEXT,
  is_default BOOLEAN,
  duckdb_view_name TEXT,
  spec_json TEXT NOT NULL
);
)");
}

void DuckDbStore::Exec(const std::string& sql) {
    if (!m_open) {
        AppLog::Error("DuckDbStore", "DuckDB is not open");
        throw std::runtime_error("DuckDB is not open");
    }
    auto result = m_impl->conn->Query(sql);
    if (result->HasError()) {
        const std::string error = result->GetError();
        std::string preview = sql.size() > 240 ? sql.substr(0, 240) + "..." : sql;
        AppLog::Error("DuckDbStore", error + " | SQL: " + preview);
        throw std::runtime_error(error);
    }
}

int64_t DuckDbStore::QueryScalarInt64(const std::string& sql) {
    std::lock_guard lock(m_mutex);
    auto result = m_impl->conn->Query(sql);
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }
    auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
        return 0;
    }
    return chunk->GetValue(0, 0).DefaultCastAs(duckdb::LogicalType::BIGINT).GetValue<int64_t>();
}

std::vector<std::string> DuckDbStore::ListTableColumns(const std::string& tableName) {
    std::lock_guard lock(m_mutex);
    std::vector<std::string> columns;
    const std::string sql = "PRAGMA table_info(" + EscapeSqlIdentifier(tableName) + ")";
    auto result = m_impl->conn->Query(sql);
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }
    while (true) {
        auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
            break;
        }
        for (duckdb::idx_t row = 0; row < chunk->size(); ++row) {
            const std::string name = chunk->GetValue(1, row).ToString();
            if (name != "_row_id") {
                columns.push_back(name);
            }
        }
    }
    return columns;
}

void DuckDbStore::CreateRawTable(const std::string& tableName, const std::vector<std::string>& sqlColumnNames) {
    std::ostringstream ss;
    ss << "CREATE TABLE " << EscapeSqlIdentifier(tableName) << " (_row_id BIGINT NOT NULL";
    for (const auto& col : sqlColumnNames) {
        ss << ", " << EscapeSqlIdentifier(col) << " VARCHAR";
    }
    ss << ")";
    Exec(ss.str());
}

void DuckDbStore::InsertRawRows(const std::string& tableName, const std::vector<std::string>& sqlColumnNames,
                                const std::vector<std::vector<std::string>>& rows) {
    std::lock_guard lock(m_mutex);
    duckdb::Appender appender(*m_impl->conn, tableName);
    for (size_t rowIndex = 0; rowIndex < rows.size(); ++rowIndex) {
        appender.BeginRow();
        appender.Append<int64_t>(static_cast<int64_t>(rowIndex));
        const auto& row = rows[rowIndex];
        for (size_t col = 0; col < sqlColumnNames.size(); ++col) {
            if (col < row.size() && !row[col].empty()) {
                appender.Append(row[col].c_str());
            } else {
                appender.Append(nullptr);
            }
        }
        appender.EndRow();
    }
    appender.Close();
}

void DuckDbStore::DropTableIfExists(const std::string& name) {
    Exec("DROP TABLE IF EXISTS " + EscapeSqlIdentifier(name));
}

void DuckDbStore::CreateOrReplaceView(const std::string& viewName, const std::string& selectSql) {
    Exec("CREATE OR REPLACE VIEW " + EscapeSqlIdentifier(viewName) + " AS " + selectSql);
}

ColumnTable DuckDbStore::QueryOverlayToColumnTable(const std::string& viewName, const SchemaOverlay& overlay,
                                                   size_t offset, size_t count) {
    std::lock_guard lock(m_mutex);
    return ResultToColumnTable(*m_impl->conn, BuildSelectSql(viewName, overlay, offset, count), overlay);
}

ColumnTable DuckDbStore::QueryOverlayToColumnTableFiltered(const std::string& viewName,
                                                           const SchemaOverlay& overlay,
                                                           const std::vector<int64_t>& rowIds) {
    if (rowIds.empty()) {
        return ColumnTable{};
    }
    std::ostringstream where;
    where << "_row_id IN (";
    for (size_t i = 0; i < rowIds.size(); ++i) {
        if (i > 0) {
            where << ", ";
        }
        where << rowIds[i];
    }
    where << ")";
    std::lock_guard lock(m_mutex);
    return ResultToColumnTable(*m_impl->conn, BuildSelectSql(viewName, overlay, 0, 0, where.str()), overlay);
}

ColumnTable DuckDbStore::QueryFullOverlayToColumnTable(const std::string& viewName, const SchemaOverlay& overlay) {
    std::lock_guard lock(m_mutex);
    return ResultToColumnTable(*m_impl->conn, BuildSelectSql(viewName, overlay, 0, 0), overlay);
}

ColumnTable DuckDbStore::QuerySqlToColumnTable(const std::string& sql, const SchemaOverlay& overlay) {
    std::lock_guard lock(m_mutex);
    return ResultToColumnTable(*m_impl->conn, sql, overlay);
}

std::vector<int64_t> DuckDbStore::QueryRowIds(const std::string& viewName, size_t offset, size_t count) {
    std::ostringstream ss;
    ss << "SELECT _row_id FROM " << EscapeSqlIdentifier(viewName) << " ORDER BY _row_id";
    if (count > 0) {
        ss << " LIMIT " << count << " OFFSET " << offset;
    }
    std::lock_guard lock(m_mutex);
    auto result = m_impl->conn->Query(ss.str());
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }
    std::vector<int64_t> rowIds;
    while (true) {
        auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
            break;
        }
        for (duckdb::idx_t row = 0; row < chunk->size(); ++row) {
            rowIds.push_back(chunk->GetValue(0, row).DefaultCastAs(duckdb::LogicalType::BIGINT).GetValue<int64_t>());
        }
    }
    return rowIds;
}

int64_t DuckDbStore::QueryRowIdAtOffset(const std::string& viewName, size_t offset) {
    const auto ids = QueryRowIds(viewName, offset, 1);
    return ids.empty() ? -1 : ids.front();
}

std::string DuckDbStore::QueryScalarString(const std::string& sql) {
    std::lock_guard lock(m_mutex);
    auto result = m_impl->conn->Query(sql);
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }
    auto chunk = result->Fetch();
    if (!chunk || chunk->size() == 0) {
        return {};
    }
    const duckdb::Value value = chunk->GetValue(0, 0);
    if (value.IsNull()) {
        return {};
    }
    return value.DefaultCastAs(duckdb::LogicalType::VARCHAR).ToString();
}

void DuckDbStore::EnsureRowIdColumn(const std::string& tableName) {
    try {
        (void)QueryScalarInt64("SELECT _row_id FROM " + EscapeSqlIdentifier(tableName) + " LIMIT 1");
        return;
    } catch (...) {
    }

    const std::string tempName = tableName + "__rowid";
    DropTableIfExists(tempName);
    Exec("CREATE TABLE " + EscapeSqlIdentifier(tempName) + " AS SELECT row_number() OVER () AS _row_id, * FROM " +
         EscapeSqlIdentifier(tableName));
    DropTableIfExists(tableName);
    Exec("ALTER TABLE " + EscapeSqlIdentifier(tempName) + " RENAME TO " + EscapeSqlIdentifier(tableName));
}

std::vector<std::vector<std::string>> DuckDbStore::SampleTableRows(const std::string& tableName,
                                                                   const std::vector<std::string>& columnNames,
                                                                   size_t maxRows) {
    if (columnNames.empty() || maxRows == 0) {
        return {};
    }
    std::ostringstream ss;
    ss << "SELECT ";
    for (size_t i = 0; i < columnNames.size(); ++i) {
        if (i > 0) {
            ss << ", ";
        }
        ss << "CAST(" << EscapeSqlIdentifier(columnNames[i]) << " AS VARCHAR)";
    }
    ss << " FROM " << EscapeSqlIdentifier(tableName) << " LIMIT " << maxRows;

    std::lock_guard lock(m_mutex);
    auto result = m_impl->conn->Query(ss.str());
    if (result->HasError()) {
        throw std::runtime_error(result->GetError());
    }

    std::vector<std::vector<std::string>> rows;
    while (true) {
        auto chunk = result->Fetch();
        if (!chunk || chunk->size() == 0) {
            break;
        }
        for (duckdb::idx_t row = 0; row < chunk->size(); ++row) {
            std::vector<std::string> values(columnNames.size());
            for (size_t col = 0; col < columnNames.size(); ++col) {
                const duckdb::Value value = chunk->GetValue(static_cast<duckdb::idx_t>(col), row);
                if (!value.IsNull()) {
                    values[col] = value.DefaultCastAs(duckdb::LogicalType::VARCHAR).ToString();
                }
            }
            rows.push_back(std::move(values));
        }
    }
    return rows;
}

namespace {

std::string EscapeSqlLiteral(const std::string& value) {
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') {
            out += "''";
        } else {
            out += c;
        }
    }
    out += "'";
    return out;
}

} // namespace

void DuckDbStore::ClearMetaTables() {
    Exec("DELETE FROM _catalog");
    Exec("DELETE FROM _overlays");
    Exec("DELETE FROM _relationships");
}

void DuckDbStore::UpsertCatalogMeta(const std::string& id, const std::string& duckdbName, const std::string& kind,
                                    const std::string& displayName, const std::string& originJson,
                                    int64_t sourceMtime, int64_t rowCount) {
    Exec("DELETE FROM _catalog WHERE id = " + EscapeSqlLiteral(id));
    std::ostringstream ss;
    ss << "INSERT INTO _catalog (id, duckdb_name, kind, display_name, origin_json, source_mtime, row_count) VALUES ("
       << EscapeSqlLiteral(id) << ", " << EscapeSqlLiteral(duckdbName) << ", " << EscapeSqlLiteral(kind) << ", "
       << EscapeSqlLiteral(displayName) << ", " << EscapeSqlLiteral(originJson) << ", " << sourceMtime << ", "
       << rowCount << ")";
    Exec(ss.str());
}

void DuckDbStore::UpsertOverlayMeta(const std::string& id, const std::string& tableId, const std::string& name,
                                    const std::string& context, bool isDefault, const std::string& viewName,
                                    const std::string& specJson) {
    Exec("DELETE FROM _overlays WHERE id = " + EscapeSqlLiteral(id));
    std::ostringstream ss;
    ss << "INSERT INTO _overlays (id, table_id, name, context, is_default, duckdb_view_name, spec_json) VALUES ("
       << EscapeSqlLiteral(id) << ", " << EscapeSqlLiteral(tableId) << ", " << EscapeSqlLiteral(name) << ", "
       << EscapeSqlLiteral(context) << ", " << (isDefault ? "TRUE" : "FALSE") << ", " << EscapeSqlLiteral(viewName)
       << ", " << EscapeSqlLiteral(specJson) << ")";
    Exec(ss.str());
}

void DuckDbStore::UpsertRelationshipMeta(const std::string& id, const std::string& kind, const std::string& fromTableId,
                                           const std::string& toTableId, const std::string& payloadJson) {
    Exec("DELETE FROM _relationships WHERE id = " + EscapeSqlLiteral(id));
    std::ostringstream ss;
    ss << "INSERT INTO _relationships (id, kind, from_table_id, to_table_id, payload_json) VALUES ("
       << EscapeSqlLiteral(id) << ", " << EscapeSqlLiteral(kind) << ", " << EscapeSqlLiteral(fromTableId) << ", "
       << EscapeSqlLiteral(toTableId) << ", " << EscapeSqlLiteral(payloadJson) << ")";
    Exec(ss.str());
}
