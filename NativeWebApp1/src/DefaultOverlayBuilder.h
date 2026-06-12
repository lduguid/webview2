#pragma once

#include "RawImportData.h"
#include "SchemaOverlay.h"

#include <string>
#include <vector>

SchemaOverlay BuildDefaultOverlay(const std::string& tableId, const std::vector<std::string>& sqlColumnNames,
                                  const std::vector<std::string>& displayHeaders,
                                  const std::vector<std::vector<std::string>>& sampleRows);

SchemaOverlay BuildChartOverlay(const SchemaOverlay& defaultOverlay, const std::string& tableId);

SchemaOverlay BuildRawTextOverlay(const std::string& tableId, const std::vector<std::string>& sqlColumnNames,
                                  const std::vector<std::string>& displayHeaders);

SchemaOverlay MakeOverlaySkeleton(const std::string& tableId, const std::string& suffix, OverlayContext context,
                                  const std::string& name, bool isDefault);

std::string BuildOverlayF64Expr(const std::string& physical, bool isDatetime);
