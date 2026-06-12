#pragma once

#include "DataCatalog.h"

#include <string>

bool SaveProjectFile(const DataCatalog& catalog, const std::wstring& nwprojPath);
bool LoadProjectFile(DataCatalog& catalog, const std::wstring& nwprojPath, std::wstring& error);
