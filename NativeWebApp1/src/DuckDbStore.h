#pragma once

#include "ColumnTable.h"
#include "SchemaOverlay.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class DuckDbStore {
public:
    DuckDbStore();
    ~DuckDbStore();

    DuckDbStore(const DuckDbStore&) = delete;
    DuckDbStore& operator=(const DuckDbStore&) = delete;

    void OpenInMemory();
    void OpenFile(const std::wstring& path);
    void Checkpoint();
    bool IsOpen() const;
    std::wstring FilePath() const;

    void EnsureMetaTables();
    void Exec(const std::string& sql);
    int64_t QueryScalarInt64(const std::string& sql);
    std::vector<std::string> ListTableColumns(const std::string& tableName);

    void CreateRawTable(const std::string& tableName, const std::vector<std::string>& sqlColumnNames);
    void InsertRawRows(const std::string& tableName, const std::vector<std::string>& sqlColumnNames,
                       const std::vector<std::vector<std::string>>& rows);
    void DropTableIfExists(const std::string& name);
    void CreateOrReplaceView(const std::string& viewName, const std::string& selectSql);

    ColumnTable QueryOverlayToColumnTable(const std::string& viewName, const SchemaOverlay& overlay,
                                          size_t offset, size_t count);
    ColumnTable QueryOverlayToColumnTableFiltered(const std::string& viewName, const SchemaOverlay& overlay,
                                                  const std::vector<int64_t>& rowIds);
    ColumnTable QueryFullOverlayToColumnTable(const std::string& viewName, const SchemaOverlay& overlay);
    ColumnTable QuerySqlToColumnTable(const std::string& sql, const SchemaOverlay& overlay);
    std::vector<int64_t> QueryRowIds(const std::string& viewName, size_t offset, size_t count);
    int64_t QueryRowIdAtOffset(const std::string& viewName, size_t offset);
    std::string QueryScalarString(const std::string& sql);
    void EnsureRowIdColumn(const std::string& tableName);
    std::vector<std::vector<std::string>> SampleTableRows(const std::string& tableName,
                                                          const std::vector<std::string>& columnNames,
                                                          size_t maxRows);
    void UpsertCatalogMeta(const std::string& id, const std::string& duckdbName, const std::string& kind,
                           const std::string& displayName, const std::string& originJson, int64_t sourceMtime,
                           int64_t rowCount);
    void UpsertOverlayMeta(const std::string& id, const std::string& tableId, const std::string& name,
                           const std::string& context, bool isDefault, const std::string& viewName,
                           const std::string& specJson);
    void UpsertRelationshipMeta(const std::string& id, const std::string& kind, const std::string& fromTableId,
                                const std::string& toTableId, const std::string& payloadJson);
    void ClearMetaTables();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::mutex m_mutex;
    bool m_open = false;
    std::wstring m_filePath;
};
