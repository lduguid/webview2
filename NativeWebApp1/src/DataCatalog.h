#pragma once

#include "Aggregate.h"
#include "DuckDbStore.h"
#include "RawImportData.h"
#include "SchemaOverlay.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

enum class TableKind { Source, Result, Joined };

struct FileOrigin {
    std::wstring absolutePath;
    std::wstring relativePath;
    std::wstring sheet;
    std::string format;
    int64_t sourceMtime = 0;
};

struct ComputedOrigin {
    std::string sql;
    std::string parentTableId;
};

struct TableAsset {
    std::string id;
    std::string rawDuckdbName;
    TableKind kind = TableKind::Source;
    std::string displayName;
    std::vector<std::string> displayHeaders;
    std::vector<std::string> sqlColumnNames;
    std::vector<std::string> physicalColumns;
    FileOrigin fileOrigin{};
    ComputedOrigin computedOrigin{};
    bool hasFileOrigin = false;
    bool hasComputedOrigin = false;
    std::vector<SchemaOverlay> overlays;
    size_t rowCount = 0;
    bool stale = false;
    bool overlayNeedsReview = false;
    // Set only on TableKind::Joined assets: the join_on relationship this view materializes.
    std::string joinRelationshipId;
};

enum class JoinStrategy { ColumnMatch, SourceRowId, RowIndex };

struct JoinSpec {
    JoinStrategy strategy = JoinStrategy::ColumnMatch;
    std::vector<std::pair<std::string, std::string>> columns;
    std::string resultColumn;
    std::string sourceColumn = "_row_id";
};

struct JoinKeyProposal {
    JoinSpec spec;
    int score = 0;
    std::string label;
};

struct JoinKeyProposals {
    std::vector<JoinKeyProposal> proposals;
    JoinSpec recommended;
};

enum class RelationshipKind { DerivedFrom, JoinOn, RowMap };

struct Relationship {
    std::string id;
    RelationshipKind kind = RelationshipKind::DerivedFrom;
    std::string fromTableId;
    std::string toTableId;
    std::string fromOverlayId;
    std::string toOverlayId;
    std::string payloadJson;
};

class DataCatalog {
public:
    DataCatalog();

    void OpenInMemoryProject();
    bool HasOpenProject() const { return m_projectOpen; }
    const std::wstring& ProjectPath() const { return m_projectPath; }
    const std::wstring& DuckDbPath() const { return m_duckdbPath; }

    TableAsset& ImportSource(const RawImportData& data, const std::wstring& path, const std::wstring& sheet = L"");
    TableAsset& ImportResultFile(const RawImportData& data, const std::wstring& path);

    JoinKeyProposals ProposeJoinKeys(const std::string& resultTableId, const std::string& sourceTableId) const;
    std::string LinkResultToSource(const std::string& resultTableId, const std::string& sourceTableId,
                                   const JoinSpec& spec, const std::string& toOverlayId = "ov_default");
    bool UpdateRelationshipJoin(const std::string& relationshipId, const JoinSpec& spec);
    bool UnlinkResultFromSource(const std::string& relationshipId);
    std::vector<const Relationship*> RelationshipsForTable(const std::string& tableId,
                                                           const std::string& direction) const;

    static JoinSpec ParseJoinSpec(const std::string& payloadJson);
    static std::string JoinSpecToPayloadJson(const JoinSpec& spec);
    static std::string JoinStrategyToString(JoinStrategy strategy);
    static JoinStrategy JoinStrategyFromString(const std::string& strategy);

    TableAsset& MaterializeResult(const std::string& sql, const std::string& parentTableId,
                                  const std::string& displayName);

    TableAsset& LoadDemoTable(size_t rowCount);

    const TableAsset* FindTable(const std::string& id) const;
    TableAsset* FindTable(const std::string& id);
    const SchemaOverlay* FindOverlay(const TableAsset& table, const std::string& overlayId) const;
    const SchemaOverlay* ResolveOverlay(const TableAsset& table, const std::string& overlayId,
                                        const std::string& contextHint = {}) const;

    ColumnTable GetSlice(const std::string& tableId, const std::string& overlayId, size_t offset, size_t count,
                         std::vector<int64_t>* sourceRowIds = nullptr);
    ColumnTable GetSliceFiltered(const std::string& tableId, const std::string& overlayId, size_t offset,
                                 size_t count, const GridRowFilter& filter, std::vector<uint32_t>& sourceRowIndices,
                                 const std::string& filterOverlayId = {});
    ColumnTable GetFullTable(const std::string& tableId, const std::string& overlayId);

    bool UpdateOverlayColumns(const std::string& tableId, const std::string& overlayId,
                              const std::vector<OverlayColumnSpec>& columns);
    void SetOverlay(const std::string& tableId, const std::string& overlayId);

    TableAsset& EnsureJoinedTable(const std::string& relationshipId);
    TableAsset* FindJoinedTableForRelationship(const std::string& relationshipId);

    ColumnTable QueryRelatedRows(const std::string& relationshipId, int64_t sourceRowId, size_t offset,
                                 size_t count);
    ColumnTable QuerySourceRowsForResultRow(const std::string& relationshipId, int64_t resultRowId, size_t offset,
                                            size_t count);

    const std::vector<TableAsset>& Tables() const { return m_tables; }
    const std::vector<Relationship>& Relationships() const { return m_relationships; }

    std::string ActiveTableId() const { return m_activeTableId; }
    std::string ActiveOverlayId() const { return m_activeOverlayId; }
    void SetActiveTable(const std::string& tableId, const std::string& overlayId = {});

    std::string DefaultTableId() const;

    bool SaveProject(const std::wstring& nwprojPath);
    bool LoadProject(const std::wstring& nwprojPath);

    DuckDbStore& Store() { return m_store; }
    const DuckDbStore& Store() const { return m_store; }

    void ReplaceProjectState(std::vector<TableAsset> tables, std::vector<Relationship> relationships,
                             const std::string& activeTableId, const std::string& activeOverlayId);

    void SyncMetaToStore();

private:
    std::string GenerateId();
    std::string RawTableName(const std::string& id) const;
    TableAsset& RegisterImportedTable(const RawImportData& data, TableKind kind, const std::string& displayName,
                                      const FileOrigin* fileOrigin, const ComputedOrigin* computedOrigin);
    void InstallOverlays(TableAsset& asset, const std::vector<std::vector<std::string>>& sampleRows);
    void RebuildOverlayViews(TableAsset& asset);
    void AddRelationship(const Relationship& relationship);
    void EnsureJoinOverlay(TableAsset& result, const TableAsset& source, const JoinSpec& spec);
    Relationship* FindJoinOnRelationship(const std::string& resultTableId, const std::string& sourceTableId);
    void RemoveJoinOverlayIfUnused(TableAsset& result);
    std::string BuildJoinedSelectSql(const Relationship& relationship) const;
    void RefreshJoinedTableData(TableAsset& joined, const Relationship& relationship);
    void DropJoinedTablesForRelationship(const std::string& relationshipId);
    int64_t FileMtime(const std::wstring& path) const;
    std::wstring RelativePath(const std::wstring& nwprojPath, const std::wstring& absolutePath) const;
    std::wstring AbsolutePath(const std::wstring& nwprojPath, const std::wstring& relativePath) const;
    void RefreshFileBackedTables();
    std::string InferFormat(const std::wstring& path) const;

    DuckDbStore m_store;
    bool m_projectOpen = false;
    std::wstring m_projectPath;
    std::wstring m_duckdbPath;
    std::vector<TableAsset> m_tables;
    std::vector<Relationship> m_relationships;
    std::string m_activeTableId;
    std::string m_activeOverlayId;
};
