import { decodeColumnarBuffer } from './columnar.js';

const GRID_SLICE_ROWS = 5000;
let totalRows = 0;
let datasetTotalRows = 0;
let datasetColumns = [];
let chartDatasetColumns = [];
const ROW_HEIGHT = 29;
const ROW_OVERSCAN = 10;
const INDEX_COL_WIDTH = 72;
const MIN_COL_WIDTH = 72;
const MAX_COL_WIDTH = 360;
const DEFAULT_NUM_WIDTH = 112;
const DEFAULT_DATE_WIDTH = 168;
const CHAR_PX = 7.1;
const HEADER_COL_PADDING = 24;
const TWELVE_HOURS_MS = 12 * 60 * 60 * 1000;
const FULL_RANGE_SLIDER = 100;
const PLAYBACK_TRAVERSE_SEC = 50;
const PLAYBACK_DEFAULT_WINDOW_MS = 24 * 60 * 60 * 1000;

let lastChartSequence = 0;
let chartMode = 'full'; // 'full' = all 100k rows, 'slice' = current buffer window
const writeBuffers = new Map();
let chart;
let chartDataMin = 0;
let chartDataMax = 0;
let chartAxisSync = false;
let chartSeriesData = null;
let chartPlaybackActive = false;
let chartPlaybackLastTs = 0;
let chartPlaybackRaf = 0;
let chartPlaybackPanRatio = 0;

let loadedSliceOffset = -1;
let loadedRows = [];
let pendingSliceOffset = -1;
let scrollRaf = 0;
let measuredRowHeight = ROW_HEIGHT;
let columnWidths = [];
let columnDefaultWidths = [];
let columnResizeState = null;
let pendingPingWrite = false;
let highlightedGridRow = -1;
let pendingGridDrillRow = -1;
let pendingChartDrillSourceRow = -1;
let chartDrillContext = {
  pointRows: null,
  xColumn: null,
  xSemantic: null,
  sliceOffset: 0,
  sliceCount: 0,
};
let chartDrillReady = false;

let gridFilter = null;

let activeDatasetId = '';
let activeOverlayId = '';
let projectTables = [];
let projectRelationships = [];
let gridSourceRowIds = [];
let explorerExpandedTables = new Set();
let dataMapViewActive = false;
let overlayInspectorViewActive = false;
let pendingOpenJoinRelId = '';
let editingLinkRelationshipId = '';
let appLogFilePath = '';

function columnsForChart() {
  return chartDatasetColumns.length ? chartDatasetColumns : datasetColumns;
}
let pendingImportResult = null;
let linkJoinProposals = null;
let linkProposalPrefix = 'link';

function getDatasetId() {
  return activeDatasetId || 'sales-demo';
}

function defaultOverlayForTable(tableId) {
  const table = projectTables.find((t) => t.id === tableId);
  if (!table?.overlays?.length) {
    return '';
  }
  const preferred = table.overlays.find((o) => o.isDefault) ?? table.overlays[0];
  return preferred?.id ?? '';
}

function getOverlayId() {
  return activeOverlayId || '';
}

function getGridOverlayId() {
  const table = getTableById(getDatasetId());
  const active = getOverlayId();
  const overlay = table?.overlays?.find((o) => o.id === active);
  if (overlay?.context === 'chart') {
    return defaultOverlayForTable(getDatasetId());
  }
  return active || defaultOverlayForTable(getDatasetId());
}

function getChartOverlayId() {
  const table = getTableById(getDatasetId());
  if (!table?.overlays?.length) {
    return '';
  }
  const active = getOverlayId();
  const activeOverlay = table.overlays.find((o) => o.id === active);
  if (activeOverlay?.context === 'chart') {
    return activeOverlay.id;
  }
  return table.overlays.find((o) => o.context === 'chart')?.id ?? '';
}

const SERIES_COLORS = ['#4da3ff', '#8fd17a', '#f0a050', '#c678dd', '#56b6c2'];
const CHART_TYPE_OPTIONS = [
  { id: 'line', label: 'Line', category: true, datetime: true, linear: true },
  { id: 'spline', label: 'Spline', category: true, datetime: true, linear: true },
  { id: 'area', label: 'Area', category: true, datetime: true, linear: true },
  { id: 'column', label: 'Column', category: true, datetime: false, linear: true },
  { id: 'bar', label: 'Bar', category: true, datetime: false, linear: false },
  { id: 'scatter', label: 'Scatter', category: false, datetime: true, linear: true },
];

const SUMMARY_CHART_TYPES = [
  { id: 'column', label: 'Column' },
  { id: 'stackedColumn', label: 'Stacked column' },
  { id: 'bar', label: 'Bar' },
  { id: 'stackedBar', label: 'Stacked bar' },
  { id: 'line', label: 'Line' },
  { id: 'pie', label: 'Pie', singleSeriesOnly: true },
];

const COMPONENT_CHART_TYPES = [
  { id: 'componentsFaceted', label: 'Stacked panels (decomposition)' },
  { id: 'line', label: 'Overlay lines' },
  { id: 'spline', label: 'Overlay spline' },
  { id: 'area', label: 'Overlay area' },
];

const DECOMP_COMPONENT_HINTS = ['observed', 'trend', 'seasonal', 'residual', 'seasonality'];

const AGG_FUNCS = [
  { id: 'sum', label: 'Sum' },
  { id: 'avg', label: 'Avg' },
  { id: 'count', label: 'Count' },
  { id: 'min', label: 'Min' },
  { id: 'max', label: 'Max' },
];

let chartConfig = {
  mode: 'raw', // 'raw' | 'summary' | 'components'
  categoryColumn: null, // raw: X axis; summary: group-by; components long layout: component names
  indexColumn: null, // components: optional X index (null = row number)
  transposeHeaders: true, // components: wide layout — headers become series names
  splitBy: null,
  valueColumns: [],
  valueAggs: {},
  chartType: 'line',
};
let lastChartRenderKey = '';

function isValueColumn(col) {
  return col?.type === 'f64' || col?.type === 'i32';
}

function isCategoryEligible(col) {
  return col?.type === 'utf8' || col?.semantic === 'datetime' || col?.type === 'f64' || col?.type === 'i32';
}

function categoryColumnKind(col) {
  if (!col) return 'none';
  if (col.type === 'utf8') return 'category';
  if (col.semantic === 'datetime') return 'datetime';
  return 'linear';
}

function isSplitEligible(col) {
  return col?.type === 'utf8' || col?.type === 'i32';
}

function looksLikeDecomposition(columns) {
  const names = columns.filter((c) => c?.name).map((c) => c.name.toLowerCase());
  const hintHits = DECOMP_COMPONENT_HINTS.filter((h) => names.includes(h)).length;
  if (hintHits >= 2) {
    return true;
  }
  const valueCols = columns.filter(isValueColumn);
  const hasTextCategory = columns.some((c) => c.type === 'utf8');
  return valueCols.length >= 2 && valueCols.length === columns.length && !hasTextCategory;
}

function inferComponentsChartConfig(columns) {
  const safeColumns = Array.isArray(columns) ? columns.filter((c) => c?.name) : [];
  const valueCandidates = safeColumns.filter(isValueColumn);
  const indexColumn = safeColumns.find((c) => c.name.toLowerCase() === 'ds')?.name
    ?? safeColumns.find((c) => c.semantic === 'datetime')?.name
    ?? null;

  return {
    mode: 'components',
    categoryColumn: null,
    indexColumn,
    transposeHeaders: true,
    splitBy: null,
    valueColumns: valueCandidates.map((c) => c.name),
    valueAggs: {},
    chartType: 'componentsFaceted',
  };
}

function inferDefaultChartConfig(columns) {
  const safeColumns = Array.isArray(columns) ? columns.filter((c) => c?.name) : [];
  if (looksLikeDecomposition(safeColumns)) {
    return inferComponentsChartConfig(safeColumns);
  }

  const categoryCandidates = safeColumns.filter(isCategoryEligible);
  const valueCandidates = safeColumns.filter(isValueColumn);

  let categoryColumn = categoryCandidates.find((c) => c.semantic === 'datetime')?.name
    ?? categoryCandidates.find((c) => c.type === 'utf8')?.name
    ?? categoryCandidates[0]?.name
    ?? null;

  let valueColumns = valueCandidates
    .filter((c) => c.name !== categoryColumn)
    .map((c) => c.name)
    .slice(0, 3);

  if (!categoryColumn && valueCandidates.length >= 2) {
    categoryColumn = valueCandidates[0].name;
    valueColumns = valueCandidates.slice(1, 4).map((c) => c.name);
  } else if (!categoryColumn && valueCandidates.length === 1) {
    categoryColumn = null;
    valueColumns = [];
  }

  const catCol = safeColumns.find((c) => c.name === categoryColumn);
  let chartType = 'line';
  if (catCol?.type === 'utf8') {
    chartType = 'column';
  } else if (catCol?.semantic === 'datetime') {
    chartType = 'line';
  }

  const valueAggs = {};
  for (const name of valueColumns) {
    valueAggs[name] = 'sum';
  }

  return { mode: 'raw', categoryColumn, splitBy: null, valueColumns, valueAggs, chartType, indexColumn: null, transposeHeaders: true };
}

function chartTypesForCategoryColumn(name) {
  const col = columnsForChart().find((c) => c.name === name);
  const kind = categoryColumnKind(col);
  return CHART_TYPE_OPTIONS.filter((opt) => {
    if (kind === 'category') return opt.category;
    if (kind === 'datetime') return opt.datetime;
    return opt.linear;
  });
}

function summarySeriesCount() {
  // With splitBy: unknown until aggregation, but always potentially > 1.
  return chartConfig.splitBy ? 2 : chartConfig.valueColumns.length;
}

function chartTypesForCurrentConfig() {
  if (chartConfig.mode === 'summary') {
    return SUMMARY_CHART_TYPES.filter((opt) => !opt.singleSeriesOnly || summarySeriesCount() <= 1);
  }
  if (chartConfig.mode === 'components') {
    return COMPONENT_CHART_TYPES;
  }
  return chartTypesForCategoryColumn(chartConfig.categoryColumn);
}

function validateRawChartConfig() {
  const columns = columnsForChart();
  if (!chartConfig.categoryColumn) {
    return { ok: false, message: 'Select a category (X) column.' };
  }
  if (!chartConfig.valueColumns.length) {
    return { ok: false, message: 'Select at least one numeric value column.' };
  }

  const catCol = columns.find((c) => c.name === chartConfig.categoryColumn);
  if (!catCol) {
    return { ok: false, message: 'Category column not found in dataset.' };
  }
  if (!isCategoryEligible(catCol)) {
    return { ok: false, message: 'Category column must be text, date, or numeric.' };
  }

  for (const name of chartConfig.valueColumns) {
    if (name === chartConfig.categoryColumn) {
      return { ok: false, message: 'Value columns must differ from the category column.' };
    }
    const col = columns.find((c) => c.name === name);
    if (!col || !isValueColumn(col)) {
      return { ok: false, message: `"${name}" is not a numeric column.` };
    }
  }

  const typeLabel = CHART_TYPE_OPTIONS.find((t) => t.id === chartConfig.chartType)?.label ?? chartConfig.chartType;
  return {
    ok: true,
    message: `${chartConfig.valueColumns.length} series · ${typeLabel} · ${chartConfig.categoryColumn}`,
  };
}

function aggFuncLabel(id) {
  return AGG_FUNCS.find((f) => f.id === id)?.label ?? 'Sum';
}

function validateSummaryChartConfig() {
  const columns = columnsForChart();
  if (!chartConfig.categoryColumn) {
    return { ok: false, message: 'Select a group-by column.' };
  }
  if (!chartConfig.valueColumns.length) {
    return { ok: false, message: 'Select at least one numeric value column to aggregate.' };
  }
  if (chartConfig.splitBy && chartConfig.splitBy === chartConfig.categoryColumn) {
    return { ok: false, message: 'Split-by column must differ from the group-by column.' };
  }
  if (chartConfig.splitBy && chartConfig.valueColumns.length > 1) {
    return { ok: false, message: 'With a split-by column, select exactly one value column.' };
  }
  for (const name of chartConfig.valueColumns) {
    const col = columns.find((c) => c.name === name);
    if (!col || !isValueColumn(col)) {
      return { ok: false, message: `"${name}" is not a numeric column.` };
    }
  }

  const parts = chartConfig.valueColumns.map(
    (name) => `${aggFuncLabel(chartConfig.valueAggs[name] ?? 'sum')} of ${name}`,
  );
  let message = `${parts.join(', ')} by ${chartConfig.categoryColumn}`;
  if (chartConfig.splitBy) {
    message += `, split by ${chartConfig.splitBy}`;
  }
  const typeLabel = SUMMARY_CHART_TYPES.find((t) => t.id === chartConfig.chartType)?.label ?? chartConfig.chartType;
  return { ok: true, message: `${message} · ${typeLabel}` };
}

function validateComponentsChartConfig() {
  const columns = columnsForChart();
  if (chartConfig.transposeHeaders) {
    if (!chartConfig.valueColumns.length) {
      return { ok: false, message: 'Select at least one component column (wide layout).' };
    }
    for (const name of chartConfig.valueColumns) {
      const col = columns.find((c) => c.name === name);
      if (!col || !isValueColumn(col)) {
        return { ok: false, message: `"${name}" is not a numeric column.` };
      }
      if (chartConfig.indexColumn && name === chartConfig.indexColumn) {
        return { ok: false, message: 'Component columns must differ from the index column.' };
      }
    }
  } else {
    if (!chartConfig.categoryColumn) {
      return { ok: false, message: 'Select the component-name column (long layout).' };
    }
    if (chartConfig.valueColumns.length !== 1) {
      return { ok: false, message: 'Long layout: select exactly one value column.' };
    }
    const catCol = columns.find((c) => c.name === chartConfig.categoryColumn);
    if (!catCol || catCol.type !== 'utf8') {
      return { ok: false, message: 'Component column must be text.' };
    }
    const valCol = columns.find((c) => c.name === chartConfig.valueColumns[0]);
    if (!valCol || !isValueColumn(valCol)) {
      return { ok: false, message: 'Value column must be numeric.' };
    }
  }

  const typeLabel = COMPONENT_CHART_TYPES.find((t) => t.id === chartConfig.chartType)?.label
    ?? chartConfig.chartType;
  const indexLabel = chartConfig.indexColumn ?? 'row index';
  const seriesLabel = chartConfig.transposeHeaders
    ? chartConfig.valueColumns.join(', ')
    : `${chartConfig.valueColumns[0]} by ${chartConfig.categoryColumn}`;
  return {
    ok: true,
    message: `${chartConfig.valueColumns.length} components · ${typeLabel} · X: ${indexLabel} · ${seriesLabel}`,
  };
}

function validateChartConfig() {
  const allowedTypes = chartTypesForCurrentConfig();
  if (!allowedTypes.some((t) => t.id === chartConfig.chartType)) {
    chartConfig.chartType = allowedTypes[0]?.id ?? 'line';
  }
  if (chartConfig.mode === 'summary') {
    return validateSummaryChartConfig();
  }
  if (chartConfig.mode === 'components') {
    return validateComponentsChartConfig();
  }
  return validateRawChartConfig();
}

function updateChartSetupHint() {
  const hint = document.getElementById('chart-setup-hint');
  const applyBtn = document.getElementById('btn-chart-apply');
  if (!hint || !applyBtn) return;

  const result = validateChartConfig();
  hint.textContent = result.message;
  hint.classList.toggle('is-error', !result.ok);
  hint.classList.toggle('is-ok', result.ok);
  applyBtn.disabled = !result.ok || totalRows === 0;
}

function refreshChartTypeOptions() {
  const typeSelect = document.getElementById('chart-type-select');
  if (!typeSelect) return;

  const allowedTypes = chartTypesForCurrentConfig();
  typeSelect.replaceChildren();
  for (const optDef of allowedTypes) {
    const opt = document.createElement('option');
    opt.value = optDef.id;
    opt.textContent = optDef.label;
    typeSelect.appendChild(opt);
  }
  if (allowedTypes.some((t) => t.id === chartConfig.chartType)) {
    typeSelect.value = chartConfig.chartType;
  } else if (allowedTypes.length) {
    typeSelect.value = allowedTypes[0].id;
    chartConfig.chartType = allowedTypes[0].id;
  }
}

function updateChartSetupModeUi() {
  const isSummary = chartConfig.mode === 'summary';
  const isComponents = chartConfig.mode === 'components';
  const isRaw = !isSummary && !isComponents;

  document.getElementById('btn-chart-mode-raw')?.classList.toggle('is-active', isRaw);
  document.getElementById('btn-chart-mode-raw')?.setAttribute('aria-pressed', isRaw ? 'true' : 'false');
  document.getElementById('btn-chart-mode-summary')?.classList.toggle('is-active', isSummary);
  document.getElementById('btn-chart-mode-summary')?.setAttribute('aria-pressed', isSummary ? 'true' : 'false');
  document.getElementById('btn-chart-mode-components')?.classList.toggle('is-active', isComponents);
  document.getElementById('btn-chart-mode-components')?.setAttribute('aria-pressed', isComponents ? 'true' : 'false');

  const categoryLabel = document.getElementById('chart-category-label');
  if (categoryLabel) {
    if (isSummary) {
      categoryLabel.textContent = 'Group by';
    } else if (isComponents && !chartConfig.transposeHeaders) {
      categoryLabel.textContent = 'Component names';
    } else {
      categoryLabel.textContent = 'Category (X)';
    }
  }

  document.getElementById('chart-category-field')?.classList.toggle('is-hidden', isComponents && chartConfig.transposeHeaders);
  document.getElementById('chart-index-field')?.classList.toggle('is-hidden', !isComponents);
  document.getElementById('chart-transpose-field')?.classList.toggle('is-hidden', !isComponents);
  document.getElementById('chart-splitby-field')?.classList.toggle('is-hidden', !isSummary);

  const valueLegend = document.getElementById('chart-value-legend');
  if (valueLegend) {
    if (isSummary) {
      valueLegend.textContent = 'Values — numeric columns to aggregate (with function)';
    } else if (isComponents) {
      valueLegend.textContent = chartConfig.transposeHeaders
        ? 'Components — column headers plotted as separate series'
        : 'Value — numeric column paired with component names';
    } else {
      valueLegend.textContent = 'Values (Y) — select one or more numeric columns';
    }
  }
  document.getElementById('chart-value-cols')?.classList.toggle('summary-active', isSummary);
  document.getElementById('chart-value-cols')?.classList.toggle('components-active', isComponents && !chartConfig.transposeHeaders);
}

function populateChartSetupUi() {
  const columns = columnsForChart().filter((col) => col?.name);
  const categorySelect = document.getElementById('chart-category-col');
  const indexSelect = document.getElementById('chart-index-col');
  const splitSelect = document.getElementById('chart-splitby-col');
  const valueContainer = document.getElementById('chart-value-cols');
  const typeSelect = document.getElementById('chart-type-select');
  const transposeCheckbox = document.getElementById('chart-transpose-headers');
  if (!categorySelect || !valueContainer || !typeSelect) return;

  categorySelect.replaceChildren();
  const emptyOpt = document.createElement('option');
  emptyOpt.value = '';
  emptyOpt.textContent = '— choose column —';
  categorySelect.appendChild(emptyOpt);

  for (const col of columns.filter(isCategoryEligible)) {
    const opt = document.createElement('option');
    opt.value = col.name;
    const kind = col.type === 'utf8' ? 'text' : col.semantic === 'datetime' ? 'date' : 'numeric';
    opt.textContent = `${col.name} (${kind})`;
    categorySelect.appendChild(opt);
  }

  if (chartConfig.categoryColumn && columns.some((c) => c.name === chartConfig.categoryColumn)) {
    categorySelect.value = chartConfig.categoryColumn;
  } else if (categorySelect.options.length > 1 && chartConfig.mode !== 'components') {
    categorySelect.selectedIndex = 1;
    chartConfig.categoryColumn = categorySelect.value;
  }

  if (indexSelect) {
    indexSelect.replaceChildren();
    const rowOpt = document.createElement('option');
    rowOpt.value = '';
    rowOpt.textContent = 'Row index';
    indexSelect.appendChild(rowOpt);
    for (const col of columns.filter((c) => isValueColumn(c) || c.semantic === 'datetime')) {
      const opt = document.createElement('option');
      opt.value = col.name;
      const kind = col.semantic === 'datetime' ? 'date' : 'numeric';
      opt.textContent = `${col.name} (${kind})`;
      indexSelect.appendChild(opt);
    }
    indexSelect.value = chartConfig.indexColumn
      && columns.some((c) => c.name === chartConfig.indexColumn)
      ? chartConfig.indexColumn
      : '';
    chartConfig.indexColumn = indexSelect.value || null;
  }

  if (transposeCheckbox) {
    transposeCheckbox.checked = chartConfig.transposeHeaders !== false;
  }

  if (splitSelect) {
    splitSelect.replaceChildren();
    const noneOpt = document.createElement('option');
    noneOpt.value = '';
    noneOpt.textContent = 'None';
    splitSelect.appendChild(noneOpt);
    for (const col of columns.filter(isSplitEligible)) {
      const opt = document.createElement('option');
      opt.value = col.name;
      opt.textContent = col.name;
      splitSelect.appendChild(opt);
    }
    splitSelect.value =
      chartConfig.splitBy && columns.some((c) => c.name === chartConfig.splitBy)
        ? chartConfig.splitBy
        : '';
    chartConfig.splitBy = splitSelect.value || null;
  }

  valueContainer.replaceChildren();
  const isComponents = chartConfig.mode === 'components';
  const longComponents = isComponents && !chartConfig.transposeHeaders;
  for (const col of columns.filter(isValueColumn)) {
    if (isComponents && chartConfig.transposeHeaders && col.name === chartConfig.indexColumn) {
      continue;
    }
    const label = document.createElement('label');
    label.className = 'chart-value-option chart-value-row';
    const input = document.createElement('input');
    input.type = longComponents ? 'radio' : 'checkbox';
    input.name = longComponents ? 'chart-component-value' : undefined;
    input.value = col.name;
    input.checked = chartConfig.valueColumns.includes(col.name);
    input.addEventListener('change', () => {
      if (longComponents) {
        chartConfig.valueColumns = input.checked ? [col.name] : [];
      } else if (input.checked) {
        if (!chartConfig.valueColumns.includes(col.name)) {
          chartConfig.valueColumns.push(col.name);
        }
      } else {
        chartConfig.valueColumns = chartConfig.valueColumns.filter((n) => n !== col.name);
      }
      refreshChartTypeOptions();
      updateChartSetupHint();
    });

    const aggSelect = document.createElement('select');
    aggSelect.title = `Aggregate function for ${col.name}`;
    for (const func of AGG_FUNCS) {
      const opt = document.createElement('option');
      opt.value = func.id;
      opt.textContent = func.label;
      aggSelect.appendChild(opt);
    }
    aggSelect.value = chartConfig.valueAggs[col.name] ?? 'sum';
    aggSelect.addEventListener('change', () => {
      chartConfig.valueAggs[col.name] = aggSelect.value;
      updateChartSetupHint();
    });
    if (isComponents) {
      aggSelect.hidden = true;
    }

    label.appendChild(input);
    label.appendChild(document.createTextNode(col.name));
    if (!isComponents) {
      label.appendChild(aggSelect);
    }
    valueContainer.appendChild(label);
  }

  refreshChartTypeOptions();
  updateChartSetupModeUi();
  updateChartSetupHint();
}

function readChartSetupFromUi() {
  chartConfig.categoryColumn = document.getElementById('chart-category-col')?.value || null;
  chartConfig.indexColumn = document.getElementById('chart-index-col')?.value || null;
  chartConfig.transposeHeaders = document.getElementById('chart-transpose-headers')?.checked !== false;
  chartConfig.splitBy = document.getElementById('chart-splitby-col')?.value || null;
  chartConfig.chartType = document.getElementById('chart-type-select')?.value || 'line';
  const inputType = chartConfig.mode === 'components' && !chartConfig.transposeHeaders ? 'radio' : 'checkbox';
  const checked = [...document.querySelectorAll(`#chart-value-cols input[type="${inputType}"]:checked`)];
  chartConfig.valueColumns = checked.map((el) => el.value);
  if (chartConfig.mode === 'summary') {
    chartConfig.valueAggs = {};
    document.querySelectorAll('#chart-value-cols .chart-value-row').forEach((row) => {
      const input = row.querySelector('input[type="checkbox"]');
      const aggSelect = row.querySelector('select');
      if (input?.value && aggSelect) {
        chartConfig.valueAggs[input.value] = aggSelect.value;
      }
    });
  }
  return validateChartConfig();
}

function applyChartSetup() {
  const result = readChartSetupFromUi();
  updateChartSetupHint();
  if (!result.ok) {
    setStatus(result.message);
    return;
  }
  refreshChartForMode();
}

function setChartSetupMode(mode) {
  if (chartConfig.mode === mode) return;
  chartConfig.mode = mode;
  if (mode === 'summary') {
    chartConfig.chartType = 'column';
    const currentCol = datasetColumns.find((c) => c.name === chartConfig.categoryColumn);
    if (!currentCol || currentCol.type !== 'utf8') {
      const firstText = datasetColumns.find((c) => c.type === 'utf8');
      if (firstText) {
        chartConfig.categoryColumn = firstText.name;
      }
    }
  } else if (mode === 'components') {
    const inferred = inferComponentsChartConfig(datasetColumns);
    chartConfig.indexColumn = inferred.indexColumn;
    chartConfig.transposeHeaders = inferred.transposeHeaders;
    chartConfig.valueColumns = inferred.valueColumns;
    chartConfig.categoryColumn = inferred.categoryColumn;
    chartConfig.chartType = inferred.chartType;
    chartConfig.splitBy = null;
  } else {
    chartConfig.splitBy = null;
    const inferred = inferDefaultChartConfig(datasetColumns);
    chartConfig.categoryColumn = inferred.categoryColumn;
    chartConfig.chartType = inferred.chartType;
    chartConfig.indexColumn = null;
    chartConfig.transposeHeaders = true;
  }
  populateChartSetupUi();
}

function onChartCategoryChange() {
  chartConfig.categoryColumn = document.getElementById('chart-category-col')?.value || null;
  refreshChartTypeOptions();
  updateChartSetupHint();
}

function setupChartSetupControls() {
  const toggleBtn = document.getElementById('btn-chart-setup-toggle');
  const panel = document.getElementById('chart-setup-panel');
  const categorySelect = document.getElementById('chart-category-col');
  const splitSelect = document.getElementById('chart-splitby-col');
  const typeSelect = document.getElementById('chart-type-select');
  const applyBtn = document.getElementById('btn-chart-apply');

  toggleBtn?.addEventListener('click', () => {
    const open = panel?.classList.toggle('is-collapsed') === false;
    toggleBtn.classList.toggle('toggle-active', open);
    toggleBtn.setAttribute('aria-pressed', open ? 'true' : 'false');
  });

  document.getElementById('btn-chart-mode-raw')?.addEventListener('click', () => setChartSetupMode('raw'));
  document.getElementById('btn-chart-mode-summary')?.addEventListener('click', () => setChartSetupMode('summary'));
  document.getElementById('btn-chart-mode-components')?.addEventListener('click', () => setChartSetupMode('components'));

  document.getElementById('chart-index-col')?.addEventListener('change', () => {
    chartConfig.indexColumn = document.getElementById('chart-index-col')?.value || null;
    populateChartSetupUi();
  });
  document.getElementById('chart-transpose-headers')?.addEventListener('change', (event) => {
    chartConfig.transposeHeaders = event.target.checked;
    if (chartConfig.transposeHeaders) {
      chartConfig.categoryColumn = null;
      if (!chartConfig.valueColumns.length) {
        chartConfig.valueColumns = columnsForChart().filter(isValueColumn).map((c) => c.name);
      }
    } else {
      chartConfig.valueColumns = chartConfig.valueColumns.slice(0, 1);
    }
    populateChartSetupUi();
  });

  categorySelect?.addEventListener('change', onChartCategoryChange);
  splitSelect?.addEventListener('change', () => {
    chartConfig.splitBy = splitSelect.value || null;
    refreshChartTypeOptions();
    updateChartSetupHint();
  });
  typeSelect?.addEventListener('change', () => {
    chartConfig.chartType = typeSelect.value;
    updateChartSetupHint();
  });
  applyBtn?.addEventListener('click', applyChartSetup);
}

function isDatetimeChartAxis() {
  return chartDrillContext.xSemantic === 'datetime';
}

function setTimeAxisControlsEnabled(enabled) {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  if (gran) gran.disabled = !enabled;
  if (pan) pan.disabled = !enabled || Number(gran?.value) >= FULL_RANGE_SLIDER;
}

const worker = new Worker('./js/decoder-worker.js', { type: 'module' });
let workerRequestId = 0;
const pendingWorker = new Map();

worker.onmessage = (event) => {
  const { requestId, ok, payload, error, sequence, purpose } = event.data;
  const pending = pendingWorker.get(requestId);
  pendingWorker.delete(requestId);
  if (!pending) return;

  try {
    if (!ok) {
      setStatus(`Decode error: ${error}`);
      return;
    }

    if (purpose === 'chart') {
      if (sequence != null && sequence < lastChartSequence) {
        setStatus(`Ignored stale chart seq=${sequence}`);
        return;
      }
      if (sequence != null) lastChartSequence = sequence;
      renderChart(payload.series, pending.meta?.slice, payload.chartMeta ?? pending.meta?.chart);
    } else {
      onGridSliceLoaded(payload, pending.meta);
    }

    postControl({ op: 'consumed', sequence, purpose, sliceOffset: payload.sliceOffset ?? -1 });
    pending.resolve(payload);
  } catch (err) {
    logToHost('error', 'WorkerMain', String(err));
    setStatus(String(err));
    pending.reject(err);
  } finally {
    releaseIfNeeded(pending.buffer);
  }
};

function releaseIfNeeded(buffer) {
  if (!buffer || !window.chrome?.webview?.releaseBuffer) {
    return;
  }
  try {
    window.chrome.webview.releaseBuffer(buffer);
  } catch (err) {
    logToHost('warn', 'Buffer', String(err));
  }
}

function decodeInWorker(buffer, meta) {
  const requestId = ++workerRequestId;
  const purpose = meta.purpose ?? 'grid';
  // Keep the host-owned buffer on the main thread; transfer a copy to the worker.
  const workerBuffer = buffer.slice(0);
  return new Promise((resolve, reject) => {
    pendingWorker.set(requestId, { resolve, reject, buffer, meta });
    worker.postMessage({ type: 'decode', buffer: workerBuffer, meta, requestId, purpose }, [workerBuffer]);
  }).catch((err) => {
    logToHost('error', 'Decoder', String(err));
    throw err;
  });
}

function logToHost(level, context, message) {
  const text = String(message ?? '');
  if (window.chrome?.webview?.postMessage) {
    window.chrome.webview.postMessage(JSON.stringify({ op: 'appLog', level, context, message: text }));
    return;
  }
  const prefix = `[${context}] ${text}`;
  if (level === 'warn') {
    console.warn(prefix);
  } else if (level === 'info') {
    console.info(prefix);
  } else {
    console.error(prefix);
  }
}

function postControl(obj) {
  if (!window.chrome?.webview?.postMessage) {
    logToHost('error', 'Bridge', 'WebView message bridge unavailable');
    setStatus('WebView message bridge unavailable');
    return;
  }
  window.chrome.webview.postMessage(JSON.stringify(obj));
}

function setStatus(text) {
  document.getElementById('status').textContent = text;
}

function escapeHtml(text) {
  return String(text)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;');
}

let pendingSheetSelection = null;

function basename(path) {
  if (!path) return '';
  const normalized = String(path).replace(/\\/g, '/');
  const parts = normalized.split('/');
  return parts[parts.length - 1] || path;
}

function hideSheetPicker() {
  const picker = document.getElementById('sheet-picker');
  picker.classList.add('hidden');
  picker.hidden = true;
  picker.setAttribute('aria-hidden', 'true');
  pendingSheetSelection = null;
}

function selectSheetPickerItem(index) {
  const items = document.querySelectorAll('#sheet-picker-list .sheet-picker-item');
  items.forEach((item) => {
    const isSelected = Number(item.dataset.index) === index;
    item.classList.toggle('selected', isSelected);
  });
  const importBtn = document.getElementById('sheet-picker-import');
  if (importBtn) {
    importBtn.disabled = !Number.isFinite(index) || index < 1;
  }
}

function confirmSheetImport() {
  if (!pendingSheetSelection || pendingSheetSelection.index < 1) {
    return;
  }
  postControl({
    op: 'importXlsxSheet',
    sheetIndex: pendingSheetSelection.index,
    sheetName: pendingSheetSelection.name,
  });
  hideSheetPicker();
  setStatus(`Importing ${pendingSheetSelection.name}…`);
}

function showSheetPicker(data) {
  const sheets = Array.isArray(data.sheets) ? data.sheets : [];
  const importable = sheets.filter((sheet) => sheet.importable !== false);
  if (importable.length <= 1) {
    return;
  }

  const picker = document.getElementById('sheet-picker');
  const list = document.getElementById('sheet-picker-list');
  const fileLabel = document.getElementById('sheet-picker-file');
  fileLabel.textContent = basename(data.file ?? 'Workbook');
  list.replaceChildren();

  for (const sheet of sheets) {
    const disabled = sheet.importable === false;
    const item = document.createElement('li');
    item.className = `sheet-picker-item${disabled ? ' disabled' : ''}`;
    item.dataset.index = String(sheet.index);
    item.dataset.importable = disabled ? '0' : '1';

    const nameEl = document.createElement('span');
    nameEl.className = 'sheet-picker-name';
    nameEl.textContent = sheet.name ?? `Sheet ${sheet.index}`;

    const typeEl = document.createElement('span');
    typeEl.className = 'sheet-picker-type';
    typeEl.textContent = sheet.type ? String(sheet.type) : 'sheet';

    item.append(nameEl, typeEl);
    item.addEventListener('click', () => {
      if (disabled) return;
      pendingSheetSelection = { index: Number(sheet.index), name: sheet.name ?? '' };
      selectSheetPickerItem(pendingSheetSelection.index);
    });
    item.addEventListener('dblclick', () => {
      if (disabled) return;
      pendingSheetSelection = { index: Number(sheet.index), name: sheet.name ?? '' };
      confirmSheetImport();
    });
    list.appendChild(item);
  }

  const firstImportable = importable[0];
  pendingSheetSelection = {
    index: Number(firstImportable.index),
    name: firstImportable.name ?? '',
  };
  selectSheetPickerItem(pendingSheetSelection.index);

  picker.classList.remove('hidden');
  picker.hidden = false;
  picker.setAttribute('aria-hidden', 'false');
}

function setupSheetPickerControls() {
  document.getElementById('sheet-picker-import')?.addEventListener('click', confirmSheetImport);
  document.getElementById('sheet-picker-cancel')?.addEventListener('click', hideSheetPicker);
}

function resetDatasetState() {
  loadedSliceOffset = -1;
  loadedRows = [];
  pendingSliceOffset = -1;
  lastChartSequence = 0;
  columnWidths = [];
  columnDefaultWidths = [];
  highlightedGridRow = -1;
  pendingGridDrillRow = -1;
  gridFilter = null;
  totalRows = datasetTotalRows;
  stopChartPlayback();
  const viewport = document.getElementById('grid-viewport');
  if (viewport) viewport.scrollTop = 0;
  updateGridFilterUi();
}

function columnCellClass(column) {
  if (column?.type === 'f64' && column?.semantic === 'datetime') return 'col-date';
  if (column?.type === 'f64' || column?.type === 'i32') return 'col-num';
  return 'col-text';
}

function headerBasedWidth(column) {
  const nameLen = column?.name?.length ?? 4;
  return Math.min(
    MAX_COL_WIDTH,
    Math.max(MIN_COL_WIDTH, Math.ceil(nameLen * CHAR_PX) + HEADER_COL_PADDING),
  );
}

function defaultWidthForColumn(column) {
  if (!column) {
    return MIN_COL_WIDTH;
  }
  const kind = columnCellClass(column);
  if (kind === 'col-text') {
    return headerBasedWidth(column);
  }
  if (kind === 'col-date') {
    return Math.max(DEFAULT_DATE_WIDTH, headerBasedWidth(column));
  }
  return Math.max(DEFAULT_NUM_WIDTH, headerBasedWidth(column));
}

function initializeColumnWidths() {
  columnWidths = datasetColumns.map((column) => defaultWidthForColumn(column));
  columnDefaultWidths = columnWidths.slice();
}

function defaultWidthForColumnIndex(colIndex) {
  if (colIndex < 0 || colIndex >= datasetColumns.length) {
    return MIN_COL_WIDTH;
  }
  return columnDefaultWidths[colIndex] ?? defaultWidthForColumn(datasetColumns[colIndex]);
}

function toggleColumnHeaderWidth(colIndex) {
  if (colIndex < 0 || colIndex >= columnWidths.length) {
    return;
  }
  const defaultWidth = defaultWidthForColumnIndex(colIndex);
  const current = columnWidths[colIndex] ?? defaultWidth;
  columnWidths[colIndex] = current >= MAX_COL_WIDTH ? defaultWidth : MAX_COL_WIDTH;
  applyGridTableWidths();
  updateColumnHeaderExpandState();
}

function updateColumnHeaderExpandState() {
  document.querySelectorAll('#grid-head th[data-col-index]').forEach((th) => {
    const colIndex = Number(th.dataset.colIndex);
    if (!Number.isFinite(colIndex) || colIndex < 0 || colIndex >= datasetColumns.length) {
      return;
    }
    const defaultWidth = defaultWidthForColumnIndex(colIndex);
    const current = columnWidths[colIndex] ?? defaultWidth;
    th.classList.toggle('col-header-expanded', current >= MAX_COL_WIDTH);
  });
}

function getGridColumnWidths() {
  if (columnWidths.length !== datasetColumns.length) {
    columnWidths = datasetColumns.map((col) => defaultWidthForColumn(col));
    columnDefaultWidths = columnWidths.slice();
  }
  return [INDEX_COL_WIDTH, ...columnWidths];
}

function applyGridTableWidths() {
  const widths = getGridColumnWidths();
  const totalWidth = widths.reduce((sum, width) => sum + width, 0);
  const colgroupHtml = widths.map((width, index) =>
    `<col${index === 0 ? ' class="col-index"' : ''} style="width:${width}px" />`).join('');

  for (const tableId of ['grid-head', 'grid']) {
    const table = document.getElementById(tableId);
    if (!table) continue;
    table.style.width = `${totalWidth}px`;
    table.style.minWidth = `${totalWidth}px`;
    let colgroup = table.querySelector('colgroup');
    if (!colgroup) {
      colgroup = document.createElement('colgroup');
      table.prepend(colgroup);
    }
    colgroup.innerHTML = colgroupHtml;
  }
  updateColumnHeaderExpandState();
}

function buildGridHeader() {
  const headHtml = `<th class="col-index">#</th>${
    datasetColumns.filter((column) => column?.name).map((column, colIndex) =>
      `<th class="${columnCellClass(column)}" data-col-index="${colIndex}"` +
      ` title="Double-click to expand or restore column width">` +
      `<span class="col-header-label">${escapeHtml(column.name)}</span>` +
      `<span class="col-resize-handle" data-col-index="${colIndex}" role="separator" aria-orientation="vertical" aria-label="Resize ${escapeHtml(column.name)} column"></span>` +
      `</th>`).join('')}`;

  const headRow = document.querySelector('#grid-head thead tr');
  if (headRow) {
    headRow.innerHTML = headHtml;
  }

  applyGridTableWidths();
}

function setupColumnResizeHandlers() {
  const head = document.getElementById('grid-head');
  if (!head || head.dataset.resizeBound === '1') {
    return;
  }
  head.dataset.resizeBound = '1';

  head.addEventListener('pointerdown', (event) => {
    const handle = event.target.closest('.col-resize-handle');
    if (!handle) return;
    event.preventDefault();
    const colIndex = Number(handle.dataset.colIndex);
    if (!Number.isFinite(colIndex) || colIndex < 0) return;
    columnResizeState = {
      colIndex,
      startX: event.clientX,
      startWidth: columnWidths[colIndex] ?? defaultWidthForColumn(datasetColumns[colIndex]),
      pointerId: event.pointerId,
    };
    handle.setPointerCapture(event.pointerId);
    document.body.classList.add('grid-col-resizing');
  });

  head.addEventListener('pointermove', (event) => {
    if (!columnResizeState || event.pointerId !== columnResizeState.pointerId) {
      return;
    }
    const delta = event.clientX - columnResizeState.startX;
    columnWidths[columnResizeState.colIndex] = Math.min(
      MAX_COL_WIDTH,
      Math.max(MIN_COL_WIDTH, Math.round(columnResizeState.startWidth + delta)),
    );
    applyGridTableWidths();
  });

  head.addEventListener('dblclick', (event) => {
    if (event.target.closest('.col-resize-handle')) {
      return;
    }
    const header = event.target.closest('th[data-col-index]');
    if (!header) {
      return;
    }
    event.preventDefault();
    toggleColumnHeaderWidth(Number(header.dataset.colIndex));
  });

  const finishResize = (event) => {
    if (!columnResizeState || event.pointerId !== columnResizeState.pointerId) {
      return;
    }
    columnResizeState = null;
    document.body.classList.remove('grid-col-resizing');
  };

  head.addEventListener('pointerup', finishResize);
  head.addEventListener('pointercancel', finishResize);
}

function setupGridPanelToggle() {
  const layout = document.querySelector('.layout');
  const btn = document.getElementById('btn-grid-toggle');
  if (!layout || !btn) return;

  btn.addEventListener('click', () => {
    const collapsed = layout.classList.toggle('layout-grid-collapsed');
    btn.textContent = collapsed ? 'Show grid' : 'Hide grid';
    btn.setAttribute('aria-pressed', collapsed ? 'true' : 'false');
    btn.classList.toggle('toggle-active', collapsed);
    btn.title = collapsed
      ? 'Restore the grid panel'
      : 'Hide the grid to give the chart more space';
    if (chart) {
      requestAnimationFrame(() => chart.reflow());
    }
  });
}

function syncGridHeadScroll() {
  const viewport = document.getElementById('grid-viewport');
  const headWrap = document.getElementById('grid-head-wrap');
  if (viewport && headWrap) {
    headWrap.scrollLeft = viewport.scrollLeft;
  }
}

function columnsSchemaKey(columns) {
  return columns
    .filter((col) => col?.name)
    .map((col) => `${col.name}:${col.type ?? 'utf8'}:${col.semantic ?? ''}`)
    .join('|');
}

function applyDatasetColumns(columns, { rebuildChart = true, force = false } = {}) {
  if (!Array.isArray(columns)) {
    return false;
  }
  const nextColumns = columns
    .filter((col) => col?.name)
    .map((col) => ({
      name: col.name,
      type: col.type ?? 'utf8',
      semantic: col.semantic,
    }));
  const changed = force || columnsSchemaKey(nextColumns) !== columnsSchemaKey(datasetColumns);
  datasetColumns = nextColumns;
  if (!changed) {
    return false;
  }
  initializeColumnWidths();
  buildGridHeader();
  renderOverlayInspector();
  if (rebuildChart) {
    chartConfig = inferDefaultChartConfig(datasetColumns);
    populateChartSetupUi();
    if (totalRows > 0 && validateChartConfig().ok) {
      refreshChartForMode();
    }
  }
  return true;
}

function renderOverlayInspector() {
  const caption = document.getElementById('overlay-inspector-caption');
  const empty = document.getElementById('overlay-inspector-empty');
  const tableEl = document.getElementById('overlay-inspector-table');
  const actions = document.getElementById('overlay-inspector-actions');
  const tbody = tableEl?.querySelector('tbody');
  if (!caption || !empty || !tableEl || !tbody) {
    return;
  }

  const table = getTableById(activeDatasetId);
  const overlay = table?.overlays?.find((o) => o.id === activeOverlayId)
    ?? table?.overlays?.find((o) => o.isDefault)
    ?? table?.overlays?.[0];
  const columns = overlay?.columns ?? [];

  if (!table || !overlay || !columns.length) {
    caption.textContent = '';
    empty.classList.remove('hidden');
    tableEl.classList.add('hidden');
    actions?.classList.add('hidden');
    tbody.replaceChildren();
    return;
  }

  caption.textContent =
    `${table.displayName || table.id} · ${overlay?.name ?? overlay?.id ?? 'overlay'} (${overlay?.context ?? 'default'}) — ${columns.length} mapped columns`;
  empty.classList.add('hidden');
  tableEl.classList.remove('hidden');
  actions?.classList.remove('hidden');
  tbody.replaceChildren();

  for (const col of columns) {
    const tr = document.createElement('tr');
    tr.dataset.physical = col.physical;
    tr.dataset.logical = col.logical;

    const typeValue = col.type ?? 'utf8';
    const isDatetime = col.isDatetime === true;

    tr.innerHTML =
      `<td><code>${escapeHtml(col.physical)}</code></td>` +
      `<td class="col-arrow">→</td>` +
      `<td>${escapeHtml(col.logical)}</td>` +
      `<td><select class="overlay-inspector-type" aria-label="Type for ${escapeHtml(col.logical)}">` +
      `<option value="utf8"${typeValue === 'utf8' ? ' selected' : ''}>Text</option>` +
      `<option value="f64"${typeValue === 'f64' ? ' selected' : ''}>Number</option>` +
      `<option value="i32"${typeValue === 'i32' ? ' selected' : ''}>Integer</option>` +
      `</select></td>` +
      `<td><input type="checkbox" class="overlay-inspector-datetime" ` +
      `${isDatetime ? 'checked' : ''} ${typeValue !== 'f64' ? 'disabled' : ''} /></td>`;

    const typeSelect = tr.querySelector('.overlay-inspector-type');
    const datetimeCheck = tr.querySelector('.overlay-inspector-datetime');
    typeSelect?.addEventListener('change', () => {
      if (datetimeCheck) {
        datetimeCheck.disabled = typeSelect.value !== 'f64';
        if (datetimeCheck.disabled) {
          datetimeCheck.checked = false;
        }
      }
    });
    tbody.appendChild(tr);
  }
}

function readOverlayInspectorEdits() {
  const tbody = document.querySelector('#overlay-inspector-table tbody');
  if (!tbody) {
    return { columns: [], types: [], semantics: [] };
  }

  const columns = [];
  const types = [];
  const semantics = [];
  for (const tr of tbody.querySelectorAll('tr')) {
    const column = tr.dataset.logical || tr.dataset.physical;
    if (!column) {
      continue;
    }
    const typeSelect = tr.querySelector('.overlay-inspector-type');
    const datetimeCheck = tr.querySelector('.overlay-inspector-datetime');
    const type = typeSelect?.value ?? 'utf8';
    const isDatetime = datetimeCheck?.checked && type === 'f64';
    columns.push(column);
    types.push(type);
    semantics.push(isDatetime ? 'datetime' : '');
  }
  return { columns, types, semantics };
}

function applyOverlayInspectorEdits() {
  const { columns, types, semantics } = readOverlayInspectorEdits();
  if (!columns.length) {
    setStatus('No overlay columns to apply');
    return;
  }
  postControl({
    op: 'updateOverlayBulk',
    tableId: getDatasetId(),
    overlayId: getOverlayId(),
    columns,
    types,
    semantics,
  });
  setStatus(`Applying overlay types for ${columns.length} column(s)…`);
}

function getTableById(tableId) {
  return projectTables.find((t) => t.id === tableId);
}

function linkableResultTables() {
  return projectTables.filter((t) => t.hasFileOrigin !== false || t.kind === 'result');
}

function sourceTableCandidates(excludeId) {
  return projectTables.filter((t) => t.id !== excludeId);
}

function joinStrategyLabel(strategy) {
  if (strategy === 'source_row_id') {
    return 'source row id';
  }
  if (strategy === 'row_index') {
    return 'row order';
  }
  return 'column match';
}

function relationshipJoinLabel(rel) {
  const strategy = rel.joinSpec?.strategy ?? 'column_match';
  return `${rel.fromName || rel.from} → ${rel.toName || rel.to} (${joinStrategyLabel(strategy)})`;
}

function updateLinkStrategyVisibility(prefix = 'link') {
  const strategy = document.getElementById(`${prefix}-strategy-picker`)?.value ?? 'column_match';
  const showColumns = strategy === 'column_match';
  const showResultOnly = strategy === 'source_row_id';
  document.getElementById(`${prefix}-result-col-label`)?.classList.toggle('is-hidden', !showColumns && !showResultOnly);
  document.getElementById(`${prefix}-source-col-label`)?.classList.toggle('is-hidden', !showColumns);
  if (prefix === 'link' || prefix === 'link-dialog') {
    document.getElementById(`${prefix}-result-col-label`)?.classList.toggle('is-hidden', strategy === 'row_index');
  }
}

function fillColumnSelect(select, columns, selected = '') {
  if (!select) {
    return;
  }
  select.replaceChildren();
  for (const name of columns) {
    const opt = document.createElement('option');
    opt.value = name;
    opt.textContent = name;
    opt.selected = name === selected;
    select.appendChild(opt);
  }
}

function applyJoinSpecToControls(prefix, spec, resultHeaders, sourceHeaders) {
  const strategyPicker = document.getElementById(`${prefix}-strategy-picker`);
  if (strategyPicker && spec?.strategy) {
    strategyPicker.value = spec.strategy;
  }
  updateLinkStrategyVisibility(prefix);
  const resultCol = spec?.resultJoinColumn ?? spec?.resultColumn ?? resultHeaders[0] ?? '';
  const sourceCol = spec?.sourceJoinColumn ?? spec?.sourceColumn ?? sourceHeaders[0] ?? '';
  fillColumnSelect(document.getElementById(`${prefix}-result-col-picker`), resultHeaders, resultCol);
  fillColumnSelect(document.getElementById(`${prefix}-source-col-picker`), sourceHeaders, sourceCol);
}

function buildJoinSpecFromControls(prefix) {
  const strategy = document.getElementById(`${prefix}-strategy-picker`)?.value ?? 'column_match';
  if (strategy === 'row_index') {
    return { strategy: 'row_index' };
  }
  if (strategy === 'source_row_id') {
    return {
      strategy: 'source_row_id',
      resultColumn: document.getElementById(`${prefix}-result-col-picker`)?.value ?? '',
      sourceColumn: '_row_id',
    };
  }
  return {
    strategy: 'column_match',
    resultJoinColumn: document.getElementById(`${prefix}-result-col-picker`)?.value ?? '',
    sourceJoinColumn: document.getElementById(`${prefix}-source-col-picker`)?.value ?? '',
  };
}

function requestJoinKeyProposals(resultTableId, sourceTableId, prefix = 'link') {
  if (!resultTableId || !sourceTableId) {
    return;
  }
  linkProposalPrefix = prefix;
  postControl({
    op: 'proposeJoinKeys',
    resultTableId,
    sourceTableId,
  });
}

function onJoinKeysProposed(data) {
  linkJoinProposals = data;
  const prefix = linkProposalPrefix || 'link';
  const resultTable = getTableById(data.resultTableId);
  const sourceTable = getTableById(data.sourceTableId);
  const resultHeaders = resultTable?.physicalColumns?.length
    ? resultTable.physicalColumns
    : (pendingImportResult?.headers ?? datasetColumns.map((c) => c.name));
  const sourceHeaders = sourceTable?.physicalColumns ?? [];
  const recommended = data.recommended ?? data.proposals?.[0] ?? {};
  const spec = {
    strategy: recommended.strategy ?? 'column_match',
    resultJoinColumn: recommended.resultJoinColumn,
    sourceJoinColumn: recommended.sourceJoinColumn,
    resultColumn: recommended.resultColumn,
    sourceColumn: recommended.sourceColumn,
  };
  applyJoinSpecToControls(prefix, spec, resultHeaders, sourceHeaders);
  const hintId = prefix === 'import-result'
    ? 'import-result-join-hint'
    : prefix === 'link-dialog'
      ? 'link-dialog-hint'
      : null;
  const hint = hintId ? document.getElementById(hintId) : null;
  if (hint && data.proposals?.[0]?.label) {
    hint.textContent = data.proposals[0].label;
    if (spec.strategy === 'row_index') {
      hint.textContent += ' — assumes result rows align 1:1 with source row order.';
    }
  }
}

function tableParticipatesInJoin(tableId) {
  return projectRelationships.some(
    (rel) => rel.kind === 'join_on' && (rel.from === tableId || rel.to === tableId),
  );
}

function overlayContextBadge(context) {
  switch (context) {
  case 'chart': return 'chart';
  case 'join': return 'join';
  case 'raw_text': return 'raw';
  default: return context || 'default';
  }
}

function toggleExplorerTableExpanded(tableId) {
  if (explorerExpandedTables.has(tableId)) {
    explorerExpandedTables.delete(tableId);
  } else {
    explorerExpandedTables.add(tableId);
  }
  renderProjectExplorer();
}

function renderExplorerTableGroup(containerId, kind) {
  const container = document.getElementById(containerId);
  if (!container) {
    return;
  }
  container.replaceChildren();
  const tables = projectTables.filter((t) => t.kind === kind);
  if (!tables.length) {
    const empty = document.createElement('li');
    empty.className = 'explorer-tree-empty';
    empty.textContent = kind === 'source' ? 'No source tables' : 'No result tables';
    container.appendChild(empty);
    return;
  }

  for (const table of tables) {
    container.appendChild(buildExplorerTableEntry(table));
  }
}

function buildExplorerTableEntry(table) {
  const expanded = explorerExpandedTables.has(table.id) || table.id === activeDatasetId;
  if (table.id === activeDatasetId && !explorerExpandedTables.has(table.id)) {
    explorerExpandedTables.add(table.id);
  }

  const tableLi = document.createElement('li');
  const tableRow = document.createElement('div');
  tableRow.className = `explorer-table-row${table.id === activeDatasetId ? ' is-active' : ''}`;
  tableRow.title = table.id;

  const expand = document.createElement('span');
  expand.className = 'explorer-expand';
  expand.textContent = expanded ? '▼' : '▶';
  expand.addEventListener('click', (event) => {
    event.stopPropagation();
    toggleExplorerTableExpanded(table.id);
  });

  const name = document.createElement('span');
  name.className = 'explorer-table-name';
  name.textContent = table.displayName || table.id;

  const meta = document.createElement('span');
  meta.className = 'explorer-meta';
  meta.textContent = `${(table.rowCount ?? 0).toLocaleString()} rows`;

  tableRow.appendChild(expand);
  tableRow.appendChild(name);
  tableRow.appendChild(meta);
  if (table.kind !== 'joined' && tableParticipatesInJoin(table.id)) {
    const badge = document.createElement('span');
    badge.className = 'explorer-badge badge-join';
    badge.textContent = 'linked';
    badge.title = 'Participates in a join relationship';
    tableRow.appendChild(badge);
  }
  tableRow.addEventListener('click', () => {
    explorerExpandedTables.add(table.id);
    const overlayId = table.id === activeDatasetId
      ? activeOverlayId
      : defaultOverlayForTable(table.id);
    setActiveTable(table.id, overlayId || defaultOverlayForTable(table.id));
  });
  tableLi.appendChild(tableRow);

  if (expanded && table.overlays?.length) {
    const overlayList = document.createElement('ul');
    overlayList.className = 'explorer-tree';
    for (const overlay of table.overlays) {
      const overlayLi = document.createElement('li');
      const overlayRow = document.createElement('div');
      const isActiveOverlay = table.id === activeDatasetId && overlay.id === activeOverlayId;
      overlayRow.className = `explorer-overlay-row${isActiveOverlay ? ' is-active' : ''}`;
      overlayRow.textContent = `${overlay?.name ?? overlay?.id ?? 'overlay'} (${overlayContextBadge(overlay?.context)})`;
      overlayRow.title = overlay.id;
      overlayRow.addEventListener('click', (event) => {
        event.stopPropagation();
        if (table.id !== activeDatasetId) {
          setActiveTable(table.id, overlay.id);
        } else {
          setOverlay(overlay.id);
        }
      });
      overlayLi.appendChild(overlayRow);
      overlayList.appendChild(overlayLi);
    }
    tableLi.appendChild(overlayList);
  }
  return tableLi;
}

function joinedTableForRelationship(relationshipId) {
  return projectTables.find((t) => t.kind === 'joined' && t.joinRelationshipId === relationshipId) ?? null;
}

function openJoinView(relationshipId) {
  if (!relationshipId) {
    setStatus('Cannot build joined view — missing relationship id');
    return;
  }
  setDataMapViewActive(false);
  setOverlayInspectorViewActive(false);
  prepareDatasetSwitch();
  pendingOpenJoinRelId = relationshipId;
  setStatus('Building joined view…');
  postControl({ op: 'openJoinView', relationshipId });
}

function renderExplorerJoinedViews() {
  const container = document.getElementById('explorer-joined');
  if (!container) {
    return;
  }
  container.replaceChildren();
  const joinRels = projectRelationships.filter((rel) => rel.kind === 'join_on');
  if (!joinRels.length) {
    const empty = document.createElement('li');
    empty.className = 'explorer-tree-empty';
    empty.textContent = 'No joins — link a result table first';
    container.appendChild(empty);
    return;
  }
  for (const rel of joinRels) {
    const joined = joinedTableForRelationship(rel.id);
    if (joined) {
      container.appendChild(buildExplorerTableEntry(joined));
      continue;
    }
    const li = document.createElement('li');
    const row = document.createElement('div');
    row.className = 'explorer-table-row explorer-joined-pending';
    row.title = 'Build a combined view of these joined tables';

    const name = document.createElement('span');
    name.className = 'explorer-table-name';
    name.textContent = `${rel.fromName || rel.from} ⋈ ${rel.toName || rel.to}`;

    const meta = document.createElement('span');
    meta.className = 'explorer-meta';
    meta.textContent = 'click to build';

    row.appendChild(name);
    row.appendChild(meta);
    row.addEventListener('click', () => openJoinView(rel.id));
    li.appendChild(row);
    container.appendChild(li);
  }
}

function formatRelationshipLabel(rel) {
  if (rel.kind === 'join_on') {
    const spec = rel.joinSpec ?? {};
    const strategy = spec.strategy ?? 'column_match';
    let detail = joinStrategyLabel(strategy);
    if (strategy === 'column_match' && spec.resultJoinColumn && spec.sourceJoinColumn) {
      detail += `: ${spec.resultJoinColumn} = ${spec.sourceJoinColumn}`;
    } else if (strategy === 'source_row_id' && spec.resultColumn) {
      detail += `: ${spec.resultColumn} → _row_id`;
    }
    return `${rel.fromName || rel.from} → ${rel.toName || rel.to} (${detail})`;
  }
  if (rel.kind === 'derived_from') {
    return `${rel.fromName || rel.from} derived from ${rel.toName || rel.to}`;
  }
  return `${rel.fromName || rel.from} → ${rel.toName || rel.to}`;
}

function renderExplorerRelationships() {
  const container = document.getElementById('explorer-relationships');
  if (!container) {
    return;
  }
  container.replaceChildren();
  if (!projectRelationships.length) {
    const empty = document.createElement('li');
    empty.className = 'explorer-tree-empty';
    empty.textContent = 'No relationships — use Link result…';
    container.appendChild(empty);
    return;
  }

  for (const rel of projectRelationships) {
    const li = document.createElement('li');
    const row = document.createElement('div');
    row.className = 'explorer-rel-row';

    const label = document.createElement('span');
    label.className = 'explorer-rel-label';
    label.textContent = formatRelationshipLabel(rel);

    const actions = document.createElement('div');
    actions.className = 'explorer-rel-actions';

    if (rel.kind === 'join_on') {
      const editBtn = document.createElement('button');
      editBtn.type = 'button';
      editBtn.textContent = 'Edit';
      editBtn.addEventListener('click', () => openLinkDialog({ relationshipId: rel.id }));
      actions.appendChild(editBtn);

      const viewBtn = document.createElement('button');
      viewBtn.type = 'button';
      viewBtn.textContent = 'View';
      viewBtn.title = 'Open the combined source + result view for this join';
      viewBtn.addEventListener('click', () => {
        const joined = joinedTableForRelationship(rel.id);
        if (joined) {
          setActiveTable(joined.id, defaultOverlayForTable(joined.id));
        } else {
          openJoinView(rel.id);
        }
      });
      actions.appendChild(viewBtn);

      const unlinkBtn = document.createElement('button');
      unlinkBtn.type = 'button';
      unlinkBtn.textContent = 'Unlink';
      unlinkBtn.addEventListener('click', () => {
        postControl({ op: 'unlinkRelationship', relationshipId: rel.id });
      });
      actions.appendChild(unlinkBtn);
    }

    row.appendChild(label);
    row.appendChild(actions);
    li.appendChild(row);
    container.appendChild(li);
  }
}

function renderProjectExplorer() {
  renderExplorerTableGroup('explorer-sources', 'source');
  renderExplorerTableGroup('explorer-results', 'result');
  renderExplorerJoinedViews();
  renderExplorerRelationships();
  renderDataMap();
  renderOverlayInspector();
}

function getDefaultOverlayForTable(table) {
  return table?.overlays?.find((o) => o.isDefault) ?? table?.overlays?.[0];
}

function measureDataMapCard(table) {
  const overlay = getDefaultOverlayForTable(table);
  const colCount = Math.min(overlay?.columns?.length ?? 0, 8);
  const extraCols = (overlay?.columns?.length ?? 0) > 8 ? 1 : 0;
  const height = 52 + (colCount + extraCols) * 14;
  return { width: 220, height, overlay };
}

function renderDataMap() {
  const svg = document.getElementById('data-map-svg');
  if (!svg) {
    return;
  }
  while (svg.firstChild) {
    svg.removeChild(svg.firstChild);
  }

  const sources = projectTables.filter((t) => t.kind === 'source');
  const results = projectTables.filter((t) => t.kind === 'result');
  const joinedTables = projectTables.filter((t) => t.kind === 'joined');
  if (!sources.length && !results.length) {
    svg.setAttribute('viewBox', '0 0 800 200');
    const text = document.createElementNS('http://www.w3.org/2000/svg', 'text');
    text.setAttribute('x', '40');
    text.setAttribute('y', '80');
    text.setAttribute('fill', '#6b7d90');
    text.textContent = 'Import or load data to see the relationship map.';
    svg.appendChild(text);
    return;
  }

  const cardPositions = new Map();
  const cardGap = 24;
  const leftX = 40;
  const rightX = 420;
  const joinedX = 800;
  let leftY = 40;
  let rightY = 40;
  let joinedY = 40;

  const defs = document.createElementNS('http://www.w3.org/2000/svg', 'defs');
  const marker = document.createElementNS('http://www.w3.org/2000/svg', 'marker');
  marker.setAttribute('id', 'arrowhead');
  marker.setAttribute('markerWidth', '8');
  marker.setAttribute('markerHeight', '8');
  marker.setAttribute('refX', '6');
  marker.setAttribute('refY', '3');
  marker.setAttribute('orient', 'auto');
  const markerPath = document.createElementNS('http://www.w3.org/2000/svg', 'path');
  markerPath.setAttribute('d', 'M0,0 L0,6 L6,3 z');
  markerPath.setAttribute('fill', '#4da3ff');
  marker.appendChild(markerPath);
  defs.appendChild(marker);
  svg.appendChild(defs);

  const createCard = (table, x, y) => {
    const { width, height, overlay } = measureDataMapCard(table);
    const g = document.createElementNS('http://www.w3.org/2000/svg', 'g');
    g.classList.add('data-map-card');
    if (table.id === activeDatasetId) {
      g.classList.add('is-active');
    }
    g.dataset.tableId = table.id;

    const rect = document.createElementNS('http://www.w3.org/2000/svg', 'rect');
    rect.classList.add('card-bg');
    rect.setAttribute('x', String(x));
    rect.setAttribute('y', String(y));
    rect.setAttribute('width', String(width));
    rect.setAttribute('height', String(height));
    rect.setAttribute('rx', '8');
    g.appendChild(rect);

    const title = document.createElementNS('http://www.w3.org/2000/svg', 'text');
    title.setAttribute('x', String(x + 12));
    title.setAttribute('y', String(y + 20));
    title.textContent = table.displayName || table.id;
    g.appendChild(title);

    const meta = document.createElementNS('http://www.w3.org/2000/svg', 'text');
    meta.classList.add('card-meta');
    meta.setAttribute('x', String(x + 12));
    meta.setAttribute('y', String(y + 36));
    meta.textContent = `${table.kind} · ${(table.rowCount ?? 0).toLocaleString()} rows`;
    g.appendChild(meta);

    const cols = overlay?.columns ?? [];
    const maxShow = 8;
    cols.slice(0, maxShow).forEach((col, index) => {
      if (!col?.logical) {
        return;
      }
      const colText = document.createElementNS('http://www.w3.org/2000/svg', 'text');
      colText.classList.add('card-col');
      colText.setAttribute('x', String(x + 12));
      colText.setAttribute('y', String(y + 52 + index * 14));
      const typeGlyph = col.type === 'f64' ? '#' : col.type === 'i32' ? 'n' : 'T';
      colText.textContent = `${typeGlyph} ${col.logical}${col.physical !== col.logical ? ` ← ${col.physical}` : ''}`;
      g.appendChild(colText);
    });
    if (cols.length > maxShow) {
      const more = document.createElementNS('http://www.w3.org/2000/svg', 'text');
      more.classList.add('card-col');
      more.setAttribute('x', String(x + 12));
      more.setAttribute('y', String(y + 52 + maxShow * 14));
      more.textContent = `+ ${cols.length - maxShow} more columns`;
      g.appendChild(more);
    }

    g.addEventListener('click', () => {
      setActiveTable(table.id, defaultOverlayForTable(table.id));
    });
    svg.appendChild(g);
    cardPositions.set(table.id, { x, y, width, height, cx: x + width / 2, cy: y + height / 2 });
    return height;
  };

  for (const table of sources) {
    const h = createCard(table, leftX, leftY);
    leftY += h + cardGap;
  }
  for (const table of results) {
    const h = createCard(table, rightX, rightY);
    rightY += h + cardGap;
  }
  for (const table of joinedTables) {
    const h = createCard(table, joinedX, joinedY);
    joinedY += h + cardGap;
  }

  const maxY = Math.max(leftY, rightY, joinedY, 300);
  svg.setAttribute('viewBox', `0 0 ${joinedTables.length ? 1100 : 720} ${maxY + 40}`);

  for (const joined of joinedTables) {
    const rel = projectRelationships.find((r) => r.id === joined.joinRelationshipId);
    const joinedPos = cardPositions.get(joined.id);
    if (!rel || !joinedPos) {
      continue;
    }
    for (const parentId of [rel.from, rel.to]) {
      const parentPos = cardPositions.get(parentId);
      if (!parentPos) {
        continue;
      }
      const x1 = parentPos.x + parentPos.width;
      const y1 = parentPos.cy;
      const x2 = joinedPos.x;
      const y2 = joinedPos.cy;
      const midX = (x1 + x2) / 2;
      const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
      path.classList.add('data-map-edge', 'derived-edge');
      path.setAttribute('d', `M ${x1} ${y1} C ${midX} ${y1}, ${midX} ${y2}, ${x2} ${y2}`);
      svg.appendChild(path);
    }
  }

  for (const rel of projectRelationships) {
    const fromPos = cardPositions.get(rel.from);
    const toPos = cardPositions.get(rel.to);
    if (!fromPos || !toPos) {
      continue;
    }
    const x1 = fromPos.x;
    const y1 = fromPos.cy;
    const x2 = toPos.x + toPos.width;
    const y2 = toPos.cy;
    const midX = (x1 + x2) / 2;

    const path = document.createElementNS('http://www.w3.org/2000/svg', 'path');
    path.classList.add('data-map-edge');
    path.classList.add(rel.kind === 'derived_from' ? 'derived-edge' : 'join-edge');
    path.setAttribute('d', `M ${x1} ${y1} C ${midX} ${y1}, ${midX} ${y2}, ${x2} ${y2}`);
    if (rel.kind === 'join_on') {
      path.setAttribute('marker-end', 'url(#arrowhead)');
      path.dataset.relationshipId = rel.id;
      path.addEventListener('click', (event) => {
        event.stopPropagation();
        openLinkDialog({ relationshipId: rel.id });
      });
    }
    svg.appendChild(path);

    const label = document.createElementNS('http://www.w3.org/2000/svg', 'text');
    label.classList.add('data-map-edge-label');
    label.setAttribute('x', String(midX));
    label.setAttribute('y', String((y1 + y2) / 2 - 6));
    label.setAttribute('text-anchor', 'middle');
    label.textContent = rel.kind === 'join_on'
      ? joinStrategyLabel(rel.joinSpec?.strategy ?? 'column_match')
      : 'derived';
    svg.appendChild(label);
  }
}

function setDataMapViewActive(active, { skipPeerUpdate = false } = {}) {
  dataMapViewActive = active;
  if (active && !skipPeerUpdate) {
    setOverlayInspectorViewActive(false, { skipPeerUpdate: true });
  }
  const mainColumn = document.querySelector('.main-column');
  const dataMap = document.getElementById('data-map');
  const btn = document.getElementById('btn-data-map-toggle');
  if (mainColumn) {
    mainColumn.classList.toggle('view-data-map', active);
  }
  if (dataMap) {
    dataMap.classList.toggle('hidden', !active);
    dataMap.hidden = !active;
    dataMap.setAttribute('aria-hidden', active ? 'false' : 'true');
  }
  if (btn) {
    btn.classList.toggle('toggle-active', active);
    btn.setAttribute('aria-pressed', active ? 'true' : 'false');
    btn.textContent = active ? 'Chart + grid' : 'Data map';
  }
  if (active) {
    renderDataMap();
    if (chart) {
      setTimeout(() => chart.reflow(), 0);
    }
  } else if (chart) {
    chart.reflow();
  }
}

function setOverlayInspectorViewActive(active, { skipPeerUpdate = false } = {}) {
  overlayInspectorViewActive = active;
  if (active && !skipPeerUpdate) {
    setDataMapViewActive(false, { skipPeerUpdate: true });
  }
  const mainColumn = document.querySelector('.main-column');
  const panel = document.getElementById('overlay-inspector');
  const btn = document.getElementById('btn-overlay-inspector-toggle');
  if (mainColumn) {
    mainColumn.classList.toggle('view-overlay-inspector', active);
  }
  if (panel) {
    panel.classList.toggle('is-collapsed', !active);
  }
  if (btn) {
    btn.classList.toggle('toggle-active', active);
    btn.setAttribute('aria-pressed', active ? 'true' : 'false');
    btn.textContent = active ? 'Chart + grid' : 'Overlay mapping';
  }
  renderOverlayInspector();
  if (!active && chart) {
    chart.reflow();
  }
}

function toggleDataMapView() {
  setDataMapViewActive(!dataMapViewActive);
}

function toggleOverlayInspectorView() {
  setOverlayInspectorViewActive(!overlayInspectorViewActive);
}

function openLinkDialog(options = {}) {
  const panel = document.getElementById('link-dialog');
  if (!panel) {
    return;
  }
  editingLinkRelationshipId = options.relationshipId ?? '';
  panel.classList.remove('hidden');
  panel.hidden = false;
  panel.setAttribute('aria-hidden', 'false');

  const rel = editingLinkRelationshipId
    ? projectRelationships.find((r) => r.id === editingLinkRelationshipId)
    : null;
  populateLinkDialog(rel?.from ?? options.resultTableId ?? activeDatasetId, rel?.to ?? options.sourceTableId ?? '');
  document.getElementById('link-dialog-title').textContent =
    rel ? 'Edit join relationship' : 'Link result to source';
}

function hideLinkDialog() {
  const panel = document.getElementById('link-dialog');
  if (!panel) {
    return;
  }
  panel.classList.add('hidden');
  panel.hidden = true;
  panel.setAttribute('aria-hidden', 'true');
  editingLinkRelationshipId = '';
}

function populateLinkDialog(resultTableId = '', sourceTableId = '') {
  const resultPicker = document.getElementById('link-dialog-result-picker');
  const sourcePicker = document.getElementById('link-dialog-source-picker');
  if (!resultPicker || !sourcePicker) {
    return;
  }

  const resolvedResultId = resultTableId || activeDatasetId;
  resultPicker.replaceChildren();
  for (const table of linkableResultTables()) {
    const opt = document.createElement('option');
    opt.value = table.id;
    opt.textContent = `${table.displayName || table.id} (${table.rowCount ?? 0})`;
    opt.selected = table.id === resolvedResultId;
    resultPicker.appendChild(opt);
  }

  const selectedResultId = resultPicker.value || resolvedResultId;
  sourcePicker.replaceChildren();
  const blank = document.createElement('option');
  blank.value = '';
  blank.textContent = 'Select source…';
  sourcePicker.appendChild(blank);
  for (const table of sourceTableCandidates(selectedResultId)) {
    const opt = document.createElement('option');
    opt.value = table.id;
    opt.textContent = `${table.displayName || table.id} (${table.rowCount ?? 0})`;
    opt.selected = table.id === sourceTableId;
    sourcePicker.appendChild(opt);
  }

  const existingJoin = editingLinkRelationshipId
    ? projectRelationships.find((r) => r.id === editingLinkRelationshipId)
    : projectRelationships.find(
      (r) => r.kind === 'join_on' && r.from === selectedResultId && r.to === sourcePicker.value,
    ) ?? projectRelationships.find((r) => r.kind === 'join_on' && r.from === selectedResultId);

  if (existingJoin) {
    if (!sourcePicker.value) {
      sourcePicker.value = existingJoin.to;
    }
    if (existingJoin.joinSpec) {
      const resultTable = getTableById(selectedResultId);
      const sourceTable = getTableById(existingJoin.to);
      applyJoinSpecToControls(
        'link-dialog',
        existingJoin.joinSpec,
        resultTable?.physicalColumns ?? [],
        sourceTable?.physicalColumns ?? [],
      );
    }
  } else if (sourcePicker.value) {
    requestJoinKeyProposals(selectedResultId, sourcePicker.value, 'link-dialog');
  } else {
    updateLinkStrategyVisibility('link-dialog');
  }
}

function renderLinkPanelPickers() {
  populateLinkDialog();
}

function applyLinkToSource() {
  const resultTableId = document.getElementById('link-dialog-result-picker')?.value || activeDatasetId;
  const sourceTableId = document.getElementById('link-dialog-source-picker')?.value;
  if (!resultTableId || !sourceTableId) {
    setStatus('Select result and source tables to link');
    return;
  }
  postControl({
    op: 'linkToSource',
    resultTableId,
    sourceTableId,
    toOverlayId: 'ov_default',
    ...buildJoinSpecFromControls('link-dialog'),
  });
  hideLinkDialog();
}

function updateLinkRelationship() {
  const resultTableId = document.getElementById('link-dialog-result-picker')?.value || activeDatasetId;
  const sourceTableId = document.getElementById('link-dialog-source-picker')?.value;
  const rel = editingLinkRelationshipId
    ? projectRelationships.find((r) => r.id === editingLinkRelationshipId)
    : projectRelationships.find(
      (r) => r.kind === 'join_on' && r.from === resultTableId && r.to === sourceTableId,
    );
  if (!rel) {
    setStatus('No existing join to update — use Link instead');
    return;
  }
  postControl({
    op: 'updateRelationship',
    relationshipId: rel.id,
    ...buildJoinSpecFromControls('link-dialog'),
  });
  hideLinkDialog();
}

function unlinkLinkRelationship() {
  const resultTableId = document.getElementById('link-dialog-result-picker')?.value || activeDatasetId;
  const sourceTableId = document.getElementById('link-dialog-source-picker')?.value;
  const rel = editingLinkRelationshipId
    ? projectRelationships.find((r) => r.id === editingLinkRelationshipId)
    : projectRelationships.find(
      (r) => r.kind === 'join_on' && r.from === resultTableId && r.to === sourceTableId,
    );
  if (!rel) {
    setStatus('No join selected to unlink');
    return;
  }
  postControl({ op: 'unlinkRelationship', relationshipId: rel.id });
  hideLinkDialog();
}

function showImportResultPanel(data) {
  pendingImportResult = data;
  const panel = document.getElementById('import-result-panel');
  if (!panel) {
    return;
  }
  panel.classList.remove('hidden');
  panel.hidden = false;
  panel.setAttribute('aria-hidden', 'false');
  document.getElementById('import-result-detail').textContent =
    `${basename(data.path)} imported as result table. Choose a source to enable drill-down.`;
  const sourcePicker = document.getElementById('import-result-source-picker');
  sourcePicker.replaceChildren();
  const blank = document.createElement('option');
  blank.value = '';
  blank.textContent = 'Select source…';
  sourcePicker.appendChild(blank);
  for (const table of sourceTableCandidates(data.tableId)) {
    const opt = document.createElement('option');
    opt.value = table.id;
    opt.textContent = table.displayName || table.id;
    sourcePicker.appendChild(opt);
  }
  fillColumnSelect(document.getElementById('import-result-result-col-picker'), data.headers ?? []);
  applyJoinSpecToControls('import-result', { strategy: 'column_match' }, data.headers ?? [], []);
  document.getElementById('import-result-join-hint').textContent = '';
}

function hideImportResultPanel() {
  pendingImportResult = null;
  const panel = document.getElementById('import-result-panel');
  if (!panel) {
    return;
  }
  panel.classList.add('hidden');
  panel.hidden = true;
  panel.setAttribute('aria-hidden', 'true');
}

function confirmImportResultLink() {
  if (!pendingImportResult) {
    return;
  }
  const sourceTableId = document.getElementById('import-result-source-picker')?.value;
  if (!sourceTableId) {
    setStatus('Select a source table or skip linking');
    return;
  }
  const joinSpec = buildJoinSpecFromControls('import-result');
  setStatus('Linking result to source…');
  logToHost(
    'info',
    'ImportLink',
    `linkToSource result=${pendingImportResult.tableId} source=${sourceTableId} strategy=${joinSpec.strategy ?? 'column_match'}`,
  );
  postControl({
    op: 'linkToSource',
    resultTableId: pendingImportResult.tableId,
    sourceTableId,
    toOverlayId: 'ov_default',
    ...joinSpec,
  });
}

function skipImportResultLink() {
  if (pendingImportResult?.tableId) {
    setActiveTable(pendingImportResult.tableId);
  }
  hideImportResultPanel();
  setStatus('Result imported without source link');
}

function onDatasetInfo(data) {
  if (data.datasetId) {
    activeDatasetId = data.datasetId;
  }
  renderProjectPickers();
  datasetTotalRows = Number(data.rowCount) || 0;
  totalRows = datasetTotalRows;
  const columns = Array.isArray(data.columns) ? data.columns : [];

  if (totalRows === 0 && columns.length === 0) {
    applyEmptyDatasetUi();
    renderEmptyChart();
    setStatus('Ready — open a file or request demo data');
    return;
  }

  resetDatasetState();
  applyDatasetColumns(columns, { rebuildChart: false });
  chartDatasetColumns = Array.isArray(data.chartColumns) && data.chartColumns.length
    ? data.chartColumns.filter((col) => col?.name).map((col) => ({
      name: col.name,
      type: col.type ?? 'utf8',
      semantic: col.semantic,
    }))
    : columns.filter((col) => col?.name).map((col) => ({
      name: col.name,
      type: col.type ?? 'utf8',
      semantic: col.semantic,
    }));
  chartConfig = inferDefaultChartConfig(columnsForChart());
  populateChartSetupUi();
  if (totalRows > 0 && validateChartConfig().ok) {
    refreshChartForMode();
  }
  initGridScrollSurface();
  const subtitle = document.querySelector('.header-subtitle');
  if (subtitle) {
    const name = data.displayName ? `${data.displayName} · ` : '';
    subtitle.textContent =
      `${name}${totalRows.toLocaleString()} rows · ${datasetColumns.length} columns · overlay ${getOverlayId() || 'default'}`;
  }
}

function onProjectInfo(data) {
  projectTables = Array.isArray(data.tables) ? data.tables : [];
  projectRelationships = Array.isArray(data.relationships) ? data.relationships : [];
  if (data.logFilePath) {
    appLogFilePath = data.logFilePath;
  }
  if (data.activeTableId) {
    activeDatasetId = data.activeTableId;
  }
  if (data.activeOverlayId) {
    activeOverlayId = data.activeOverlayId;
  }
  if (pendingOpenJoinRelId) {
    const joined = joinedTableForRelationship(pendingOpenJoinRelId);
    if (joined) {
      activeDatasetId = joined.id;
      activeOverlayId = defaultOverlayForTable(joined.id) || 'ov_default';
      explorerExpandedTables.add(joined.id);
    }
  }
  renderProjectExplorer();
}

function renderProjectPickers() {
  renderProjectExplorer();
}

function applyOverlayEdit() {
  applyOverlayInspectorEdits();
}

function materializeSummaryTable() {
  if (chartConfig.mode !== 'summary' || !validateSummaryChartConfig().ok) {
    setStatus('Switch to summary mode with a valid group-by configuration first');
    return;
  }
  postControl({
    op: 'materializeSummary',
    datasetId: getDatasetId(),
    overlayId: getOverlayId(),
    mode: 'summary',
    groupBy: chartConfig.categoryColumn,
    splitBy: chartConfig.splitBy ?? '',
    valueColumns: chartConfig.valueColumns,
    aggFuncs: chartConfig.valueColumns.map((name) => chartConfig.valueAggs[name] ?? 'sum'),
    chartType: chartConfig.chartType,
  });
}

function prepareDatasetSwitch() {
  gridFilter = null;
  chartDrillReady = false;
  chartDrillContext = { pointRows: null, xColumn: null, xSemantic: null, sliceOffset: 0, sliceCount: 0 };
  loadedSliceOffset = -1;
  loadedRows = [];
  pendingSliceOffset = 0;
  highlightedGridRow = -1;
  pendingGridDrillRow = -1;
  datasetColumns = [];
  columnWidths = [];
  columnDefaultWidths = [];
  buildGridHeader();
  const tbody = document.querySelector('#grid tbody');
  if (tbody) {
    tbody.replaceChildren();
  }
}

function setActiveTable(tableId, overlayId = '') {
  setOverlayInspectorViewActive(false);
  activeDatasetId = tableId;
  activeOverlayId = overlayId || defaultOverlayForTable(tableId) || activeOverlayId;
  prepareDatasetSwitch();
  renderProjectExplorer();
  postControl({
    op: 'setActiveTable',
    tableId,
    overlayId: activeOverlayId,
  });
}

function setOverlay(overlayId) {
  activeOverlayId = overlayId;
  prepareDatasetSwitch();
  renderProjectExplorer();
  postControl({
    op: 'setOverlay',
    tableId: getDatasetId(),
    overlayId,
  });
}

function setupProjectPickers() {
  setupLinkDialogControls();
  setupImportResultPanelControls();
  setupExplorerControls();
}

function setupExplorerControls() {
  document.getElementById('btn-open-link-dialog')?.addEventListener('click', () => {
    openLinkDialog({ resultTableId: activeDatasetId });
  });
  document.getElementById('btn-data-map-toggle')?.addEventListener('click', toggleDataMapView);
  document.getElementById('btn-overlay-inspector-toggle')?.addEventListener('click', toggleOverlayInspectorView);
  document.getElementById('overlay-inspector-apply')?.addEventListener('click', applyOverlayInspectorEdits);
}

function setupLinkPanelControls() {
  setupLinkDialogControls();
}

function setupLinkDialogControls() {
  document.getElementById('link-dialog-result-picker')?.addEventListener('change', () => {
    populateLinkDialog(document.getElementById('link-dialog-result-picker')?.value);
  });
  document.getElementById('link-dialog-source-picker')?.addEventListener('change', (event) => {
    const resultId = document.getElementById('link-dialog-result-picker')?.value || activeDatasetId;
    if (event.target.value) {
      requestJoinKeyProposals(resultId, event.target.value, 'link-dialog');
    }
  });
  document.getElementById('link-dialog-strategy-picker')?.addEventListener('change', () => {
    updateLinkStrategyVisibility('link-dialog');
  });
  document.getElementById('import-result-strategy-picker')?.addEventListener('change', () => {
    updateLinkStrategyVisibility('import-result');
  });
  document.getElementById('link-dialog-apply')?.addEventListener('click', applyLinkToSource);
  document.getElementById('link-dialog-update')?.addEventListener('click', updateLinkRelationship);
  document.getElementById('link-dialog-unlink')?.addEventListener('click', unlinkLinkRelationship);
  document.getElementById('link-dialog-cancel')?.addEventListener('click', hideLinkDialog);
}

function setupImportResultPanelControls() {
  document.getElementById('import-result-source-picker')?.addEventListener('change', (event) => {
    if (!pendingImportResult || !event.target.value) {
      return;
    }
    requestJoinKeyProposals(pendingImportResult.tableId, event.target.value, 'import-result');
  });
  document.getElementById('import-result-link')?.addEventListener('click', confirmImportResultLink);
  document.getElementById('import-result-skip')?.addEventListener('click', skipImportResultLink);
}

function applyEmptyDatasetUi() {
  resetDatasetState();
  columnWidths = [];
  columnDefaultWidths = [];
  buildGridHeader();
  initGridScrollSurface();
  const tbody = document.querySelector('#grid tbody');
  if (tbody) {
    tbody.replaceChildren();
  }
  document.getElementById('grid-meta').textContent = 'No data loaded';
  const subtitle = document.querySelector('.header-subtitle');
  if (subtitle) {
    subtitle.textContent = 'Open an XLSX file or request demo data to begin';
  }
  document.getElementById('chart-panel-title').textContent = 'Highcharts';
  chartConfig = {
    mode: 'raw',
    categoryColumn: null,
    indexColumn: null,
    transposeHeaders: true,
    splitBy: null,
    valueColumns: [],
    valueAggs: {},
    chartType: 'line',
  };
  populateChartSetupUi();
}

function renderEmptyChart() {
  if (typeof Highcharts === 'undefined') {
    return;
  }

  const title = 'No data loaded';
  chartDrillContext = { pointRows: null, xColumn: null, xSemantic: null, sliceOffset: 0, sliceCount: 0 };
  chartDrillReady = false;
  chartSeriesData = null;
  chartDataMin = 0;
  chartDataMax = 0;
  lastChartRenderKey = '';
  stopChartPlayback();
  resetChartAxisControls();
  setTimeAxisControlsEnabled(false);

  if (!chart) {
    chart = Highcharts.chart('chart', {
      ...baseChartOptions(title),
      series: [{
        name: 'No data',
        data: [],
        type: 'line',
        color: '#4da3ff',
      }],
    });
  } else {
    chart.setTitle({ text: title });
    if (chart.series[0]) {
      chart.series[0].setData([], false, false, false);
      chart.series[0].update({ name: 'No data' }, false);
    }
    chart.redraw();
  }
}

function formatCell(value, column) {
  if (value == null || (typeof value === 'number' && Number.isNaN(value))) return '';
  if (column?.type === 'f64' && column?.semantic === 'datetime') return formatTimestamp(value);
  if (column?.type === 'f64') return formatValue(value);
  if (column?.type === 'i32') return Number(value).toLocaleString();
  return String(value);
}

function sliceStartForRow(row) {
  return Math.floor(row / GRID_SLICE_ROWS) * GRID_SLICE_ROWS;
}

function getVisibleRowRange() {
  const viewport = document.getElementById('grid-viewport');
  const rowHeight = measuredRowHeight;
  const first = Math.max(0, Math.floor(viewport.scrollTop / rowHeight));
  const visible = Math.ceil(viewport.clientHeight / rowHeight);
  const last = Math.min(totalRows - 1, first + visible + ROW_OVERSCAN);
  return { first: Math.max(0, first - ROW_OVERSCAN), last };
}

function initGridScrollSurface() {
  document.getElementById('grid-spacer').style.height = `${totalRows * measuredRowHeight}px`;
}

function formatTimestamp(ms) {
  return new Date(ms).toISOString().replace('T', ' ').replace('.000Z', ' UTC');
}

function formatValue(value) {
  return Number(value).toLocaleString(undefined, { minimumFractionDigits: 2, maximumFractionDigits: 2 });
}

function formatChartRangeLabel(min, max, xSemantic) {
  if (xSemantic === 'datetime') {
    return `${formatTimestamp(min)} – ${formatTimestamp(max)}`;
  }
  return `${Number(min).toLocaleString()} – ${Number(max).toLocaleString()}`;
}

function gridFilterLabelText() {
  if (!gridFilter) return '';
  const parts = [];
  if (gridFilter.groupBy) {
    let label = `${gridFilter.groupBy} = ${gridFilter.groupValue}`;
    if (gridFilter.splitBy && gridFilter.splitValue) {
      label += `, ${gridFilter.splitBy} = ${gridFilter.splitValue}`;
    }
    parts.push(label);
  }
  if (gridFilter.rangeColumn && gridFilter.rangeMin != null && gridFilter.rangeMax != null) {
    const rangeLabel = formatChartRangeLabel(
      gridFilter.rangeMin,
      gridFilter.rangeMax,
      chartDrillContext.xSemantic,
    );
    parts.push(`${gridFilter.rangeColumn} in ${rangeLabel}`);
  }
  if (gridFilter.sourceRows?.length) {
    parts.push(`${gridFilter.sourceRows.length.toLocaleString()} chart points`);
  }
  return parts.join('; ');
}

function updateGridMeta(firstVisible, sliceOffset) {
  const metaEl = document.getElementById('grid-meta');
  if (!metaEl) return;

  const filterLabel = gridFilterLabelText();
  if (filterLabel) {
    const count = gridFilter.filteredTotal ?? totalRows;
    metaEl.innerHTML =
      `<span class="grid-filter-label">Filtered: ${escapeHtml(filterLabel)} (${count.toLocaleString()} rows)</span>` +
      `<button type="button" id="btn-clear-grid-filter" class="grid-filter-clear">Clear filter</button>`;
    document.getElementById('btn-clear-grid-filter')?.addEventListener('click', clearGridFilter);
    return;
  }

  const sliceEnd = Math.min(sliceOffset + GRID_SLICE_ROWS - 1, Math.max(0, totalRows - 1));
  metaEl.textContent =
    `View row ${firstVisible.toLocaleString()} · buffer ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()} of ${totalRows.toLocaleString()}`;
}

function updateGridFilterUi() {
  const { first } = getVisibleRowRange();
  updateGridMeta(first, loadedSliceOffset >= 0 ? loadedSliceOffset : 0);
}

function clearGridFilter() {
  if (!gridFilter) return;
  gridFilter = null;
  totalRows = datasetTotalRows;
  loadedSliceOffset = -1;
  pendingSliceOffset = 0;
  highlightedGridRow = -1;
  pendingChartDrillSourceRow = -1;
  const viewport = document.getElementById('grid-viewport');
  if (viewport) viewport.scrollTop = 0;
  initGridScrollSurface();
  if (isChartZoomed()) {
    resetChartZoomVisual();
  } else {
    hideChartResetZoomButton();
  }
  requestSlice(0);
  setStatus('Grid filter cleared');
}

function isChartAxisAtFullRange(min, max) {
  updateChartDataExtents();
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) {
    return true;
  }
  if (min == null || max == null) {
    return true;
  }
  return (max - min) >= fullSpan * 0.999;
}

function clearChartRangeGridFilter() {
  const hadZoomFilter = gridFilter?.rangeColumn || gridFilter?.sourceRows?.length;
  if (!hadZoomFilter) {
    return;
  }
  if (gridFilter.groupBy) {
    gridFilter = {
      groupBy: gridFilter.groupBy,
      groupValue: gridFilter.groupValue,
      splitBy: gridFilter.splitBy,
      splitValue: gridFilter.splitValue,
    };
    loadedSliceOffset = -1;
    pendingSliceOffset = 0;
    highlightedGridRow = -1;
    pendingChartDrillSourceRow = -1;
    requestSlice(0);
    setStatus('Chart zoom filter cleared');
    return;
  }
  clearGridFilter();
}

function applySummaryGridFilter(category, splitValue) {
  const ctx = chartDrillContext;
  if (!ctx.groupByColumn) {
    setStatus('Cannot filter grid — missing group-by column metadata');
    return;
  }

  gridFilter = {
    groupBy: ctx.groupByColumn,
    groupValue: category,
    splitBy: splitValue && ctx.splitByColumn ? ctx.splitByColumn : null,
    splitValue: splitValue && ctx.splitByColumn ? splitValue : null,
  };

  revealGridPanel();
  loadedSliceOffset = -1;
  pendingSliceOffset = 0;
  highlightedGridRow = -1;
  const viewport = document.getElementById('grid-viewport');
  if (viewport) viewport.scrollTop = 0;
  initGridScrollSurface();
  requestSlice(0);

  let statusDetail = `${ctx.groupByColumn} = ${category}`;
  if (gridFilter.splitBy) {
    statusDetail += `, ${gridFilter.splitBy} = ${splitValue}`;
  }
  setStatus(`Filtering grid to ${statusDetail}…`);
}

function renderGridCell(value, column) {
  const cls = columnCellClass(column);
  const text = formatCell(value, column);
  if (cls === 'col-text') {
    return (
      `<td class="col-text">` +
      `<div class="col-text-scroller" tabindex="0" title="${escapeHtml(text)}">` +
      `<span class="col-text-value">${escapeHtml(text)}</span></div></td>`
    );
  }
  return `<td class="${cls}">${escapeHtml(text)}</td>`;
}

function renderVisibleWindow() {
  const table = document.getElementById('grid');
  const tbody = table.querySelector('tbody');
  const { first, last } = getVisibleRowRange();

  if (loadedSliceOffset < 0 || loadedRows.length === 0) {
    return;
  }

  const sliceEnd = loadedSliceOffset + loadedRows.length - 1;
  if (first > sliceEnd || last < loadedSliceOffset) {
    ensureSliceForRow(first);
    return;
  }

  const localStart = Math.max(0, first - loadedSliceOffset);
  const localEnd = Math.min(loadedRows.length, last - loadedSliceOffset + 1);

  table.style.transform = `translateY(${first * measuredRowHeight}px)`;

  const frag = document.createDocumentFragment();
  for (let local = localStart; local < localEnd; local++) {
    const row = loadedRows[local];
    const globalIndex = loadedSliceOffset + local;
    const tr = document.createElement('tr');
    if (globalIndex === highlightedGridRow) {
      tr.classList.add('grid-row-highlighted');
    }
    tr.innerHTML =
      `<td class="col-index">${globalIndex.toLocaleString()}</td>` +
      row.cells.map((value, colIndex) =>
        renderGridCell(value, datasetColumns[colIndex])).join('');
    tr.addEventListener('click', () => {
      highlightedGridRow = globalIndex;
      renderVisibleWindow();
    });
    frag.appendChild(tr);
  }
  tbody.replaceChildren(frag);

  const sampleRow = tbody.querySelector('tr');
  if (sampleRow) {
    const h = sampleRow.getBoundingClientRect().height;
    if (h > 0 && Math.abs(h - measuredRowHeight) > 0.5) {
      measuredRowHeight = h;
      initGridScrollSurface();
      table.style.transform = `translateY(${first * measuredRowHeight}px)`;
    }
  }

  updateGridMeta(first, loadedSliceOffset);
}

function loadedSliceEnd() {
  return loadedSliceOffset >= 0 && loadedRows.length > 0
    ? loadedSliceOffset + loadedRows.length - 1
    : -1;
}

function resolveSliceStartForRow(row) {
  let sliceStart = sliceStartForRow(row);
  const sliceEnd = loadedSliceEnd();
  if (loadedSliceOffset >= 0 && sliceStart === loadedSliceOffset && sliceEnd >= 0 && row > sliceEnd) {
    sliceStart = loadedSliceOffset + loadedRows.length;
  }
  return sliceStart;
}

function ensureSliceForRow(row) {
  if (totalRows <= 0) {
    return;
  }

  const sliceEnd = loadedSliceEnd();
  if (sliceEnd >= 0 && row >= loadedSliceOffset && row <= sliceEnd) {
    return;
  }

  const sliceStart = resolveSliceStartForRow(row);
  if (sliceStart >= totalRows) {
    return;
  }
  if (sliceStart === loadedSliceOffset && loadedRows.length > 0) {
    return;
  }
  if (sliceStart === pendingSliceOffset) {
    return;
  }

  pendingSliceOffset = sliceStart;
  setStatus(`Requesting rows ${sliceStart.toLocaleString()}–${Math.min(sliceStart + GRID_SLICE_ROWS - 1, totalRows - 1).toLocaleString()}…`);
  requestSlice(sliceStart);
  if (chartMode === 'slice') {
    requestChartWindow(sliceStart);
  }
}

function onGridSliceLoaded(payload, meta = null) {
  // Ignore late-decoded buffers from a table that is no longer active.
  if (meta?.datasetId && activeDatasetId && meta.datasetId !== activeDatasetId) {
    if (!pendingOpenJoinRelId) {
      return;
    }
    activeDatasetId = meta.datasetId;
  }
  if (pendingSliceOffset >= 0 && payload.sliceOffset !== pendingSliceOffset) {
    return;
  }
  if (Array.isArray(payload.columns) && payload.columns.length > 0) {
    applyDatasetColumns(payload.columns, { rebuildChart: false, force: true });
  }
  loadedSliceOffset = payload.sliceOffset;
  loadedRows = payload.rows;
  gridSourceRowIds = Array.isArray(payload.sourceRowIndices) ? payload.sourceRowIndices : [];
  pendingSliceOffset = -1;

  if (payload.filter) {
    gridFilter = {
      groupBy: payload.filter.groupBy || null,
      groupValue: payload.filter.groupValue || null,
      splitBy: payload.filter.splitBy || null,
      splitValue: payload.filter.splitValue || null,
      filteredTotal: payload.filteredTotal ?? payload.rowCount,
      rangeColumn: payload.filter.rangeColumn || gridFilter?.rangeColumn || null,
      rangeMin: payload.filter.rangeMin ?? gridFilter?.rangeMin ?? null,
      rangeMax: payload.filter.rangeMax ?? gridFilter?.rangeMax ?? null,
      rangeOverlayId: gridFilter?.rangeOverlayId ?? null,
      sourceRows: gridFilter?.sourceRows ?? null,
    };
    totalRows = gridFilter.filteredTotal ?? totalRows;
  } else if (!gridFilter) {
    totalRows = datasetTotalRows;
  }

  renderVisibleWindow();

  const highlightFilteredRow = meta?.highlightFilteredRow;
  if (pendingChartDrillSourceRow >= 0) {
    const wanted = pendingChartDrillSourceRow;
    pendingChartDrillSourceRow = -1;
    if (highlightFilteredRow == null || highlightFilteredRow < 0) {
      const pointIndex = chartDrillContext.pointRows?.indexOf(wanted);
      const msg = `No matching grid row for chart point (sourceRow=${wanted}, pointIndex=${pointIndex})`;
      setStatus('No matching grid row for this chart point');
      logToHost('warn', 'ChartDrill', msg);
    }
  }
  if (highlightFilteredRow != null && highlightFilteredRow >= 0) {
    const targetSlice = sliceStartForRow(highlightFilteredRow);
    if (loadedSliceOffset !== targetSlice) {
      pendingGridDrillRow = highlightFilteredRow;
      pendingSliceOffset = targetSlice;
      requestSlice(targetSlice);
      return;
    }
    pendingGridDrillRow = -1;
    highlightedGridRow = highlightFilteredRow;
    scrollGridToRow(highlightFilteredRow);
    renderVisibleWindow();
    const filterLabel = gridFilterLabelText();
    setStatus(filterLabel
      ? `Grid filtered to ${filterLabel}, row ${highlightFilteredRow.toLocaleString()} highlighted`
      : `Showing grid row ${highlightFilteredRow.toLocaleString()}`);
  } else if (pendingGridDrillRow >= 0) {
    const row = pendingGridDrillRow;
    pendingGridDrillRow = -1;
    highlightedGridRow = row;
    scrollGridToRow(row);
    renderVisibleWindow();
    setStatus(`Showing grid row ${row.toLocaleString()}`);
  } else if (gridFilterLabelText()) {
    const count = gridFilter.filteredTotal ?? totalRows;
    setStatus(`Grid filtered to ${gridFilterLabelText()} (${count.toLocaleString()} rows)`);
  } else {
    setStatus(`Loaded rows ${loadedSliceOffset.toLocaleString()}–${(loadedSliceOffset + payload.rowCount - 1).toLocaleString()}`);
  }
}

function scrollGridToRow(rowIndex) {
  const viewport = document.getElementById('grid-viewport');
  if (!viewport) {
    return;
  }
  const maxScroll = Math.max(0, totalRows * measuredRowHeight - viewport.clientHeight);
  const centered = rowIndex * measuredRowHeight - (viewport.clientHeight - measuredRowHeight) / 2;
  viewport.scrollTop = Math.max(0, Math.min(centered, maxScroll));
}

function revealGridPanel() {
  const layout = document.querySelector('.layout');
  if (layout?.classList.contains('layout-grid-collapsed')) {
    document.getElementById('btn-grid-toggle')?.click();
  }
}

function resolveChartPointRow(point) {
  const ctx = chartDrillContext;
  const pointIndex = point.index;
  if (Array.isArray(ctx.pointRows) && pointIndex >= 0 && pointIndex < ctx.pointRows.length) {
    return ctx.pointRows[pointIndex];
  }
  if (!ctx.xSemantic) {
    return Math.round(point.x);
  }
  return null;
}

function drillDownToGridRow(rowIndex) {
  if (!Number.isFinite(rowIndex) || rowIndex < 0 || rowIndex >= totalRows) {
    return false;
  }

  revealGridPanel();
  highlightedGridRow = rowIndex;
  const targetSlice = sliceStartForRow(rowIndex);

  if (loadedSliceOffset !== targetSlice || loadedRows.length === 0) {
    pendingGridDrillRow = rowIndex;
    pendingSliceOffset = targetSlice;
    requestSlice(targetSlice);
    return true;
  }

  scrollGridToRow(rowIndex);
  renderVisibleWindow();
  return true;
}

function chartRangeColumn() {
  return chartDrillContext.xColumn ?? chartConfig.categoryColumn ?? null;
}

function sampleChartXValues(maxSamples = 50) {
  const data = chartSeriesData;
  if (!data?.length) {
    return [];
  }
  const step = Math.max(1, Math.floor(data.length / maxSamples));
  const xs = [];
  for (let i = 0; i < data.length; i += step) {
    const point = data[i];
    const x = Array.isArray(point) ? point[0] : (point && typeof point === 'object' ? point.x : NaN);
    if (Number.isFinite(x)) {
      xs.push(x);
    }
  }
  return xs;
}

function resolveChartFilterRange(axisMin, axisMax) {
  const xs = sampleChartXValues();
  if (!xs.length) {
    return { min: axisMin, max: axisMax };
  }
  const dataMin = Math.min(...xs);
  const dataMax = Math.max(...xs);
  const dataMs = dataMax > 1e11;
  const axisMs = axisMax > 1e11;

  if (chartDrillContext.xSemantic === 'datetime' && dataMs !== axisMs) {
    if (!dataMs && axisMs) {
      const toSerial = (ms) => ms / 86400000.0 + 25569.0;
      return { min: toSerial(axisMin), max: toSerial(axisMax) };
    }
    if (dataMs && !axisMs) {
      const toMs = (serial) => (serial - 25569.0) * 86400000.0;
      return { min: toMs(axisMin), max: toMs(axisMax) };
    }
  }

  const overlap = axisMax >= dataMin && axisMin <= dataMax;
  if (!overlap && chartDrillContext.xSemantic === 'datetime') {
    if (!dataMs && axisMs) {
      const toSerial = (ms) => ms / 86400000.0 + 25569.0;
      return { min: toSerial(axisMin), max: toSerial(axisMax) };
    }
  }

  if (!overlap && chartDrillContext.xSemantic === 'linear') {
    updateChartDataExtents();
    const fullSpan = chartDataMax - chartDataMin;
    if (fullSpan > 0 && Number.isFinite(axisMin) && Number.isFinite(axisMax)) {
      const lo = Math.max(chartDataMin, Math.min(axisMin, axisMax));
      const hi = Math.min(chartDataMax, Math.max(axisMin, axisMax));
      if (lo <= hi) {
        return { min: lo, max: hi };
      }
      const t0 = (Math.min(axisMin, axisMax) - chartDataMin) / fullSpan;
      const t1 = (Math.max(axisMin, axisMax) - chartDataMin) / fullSpan;
      const loT = Math.max(0, Math.min(1, Math.min(t0, t1)));
      const hiT = Math.max(0, Math.min(1, Math.max(t0, t1)));
      if (hiT > loT) {
        return {
          min: chartDataMin + loT * fullSpan,
          max: chartDataMin + hiT * fullSpan,
        };
      }
    }
  }

  return { min: axisMin, max: axisMax };
}

function chartUsesPointRowFilter() {
  return Array.isArray(chartDrillContext.pointRows) && chartDrillContext.pointRows.length > 0;
}

function collectChartSourceRowsInRange(min, max) {
  const data = chartSeriesData;
  const ctx = chartDrillContext;
  if (!data?.length || !Array.isArray(ctx.pointRows) || !ctx.pointRows.length) {
    return null;
  }
  const lo = Math.min(min, max);
  const hi = Math.max(min, max);
  const sourceRows = [];
  const seen = new Set();
  for (let i = 0; i < data.length; i++) {
    const point = data[i];
    const x = Array.isArray(point) ? point[0] : point?.x;
    if (!Number.isFinite(x) || x < lo || x > hi) {
      continue;
    }
    if (i >= ctx.pointRows.length) {
      continue;
    }
    const row = ctx.pointRows[i];
    if (!seen.has(row)) {
      seen.add(row);
      sourceRows.push(row);
    }
  }
  return sourceRows.length ? sourceRows : null;
}

function sameSourceRowFilter(sourceRows) {
  if (!gridFilter?.sourceRows?.length || !sourceRows?.length) {
    return false;
  }
  if (gridFilter.sourceRows.length !== sourceRows.length) {
    return false;
  }
  const a = gridFilter.sourceRows.slice().sort((x, y) => x - y);
  const b = sourceRows.slice().sort((x, y) => x - y);
  for (let i = 0; i < a.length; i++) {
    if (a[i] !== b[i]) {
      return false;
    }
  }
  return true;
}

function applyChartPointGridFilter(sourceRows, highlightSourceRow, { resetScroll = true } = {}) {
  if (!sourceRows?.length) {
    setStatus('No chart points in the selected range');
    return;
  }

  gridFilter = {
    groupBy: gridFilter?.groupBy ?? null,
    groupValue: gridFilter?.groupValue ?? null,
    splitBy: gridFilter?.splitBy ?? null,
    splitValue: gridFilter?.splitValue ?? null,
    sourceRows,
  };
  if (highlightSourceRow != null && highlightSourceRow >= 0) {
    gridFilter.highlightSourceRow = highlightSourceRow;
  }

  revealGridPanel();
  loadedSliceOffset = -1;
  pendingSliceOffset = 0;
  highlightedGridRow = -1;
  pendingGridDrillRow = -1;
  if (resetScroll) {
    const viewport = document.getElementById('grid-viewport');
    if (viewport) viewport.scrollTop = 0;
    initGridScrollSurface();
  }
  requestSlice(0);
  setStatus(`Filtering grid to ${sourceRows.length.toLocaleString()} chart points…`);
}

function applyChartRangeGridFilter(min, max, highlightSourceRow, { resetScroll = true } = {}) {
  const rangeColumn = chartRangeColumn();
  if (!rangeColumn) {
    setStatus('Cannot filter grid — missing X column metadata');
    return;
  }

  gridFilter = {
    groupBy: gridFilter?.groupBy ?? null,
    groupValue: gridFilter?.groupValue ?? null,
    splitBy: gridFilter?.splitBy ?? null,
    splitValue: gridFilter?.splitValue ?? null,
    rangeColumn,
    rangeMin: min,
    rangeMax: max,
    rangeOverlayId: getChartOverlayId() || null,
  };
  if (highlightSourceRow != null && highlightSourceRow >= 0) {
    gridFilter.highlightSourceRow = highlightSourceRow;
  }

  revealGridPanel();
  loadedSliceOffset = -1;
  pendingSliceOffset = 0;
  highlightedGridRow = -1;
  pendingGridDrillRow = -1;
  if (resetScroll) {
    const viewport = document.getElementById('grid-viewport');
    if (viewport) viewport.scrollTop = 0;
    initGridScrollSurface();
  }
  requestSlice(0);

  const rangeLabel = formatChartRangeLabel(min, max, chartDrillContext.xSemantic);
  setStatus(`Filtering grid to ${rangeColumn} in ${rangeLabel}…`);
}

function onChartAxisRangeChanged(min, max, trigger) {
  if (!chartDrillReady) {
    return;
  }
  if (trigger === 'reset' || trigger === 'resetZoom') {
    clearChartRangeGridFilter();
    return;
  }
  if (trigger !== 'zoom' && trigger !== 'pan') {
    if (isChartAxisAtFullRange(min, max)) {
      clearChartRangeGridFilter();
    }
    return;
  }
  if (chartDrillContext.summary) {
    return;
  }

  updateChartDataExtents();
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) {
    return;
  }

  const zoomed = min != null && max != null && (max - min) < fullSpan * 0.999;
  if (!zoomed) {
    clearChartRangeGridFilter();
    return;
  }

  if (chartUsesPointRowFilter()) {
    const sourceRows = collectChartSourceRowsInRange(min, max);
    if (!sourceRows) {
      setStatus('No chart points in the selected range');
      return;
    }
    if (sameSourceRowFilter(sourceRows)) {
      return;
    }
    applyChartPointGridFilter(sourceRows, null, { resetScroll: !gridFilter?.sourceRows?.length });
    return;
  }

  const rangeColumn = chartRangeColumn();
  if (!rangeColumn || chartDrillContext.xIsRowIndex) {
    return;
  }
  if (chartDrillContext.xSemantic !== 'datetime' && chartDrillContext.xSemantic !== 'linear') {
    return;
  }

  const { min: filterMin, max: filterMax } = resolveChartFilterRange(min, max);
  const wasRangeFiltered = gridFilter?.rangeColumn === rangeColumn;
  if (wasRangeFiltered
    && gridFilter.rangeMin === filterMin
    && gridFilter.rangeMax === filterMax) {
    return;
  }

  applyChartRangeGridFilter(filterMin, filterMax, null, { resetScroll: !wasRangeFiltered });
}

function drillDownToChartSourceRow(sourceRow) {
  if (!Number.isFinite(sourceRow) || sourceRow < 0) {
    return false;
  }

  revealGridPanel();

  const hasZoomFilter = gridFilter?.rangeColumn || gridFilter?.sourceRows?.length;
  const useHighlight = hasZoomFilter || chartUsesPointRowFilter();

  if (useHighlight) {
    gridFilter = {
      groupBy: gridFilter?.groupBy ?? null,
      groupValue: gridFilter?.groupValue ?? null,
      splitBy: gridFilter?.splitBy ?? null,
      splitValue: gridFilter?.splitValue ?? null,
      sourceRows: gridFilter?.sourceRows ?? null,
      rangeColumn: gridFilter?.rangeColumn ?? null,
      rangeMin: gridFilter?.rangeMin ?? null,
      rangeMax: gridFilter?.rangeMax ?? null,
      rangeOverlayId: gridFilter?.rangeOverlayId ?? null,
      filteredTotal: gridFilter?.filteredTotal ?? null,
      highlightSourceRow: sourceRow,
    };
    pendingChartDrillSourceRow = sourceRow;
    highlightedGridRow = -1;
    pendingGridDrillRow = -1;
    pendingSliceOffset = 0;
    requestSlice(0);
    return true;
  }

  const localIdx = gridSourceRowIds.indexOf(sourceRow);
  if (localIdx >= 0 && loadedSliceOffset >= 0) {
    return drillDownToGridRow(loadedSliceOffset + localIdx);
  }

  if (sourceRow < totalRows && drillDownToGridRow(sourceRow)) {
    return true;
  }

  return false;
}

function onXAxisAfterSetExtremes(e) {
  if (chartAxisSync && e.trigger === 'sync') {
    stopChartPlayback();
    syncChartControlsFromAxis();
    if (isChartAxisAtFullRange(e.min, e.max)) {
      clearChartRangeGridFilter();
    }
    return;
  }
  if (chartAxisSync || e.trigger === 'playback') {
    return;
  }
  stopChartPlayback();
  syncChartControlsFromAxis();
  onChartAxisRangeChanged(e.min, e.max, e.trigger);
}

function onChartPointClick(point) {
  if (!point) {
    return;
  }
  if (chartDrillContext.summary) {
    const category = point.name
      ?? chartDrillContext.pointCategories?.[point.index]
      ?? point.category
      ?? `#${point.index}`;

    let splitValue = null;
    if (chartDrillContext.splitByColumn
      && chartDrillContext.chartType !== 'pie'
      && chartDrillContext.seriesCount > 1) {
      splitValue = point.series?.name ?? null;
    }

    applySummaryGridFilter(category, splitValue);
    return;
  }

  const sourceRow = resolveChartPointRow(point);
  if (sourceRow == null) {
    const msg = `No matching grid row for chart point (pointIndex=${point.index}, x=${point.x})`;
    setStatus('No matching grid row for this chart point');
    logToHost('warn', 'ChartDrill', msg);
    return;
  }

  if (!drillDownToChartSourceRow(sourceRow)) {
    const msg = `No matching grid row for chart point (sourceRow=${sourceRow}, totalRows=${totalRows})`;
    setStatus('No matching grid row for this chart point');
    logToHost('warn', 'ChartDrill', msg);
    return;
  }
  if (pendingGridDrillRow < 0 && !gridFilter?.rangeColumn && !gridFilter?.sourceRows?.length) {
    setStatus(`Grid row ${sourceRow.toLocaleString()} (from chart)`);
  }
}

function onViewportScroll() {
  syncGridHeadScroll();
  if (scrollRaf) return;
  scrollRaf = requestAnimationFrame(() => {
    scrollRaf = 0;
    const { first } = getVisibleRowRange();
    ensureSliceForRow(first);
  });
}

function formatDuration(ms) {
  if (ms >= 86400000) return `${(ms / 86400000).toFixed(1)} days`;
  if (ms >= 3600000) return `${(ms / 3600000).toFixed(1)} hours`;
  return `${Math.round(ms / 60000)} min`;
}

function cacheExtentsFromPayload(series) {
  const data = series?.[0]?.data;
  if (!data?.length) return false;
  chartSeriesData = data;
  const first = data[0];
  const last = data[data.length - 1];
  if (first == null || typeof first === 'number') {
    // Category layout: plain values (possibly null); extent is the index range.
    chartDataMin = 0;
    chartDataMax = Math.max(0, data.length - 1);
    return chartDataMax > chartDataMin || data.length > 1;
  }
  chartDataMin = Array.isArray(first) ? first[0] : first.x;
  chartDataMax = Array.isArray(last) ? last[0] : last?.x;
  return Number.isFinite(chartDataMin) && Number.isFinite(chartDataMax) && chartDataMax > chartDataMin;
}

function updateChartDataExtents() {
  if (cacheExtentsFromPayload(chartSeriesData ? [{ data: chartSeriesData }] : null)) {
    return;
  }
  if (!chart?.series[0]) {
    chartDataMin = 0;
    chartDataMax = 0;
    return;
  }

  const series = chart.series[0];
  const ext = series.getExtremes();
  if (Number.isFinite(ext.dataMin) && Number.isFinite(ext.dataMax) && ext.dataMax > ext.dataMin) {
    chartDataMin = ext.dataMin;
    chartDataMax = ext.dataMax;
    return;
  }

  const xData = series.xData;
  if (xData?.length) {
    chartDataMin = xData[0];
    chartDataMax = xData[xData.length - 1];
  }
}

function spanFromGranularity(value) {
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) return fullSpan;
  const minSpan = Math.min(TWELVE_HOURS_MS, fullSpan);
  if (value >= FULL_RANGE_SLIDER) return fullSpan;
  const t = value / FULL_RANGE_SLIDER;
  return minSpan + t * (fullSpan - minSpan);
}

function granularityFromSpan(span) {
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) return FULL_RANGE_SLIDER;
  const minSpan = Math.min(TWELVE_HOURS_MS, fullSpan);
  if (span >= fullSpan * 0.999) return FULL_RANGE_SLIDER;
  const t = (span - minSpan) / (fullSpan - minSpan);
  return Math.round(Math.max(0, Math.min(1, t)) * FULL_RANGE_SLIDER);
}

function updateGranularityLabel(span) {
  const label = document.getElementById('chart-granularity-label');
  if (!label) return;
  const fullSpan = chartDataMax - chartDataMin;
  if (span >= fullSpan * 0.999) {
    label.textContent = 'X window: full range';
  } else {
    label.textContent = `X window: ${formatDuration(span)}`;
  }
}

function applyChartXWindow(span, panRatio, fromPlayback = false) {
  if (!chart) return false;
  updateChartDataExtents();
  if (chartDataMax <= chartDataMin) return false;

  const fullSpan = chartDataMax - chartDataMin;
  const pan = document.getElementById('chart-pan');
  const panLabel = document.getElementById('chart-pan-label');
  const trigger = fromPlayback ? 'playback' : 'sync';
  chartAxisSync = true;

  if (span >= fullSpan * 0.999) {
    chart.xAxis[0].setExtremes(null, null, true, false, { trigger });
    hideChartResetZoomButton();
    clearChartRangeGridFilter();
    if (pan) {
      pan.disabled = true;
      pan.value = '0';
    }
    if (panLabel) panLabel.textContent = 'X scroll';
    updateGranularityLabel(fullSpan);
  } else {
    const travel = fullSpan - span;
    const ratio = Math.max(0, Math.min(1, panRatio));
    const xMin = chartDataMin + ratio * travel;
    const xMax = xMin + span;
    chart.xAxis[0].setExtremes(xMin, xMax, true, false, { trigger });
    if (pan) {
      pan.disabled = false;
      pan.value = String(Math.round(ratio * 100));
    }
    if (panLabel) panLabel.textContent = 'X scroll (or drag chart)';
    updateGranularityLabel(span);
  }

  chartAxisSync = false;
  return pan ? !pan.disabled : false;
}

function applyPanPosition(panRatio, { fromPlayback = false } = {}) {
  const pan = document.getElementById('chart-pan');
  if (pan?.disabled) return false;
  const gran = document.getElementById('chart-granularity');
  const span = spanFromGranularity(Number(gran?.value ?? FULL_RANGE_SLIDER));
  return applyChartXWindow(span, panRatio, fromPlayback);
}

function syncChartControlsFromAxis() {
  if (!chart || chartAxisSync) return;

  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  const panLabel = document.getElementById('chart-pan-label');
  if (!gran && !pan) return;

  const axis = chart.xAxis[0];
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) return;

  const userMin = axis.min;
  const userMax = axis.max;
  if (userMin == null || userMax == null) {
    if (gran) gran.value = String(FULL_RANGE_SLIDER);
    if (pan) {
      pan.disabled = true;
      pan.value = '0';
    }
    updateGranularityLabel(fullSpan);
    return;
  }

  const span = userMax - userMin;
  const travel = fullSpan - span;
  const panRatio = travel > 0 ? (userMin - chartDataMin) / travel : 0;

  chartAxisSync = true;
  if (gran) gran.value = String(granularityFromSpan(span));
  if (pan) {
    pan.value = String(Math.round(Math.max(0, Math.min(1, panRatio)) * 100));
    pan.disabled = span >= fullSpan * 0.999;
  }
  if (panLabel) {
    panLabel.textContent = span >= fullSpan * 0.999 ? 'X scroll' : 'X scroll (or drag chart)';
  }
  updateGranularityLabel(span);
  chartAxisSync = false;
}

function isChartZoomed() {
  if (!chart?.xAxis?.[0]) {
    return false;
  }
  const axis = chart.xAxis[0];
  return !isChartAxisAtFullRange(axis.min, axis.max);
}

function hideChartResetZoomButton() {
  if (!chart?.resetZoomButton) {
    return;
  }
  const btn = chart.resetZoomButton;
  if (typeof btn.hide === 'function') {
    btn.hide();
  }
  if (typeof btn.destroy === 'function') {
    chart.resetZoomButton = btn.destroy();
  } else {
    chart.resetZoomButton = undefined;
  }
}

function resetChartZoomVisual() {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  const panLabel = document.getElementById('chart-pan-label');

  if (!gran && !pan) {
    if (chart?.xAxis?.[0]) {
      chartAxisSync = true;
      chart.xAxis[0].setExtremes(null, null, true, false, { trigger: 'sync' });
      hideChartResetZoomButton();
      chartAxisSync = false;
    }
    return;
  }

  if (gran) gran.value = String(FULL_RANGE_SLIDER);
  if (pan) {
    pan.value = '0';
    pan.disabled = true;
  }
  if (panLabel) panLabel.textContent = 'X scroll';
  updateGranularityLabel(chartDataMax - chartDataMin);
  if (chart?.xAxis?.[0]) {
    chartAxisSync = true;
    chart.xAxis[0].setExtremes(null, null, true, false, { trigger: 'sync' });
    hideChartResetZoomButton();
    chartAxisSync = false;
  }
}

function resetChartAxisControls() {
  clearChartRangeGridFilter();
  resetChartZoomVisual();
}

function onGranularitySliderInput(fromPlayback = false) {
  if (chartAxisSync) return;
  if (!fromPlayback) stopChartPlayback();
  const gran = document.getElementById('chart-granularity');
  const value = Number(gran?.value ?? FULL_RANGE_SLIDER);
  const span = spanFromGranularity(value);
  chartPlaybackPanRatio = Number(document.getElementById('chart-pan')?.value ?? 0) / 100;
  applyChartXWindow(span, chartPlaybackPanRatio, fromPlayback);
}

function onPanSliderInput() {
  const pan = document.getElementById('chart-pan');
  if (chartAxisSync || pan?.disabled) return;
  stopChartPlayback();
  chartPlaybackPanRatio = Number(pan?.value ?? 0) / 100;
  applyPanPosition(chartPlaybackPanRatio);
}

// Chart playback (auto-pan along X). UI removed; logic kept for future reuse.
// Wire up via setupChartPlaybackPanelToggle() + setupChartPlaybackControls() when re-enabled.

function playbackSpeedMultiplier() {
  const speedEl = document.getElementById('chart-playback-speed');
  const speed = speedEl ? Number(speedEl.value) : 50;
  return 0.5 + (speed / 100) * 15.5;
}

function updatePlaybackSpeedLabel() {
  const label = document.getElementById('chart-playback-speed-label');
  if (!label) return;
  const mult = playbackSpeedMultiplier();
  label.textContent = mult >= 10 ? `Speed ${Math.round(mult)}×` : `Speed ${mult.toFixed(1)}×`;
}

function updatePlayButtonUi() {
  const btn = document.getElementById('btn-chart-play');
  if (!btn) return;
  btn.textContent = chartPlaybackActive ? 'Pause' : 'Play';
  btn.setAttribute('aria-pressed', chartPlaybackActive ? 'true' : 'false');
  btn.classList.toggle('toggle-active', chartPlaybackActive);
}

function stopChartPlayback() {
  if (!chartPlaybackActive && !chartPlaybackRaf) return;
  chartPlaybackActive = false;
  chartPlaybackLastTs = 0;
  if (chartPlaybackRaf) {
    cancelAnimationFrame(chartPlaybackRaf);
    chartPlaybackRaf = 0;
  }
  updatePlayButtonUi();
}

function granularityForSpan(targetSpan) {
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) return FULL_RANGE_SLIDER;
  const minSpan = Math.min(TWELVE_HOURS_MS, fullSpan);
  const span = Math.max(minSpan, Math.min(fullSpan, targetSpan));
  if (span >= fullSpan * 0.999) return FULL_RANGE_SLIDER;
  const t = (span - minSpan) / (fullSpan - minSpan);
  return Math.round(Math.max(0, Math.min(1, t)) * FULL_RANGE_SLIDER);
}

function ensurePlaybackWindow() {
  updateChartDataExtents();
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  if (!gran || !pan) {
    return chartDataMax > chartDataMin;
  }

  if (Number(gran.value) >= FULL_RANGE_SLIDER) {
    gran.value = String(granularityForSpan(PLAYBACK_DEFAULT_WINDOW_MS));
    chartPlaybackPanRatio = 0;
    applyChartXWindow(spanFromGranularity(Number(gran.value)), 0, true);
  }

  return !pan.disabled && chartDataMax > chartDataMin;
}

function chartPlaybackTick(now) {
  if (!chartPlaybackActive) return;

  const pan = document.getElementById('chart-pan');
  if (pan?.disabled) {
    if (!ensurePlaybackWindow()) {
      stopChartPlayback();
      setStatus('Zoom in (X window) to enable playback scroll');
      return;
    }
  }

  if (!chartPlaybackLastTs) {
    chartPlaybackLastTs = now;
  }
  const deltaSec = (now - chartPlaybackLastTs) / 1000;
  chartPlaybackLastTs = now;

  const traverseSec = PLAYBACK_TRAVERSE_SEC / playbackSpeedMultiplier();
  chartPlaybackPanRatio += deltaSec / traverseSec;
  if (chartPlaybackPanRatio >= 1) {
    chartPlaybackPanRatio = 0;
  }

  applyPanPosition(chartPlaybackPanRatio, { fromPlayback: true });
  chartPlaybackRaf = requestAnimationFrame(chartPlaybackTick);
}

function startChartPlayback() {
  if (!chart) {
    setStatus('Chart not ready for playback');
    return;
  }
  updateChartDataExtents();
  if (chartDataMax <= chartDataMin) {
    setStatus('Chart not ready for playback');
    return;
  }
  if (!ensurePlaybackWindow()) {
    setStatus('Zoom in (X window) to enable playback scroll');
    return;
  }

  chartPlaybackPanRatio = Number(document.getElementById('chart-pan')?.value ?? 0) / 100;
  chartPlaybackActive = true;
  chartPlaybackLastTs = 0;
  updatePlayButtonUi();
  chartPlaybackRaf = requestAnimationFrame(chartPlaybackTick);
}

function toggleChartPlayback() {
  if (chartPlaybackActive) {
    stopChartPlayback();
  } else {
    startChartPlayback();
  }
}

function setupChartPlaybackPanelToggle() {
  const btn = document.getElementById('btn-chart-playback-toggle');
  const panel = document.getElementById('chart-playback-panel');
  if (!btn || !panel) {
    return;
  }

  btn.addEventListener('click', () => {
    const collapsed = panel.classList.toggle('is-collapsed');
    btn.setAttribute('aria-pressed', collapsed ? 'false' : 'true');
    btn.classList.toggle('toggle-active', !collapsed);
    btn.textContent = collapsed ? 'Playback' : 'Hide playback';
    btn.title = collapsed ? 'Show playback controls' : 'Hide playback controls';
    if (collapsed && chartPlaybackActive) {
      stopChartPlayback();
    }
    if (chart) {
      requestAnimationFrame(() => chart.reflow());
    }
  });
}

function setupChartPlaybackControls() {
  const speed = document.getElementById('chart-playback-speed');
  const playBtn = document.getElementById('btn-chart-play');
  if (!speed || !playBtn) {
    return;
  }
  playBtn.addEventListener('click', toggleChartPlayback);
  speed.addEventListener('input', updatePlaybackSpeedLabel);
  speed.addEventListener('change', updatePlaybackSpeedLabel);
  updatePlaybackSpeedLabel();
  updatePlayButtonUi();
}

function setupChartAxisControls() {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  if (!gran || !pan) {
    return;
  }
  const onGranularity = () => onGranularitySliderInput();
  const onPan = () => onPanSliderInput();
  gran.addEventListener('input', onGranularity);
  gran.addEventListener('change', onGranularity);
  pan.addEventListener('input', onPan);
  pan.addEventListener('change', onPan);
}

function baseChartOptions(title, xSemantic = 'datetime') {
  const axisZoom = xSemantic === 'datetime' || xSemantic === 'linear';
  return {
    chart: {
      backgroundColor: 'transparent',
      panning: { enabled: axisZoom, type: 'x' },
      zooming: { type: axisZoom ? 'x' : undefined, mouseWheel: { enabled: false } },
      events: {
        click(e) {
          const series = this.series[0];
          if (!series) {
            return;
          }
          const point = series.searchPoint(e, true);
          if (point) {
            onChartPointClick(point);
          }
        },
      },
    },
    title: { text: title, style: { color: '#e7ecf3' } },
    plotOptions: {
      series: {
        cursor: 'pointer',
        point: {
          events: {
            click() {
              onChartPointClick(this);
            },
          },
        },
      },
    },
    xAxis: {
      type: 'datetime',
      minRange: TWELVE_HOURS_MS,
      startOnTick: false,
      endOnTick: false,
      labels: { style: { color: '#9aa7b5' } },
      events: {
        afterSetExtremes: onXAxisAfterSetExtremes,
      },
    },
    yAxis: { title: { text: 'Value' }, labels: { style: { color: '#9aa7b5' } } },
    legend: { enabled: true, itemStyle: { color: '#e7ecf3' } },
    credits: { enabled: false },
  };
}

function seriesPointStyle(chartType) {
  const showMarkers = chartType === 'scatter';
  return {
    turboThreshold: 0,
    findNearestPointBy: 'x',
    stickyTracking: true,
    marker: {
      enabled: showMarkers,
      states: { hover: { enabled: true, radius: 6 } },
    },
  };
}

// Maps UI chart type ids to a Highcharts series type + extra series options.
function resolveSeriesType(chartType) {
  switch (chartType) {
  case 'stackedColumn': return { type: 'column', stacking: 'normal' };
  case 'stackedBar': return { type: 'bar', stacking: 'normal' };
  case 'componentsFaceted': return { type: 'line', stacking: undefined };
  default: return { type: chartType, stacking: undefined };
  }
}

function isInvertedChartType(chartType) {
  return chartType === 'bar' || chartType === 'stackedBar';
}

function buildXAxisOptions(xSemantic, categories, chartType) {
  const labelStyle = { style: { color: '#9aa7b5' } };
  if (xSemantic === 'datetime') {
    return {
      type: 'datetime',
      minRange: TWELVE_HOURS_MS,
      startOnTick: false,
      endOnTick: false,
      labels: labelStyle,
      events: {
        afterSetExtremes: onXAxisAfterSetExtremes,
      },
    };
  }
  const categoryTypes = ['column', 'bar', 'stackedColumn', 'stackedBar', 'pie'];
  if (xSemantic === 'category' || (categoryTypes.includes(chartType) && categories?.length)) {
    return {
      type: 'category',
      categories: categories ?? [],
      startOnTick: false,
      endOnTick: false,
      labels: labelStyle,
    };
  }
  return {
    type: 'linear',
    startOnTick: false,
    endOnTick: false,
    labels: labelStyle,
    events: {
      afterSetExtremes: onXAxisAfterSetExtremes,
    },
  };
}

function formatHighchartsSeries(series, chartType, chartMeta) {
  const safeSeries = sanitizeChartSeries(series);
  const { type, stacking } = resolveSeriesType(chartType);

  if (type === 'pie') {
    const categories = Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : [];
    const first = safeSeries[0] ?? { name: 'Series', data: [] };
    return [{
      name: first.name,
      type: 'pie',
      data: first.data.map((v, i) => ({
        name: categories[i] ?? `#${i}`,
        y: Number.isFinite(v) ? v : null,
        color: SERIES_COLORS[i % SERIES_COLORS.length],
      })),
      dataLabels: { enabled: true, style: { color: '#e7ecf3', textOutline: 'none' } },
    }];
  }

  return safeSeries.map((s, i) => ({
    name: s.name,
    type,
    stacking,
    data: s.data,
    color: SERIES_COLORS[i % SERIES_COLORS.length],
    ...seriesPointStyle(chartType),
  }));
}

function sanitizeChartSeries(series) {
  return (Array.isArray(series) ? series : []).filter((s) => s != null).map((s, i) => ({
    name: s.name ?? `Series ${i + 1}`,
    data: Array.isArray(s.data) ? s.data : [],
    type: s.type,
    stacking: s.stacking,
    color: s.color,
  }));
}

function buildFacetedChartOptions(title, series, chartMeta) {
  const safeSeries = sanitizeChartSeries(series);
  const xSemantic = chartMeta?.xSemantic ?? 'linear';
  const categories = Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : null;
  const n = Math.max(safeSeries.length, 1);
  const gap = 2;
  const paneHeight = (100 - gap * (n - 1)) / n;
  const base = baseChartOptions(title, xSemantic);
  const yAxis = safeSeries.map((s, i) => ({
    title: { text: s.name, style: { color: '#9aa7b5' } },
    top: `${i * (paneHeight + gap)}%`,
    height: `${paneHeight}%`,
    offset: 0,
    lineWidth: 1,
    gridLineColor: '#2f4054',
    labels: { style: { color: '#9aa7b5' } },
  }));

  return {
    ...base,
    chart: {
      ...base.chart,
      height: Math.max(480, n * 130),
    },
    xAxis: buildXAxisOptions(xSemantic, categories, 'line'),
    yAxis,
    legend: { enabled: false },
    series: safeSeries.map((s, i) => ({
      name: s.name,
      type: 'line',
      data: s.data,
      yAxis: i,
      color: SERIES_COLORS[i % SERIES_COLORS.length],
      showInLegend: false,
      ...seriesPointStyle('line'),
    })),
  };
}

function buildChartOptions(title, series, chartMeta) {
  const chartType = chartMeta?.chartType ?? 'line';
  if (chartType === 'componentsFaceted') {
    return buildFacetedChartOptions(title, series, chartMeta);
  }
  const xSemantic = chartMeta?.xSemantic ?? 'datetime';
  const categories = Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : null;
  const base = baseChartOptions(title, xSemantic);
  return {
    ...base,
    chart: {
      ...base.chart,
      inverted: isInvertedChartType(chartType),
    },
    xAxis: buildXAxisOptions(xSemantic, categories, chartType),
    series: formatHighchartsSeries(series, chartType, chartMeta),
  };
}

function syncChartSeries(chart, series, chartType, chartMeta) {
  const formatted = formatHighchartsSeries(series, chartType, chartMeta);
  while (chart.series.length > formatted.length) {
    chart.series[chart.series.length - 1].remove(false);
  }
  formatted.forEach((s, i) => {
    if (chart.series[i]) {
      chart.series[i].update({ name: s.name, type: s.type, color: s.color, stacking: s.stacking }, false);
      chart.series[i].setData(s.data, false, false, false);
    } else {
      chart.addSeries(s, false);
    }
  });
}

function renderChart(series, slice, chartMeta) {
  if (typeof Highcharts === 'undefined') {
    setStatus('Highcharts failed to load');
    return;
  }

  const safeSeries = sanitizeChartSeries(series);
  if (!safeSeries.length) {
    renderEmptyChart();
    return;
  }

  const sliceOffset = slice?.offset ?? 0;
  const sliceCount = slice?.count ?? totalRows;
  const isFullDataset = sliceCount >= totalRows;
  const sliceEnd = Math.min(sliceOffset + sliceCount - 1, totalRows - 1);
  const yNames = chartMeta?.yColumns ?? (chartMeta?.yColumn ? [chartMeta.yColumn] : safeSeries.map((s) => s.name));
  const yLabel = yNames.length > 1 ? `${yNames.length} series` : (yNames[0] ?? safeSeries[0]?.name ?? 'value');
  const chartType = chartMeta?.chartType ?? 'line';
  const isSummary = chartMeta?.summary === true;
  const isComponents = chartConfig.mode === 'components';
  const typeLabel = CHART_TYPE_OPTIONS.find((t) => t.id === chartType)?.label
    ?? SUMMARY_CHART_TYPES.find((t) => t.id === chartType)?.label
    ?? COMPONENT_CHART_TYPES.find((t) => t.id === chartType)?.label
    ?? chartType;
  let title;
  if (isSummary) {
    const aggLabel = chartMeta?.aggLabel ?? yLabel;
    title = `${aggLabel} (${typeLabel}, ${totalRows.toLocaleString()} source rows)`;
  } else if (isComponents) {
    title = `${yLabel} (${typeLabel}) — ${totalRows.toLocaleString()} periods, downsampled`;
  } else if (isFullDataset) {
    title = `${yLabel} (${typeLabel}) — full dataset (${totalRows.toLocaleString()} rows, downsampled)`;
  } else {
    title = `${yLabel} (${typeLabel}) — rows ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()} (downsampled)`;
  }

  chartDrillContext = {
    pointRows: Array.isArray(chartMeta?.pointRows) ? chartMeta.pointRows : null,
    xColumn: chartMeta?.xColumn ?? chartConfig.categoryColumn ?? null,
    xSemantic: chartMeta?.xSemantic ?? null,
    xIsRowIndex: chartMeta?.xIsRowIndex === true,
    sliceOffset,
    sliceCount,
    summary: isSummary,
    pointCategories: Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : null,
    aggLabel: chartMeta?.aggLabel ?? null,
    groupByColumn: chartMeta?.groupByColumn ?? null,
    splitByColumn: chartMeta?.splitByColumn ?? null,
    chartType,
    seriesCount: safeSeries.length,
  };
  chartDrillReady = true;

  cacheExtentsFromPayload(safeSeries);
  const granValue = Number(document.getElementById('chart-granularity')?.value ?? FULL_RANGE_SLIDER);
  const panRatio = Number(document.getElementById('chart-pan')?.value ?? 0) / 100;
  const preserveWindow = granValue < FULL_RANGE_SLIDER && isDatetimeChartAxis();

  const renderKey = `${chartType}|${chartMeta?.xSemantic}|${safeSeries.length}|${chartMeta?.pointCategories?.length ?? 0}|${isComponents ? 'c' : isSummary ? 's' : 'r'}`;

  if (!chart || lastChartRenderKey !== renderKey) {
    if (chart) {
      chart.destroy();
    }
    chart = Highcharts.chart('chart', buildChartOptions(title, safeSeries, chartMeta));
    lastChartRenderKey = renderKey;
    stopChartPlayback();
    resetChartAxisControls();
  } else {
    chart.setTitle({ text: title });
    chart.update({ chart: { inverted: chartType === 'bar' } }, false);
    chart.xAxis[0].update(buildXAxisOptions(chartMeta?.xSemantic, chartMeta?.pointCategories, chartType), false);
    syncChartSeries(chart, safeSeries, chartType, chartMeta);
    if (preserveWindow) {
      applyChartXWindow(spanFromGranularity(granValue), panRatio);
    } else {
      stopChartPlayback();
      resetChartAxisControls();
    }
    chart.redraw();
  }

  setTimeAxisControlsEnabled(isDatetimeChartAxis());
  updateChartDataExtents();

  const pointCount = safeSeries[0]?.data?.length ?? 0;
  if (isSummary) {
    setStatus(`Summary chart updated (${pointCount} groups, ${safeSeries.length} series, computed on host)`);
  } else if (isComponents) {
    setStatus(`Components chart updated (${safeSeries.length} series, ${pointCount} pts, downsampled on host)`);
  } else {
    const statusDetail = isFullDataset
      ? `all ${totalRows.toLocaleString()} rows`
      : `rows ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()}`;
    setStatus(`Chart updated (${statusDetail}, ${pointCount} pts, ${safeSeries.length} series)`);
  }
}

function requestSlice(offset, count = GRID_SLICE_ROWS) {
  const payload = { op: 'getSlice', offset, count, datasetId: getDatasetId(), overlayId: getGridOverlayId() };
  if (gridFilter?.groupBy && gridFilter.groupValue) {
    payload.filterGroupBy = gridFilter.groupBy;
    payload.filterGroupValue = gridFilter.groupValue;
    if (gridFilter.splitBy && gridFilter.splitValue) {
      payload.filterSplitBy = gridFilter.splitBy;
      payload.filterSplitValue = gridFilter.splitValue;
    }
  }
  if (gridFilter?.rangeColumn && gridFilter.rangeMin != null && gridFilter.rangeMax != null) {
    payload.filterRangeColumn = gridFilter.rangeColumn;
    payload.filterRangeMin = gridFilter.rangeMin;
    payload.filterRangeMax = gridFilter.rangeMax;
    if (gridFilter.rangeOverlayId) {
      payload.filterRangeOverlayId = gridFilter.rangeOverlayId;
    }
  }
  if (gridFilter?.sourceRows?.length) {
    payload.filterSourceRows = gridFilter.sourceRows;
  }
  if (gridFilter?.highlightSourceRow != null && gridFilter.highlightSourceRow >= 0) {
    payload.highlightSourceRow = gridFilter.highlightSourceRow;
    gridFilter = { ...gridFilter, highlightSourceRow: null };
  }
  postControl(payload);
}

function chartRequestPayload(offset, count) {
  const chartBase = {
    op: 'requestChart',
    offset,
    count,
    datasetId: getDatasetId(),
  };
  if (chartConfig.mode === 'summary') {
    return {
      ...chartBase,
      mode: 'summary',
      groupBy: chartConfig.categoryColumn,
      splitBy: chartConfig.splitBy ?? '',
      valueColumns: chartConfig.valueColumns,
      aggFuncs: chartConfig.valueColumns.map((name) => chartConfig.valueAggs[name] ?? 'sum'),
      chartType: chartConfig.chartType,
    };
  }
  if (chartConfig.mode === 'components') {
    return {
      ...chartBase,
      mode: 'components',
      categoryColumn: chartConfig.categoryColumn ?? '',
      indexColumn: chartConfig.indexColumn ?? '',
      transposeHeaders: chartConfig.transposeHeaders !== false,
      valueColumns: chartConfig.valueColumns,
      chartType: chartConfig.chartType,
    };
  }
  return {
    ...chartBase,
    mode: 'raw',
    categoryColumn: chartConfig.categoryColumn,
    valueColumns: chartConfig.valueColumns,
    chartType: chartConfig.chartType,
  };
}

function requestChartFull() {
  if (!validateChartConfig().ok) return;
  postControl(chartRequestPayload(0, 0));
}

function requestChartWindow(offset, count = GRID_SLICE_ROWS) {
  if (!validateChartConfig().ok) return;
  postControl(chartRequestPayload(offset, count));
}

function currentBufferOffset() {
  if (loadedSliceOffset >= 0) {
    return loadedSliceOffset;
  }
  const { first } = getVisibleRowRange();
  return sliceStartForRow(first);
}

function refreshChartForMode() {
  if (chartMode === 'full') {
    requestChartFull();
  } else {
    requestChartWindow(currentBufferOffset());
  }
}

function updateChartModeUi() {
  const btn = document.getElementById('btn-chart-mode');
  const panelTitle = document.getElementById('chart-panel-title');
  const isSlice = chartMode === 'slice';
  btn.textContent = isSlice ? 'Chart: follow buffer' : 'Chart: all data';
  btn.setAttribute('aria-pressed', isSlice ? 'true' : 'false');
  btn.classList.toggle('toggle-active', isSlice);
  panelTitle.textContent = isSlice ? 'Highcharts (follows grid buffer)' : 'Highcharts (all data)';
}

function toggleChartMode() {
  chartMode = chartMode === 'full' ? 'slice' : 'full';
  updateChartModeUi();
  refreshChartForMode();
}

function parseAdditionalData(event) {
  const raw = event.additionalData ?? event.detail?.additionalData;
  if (raw == null) return {};
  if (typeof raw === 'object') return raw;
  if (typeof raw === 'string' && raw.length) {
    try {
      return JSON.parse(raw);
    } catch {
      return {};
    }
  }
  return {};
}

function onSharedBuffer(event) {
  const meta = parseAdditionalData(event);
  const buffer = typeof event.getBuffer === 'function' ? event.getBuffer() : event.buffer;
  if (!buffer) {
    setStatus('SharedBuffer event missing buffer');
    return;
  }

  if (meta.op === 'readyToWrite') {
    writeBuffers.set(meta.bufferId, buffer);
    if (meta.bufferId === 'ping') {
      setStatus('Ping write buffer ready');
      if (pendingPingWrite) {
        pendingPingWrite = false;
        writePingBuffer();
      }
    }
    return;
  }

  if (meta.op === 'datasetReady') {
    decodeInWorker(buffer, meta).catch((err) => {
      logToHost('error', 'GridDecode', String(err));
      setStatus(String(err));
    });
    return;
  }
}

function setupSharedBufferListener() {
  if (window.chrome?.webview?.addEventListener) {
    window.chrome.webview.addEventListener('sharedbufferreceived', onSharedBuffer);
  } else {
    setStatus('chrome.webview API unavailable');
  }
}

function setupWebMessageListener() {
  if (!window.chrome?.webview?.addEventListener) return;
  window.chrome.webview.addEventListener('message', (event) => {
    let data = event.data;
    if (typeof data === 'string') {
      try { data = JSON.parse(data); } catch { return; }
    }
    if (data.op === 'ack') {
      setStatus(`Host ack ${data.bufferId}: sample=${JSON.stringify(data.sample)}`);
    } else if (data.op === 'readyToRead') {
      setStatus(`Host ready to read ${data.bufferId}`);
    } else if (data.op === 'projectInfo') {
      onProjectInfo(data);
    } else if (data.op === 'datasetInfo') {
      onDatasetInfo(data);
    } else if (data.op === 'chartError') {
      pendingOpenJoinRelId = '';
      const logHint = appLogFilePath ? ` — see ${appLogFilePath}` : '';
      setStatus(`Error: ${data.detail}${logHint}`);
      const hint = document.getElementById('chart-setup-hint');
      if (hint) {
        hint.textContent = data.detail;
        hint.classList.add('is-error');
        hint.classList.remove('is-ok');
      }
    } else if (data.op === 'joinViewOpened') {
      pendingOpenJoinRelId = '';
      if (data.tableId) {
        activeDatasetId = data.tableId;
        activeOverlayId = defaultOverlayForTable(data.tableId) || 'ov_default';
        explorerExpandedTables.add(data.tableId);
      }
      renderProjectExplorer();
      if (loadedSliceOffset < 0 && totalRows > 0) {
        pendingSliceOffset = 0;
        requestSlice(0);
      }
      setStatus('Joined view ready');
    } else if (data.op === 'materialized') {
      setStatus(`Materialized result table ${data.tableId}`);
    } else if (data.op === 'joinKeysProposed') {
      onJoinKeysProposed(data);
    } else if (data.op === 'relationshipLinked') {
      pendingOpenJoinRelId = '';
      if (pendingImportResult) {
        hideImportResultPanel();
      }
      if (data.joinedTableId) {
        setDataMapViewActive(false);
        setOverlayInspectorViewActive(false);
        prepareDatasetSwitch();
        activeDatasetId = data.joinedTableId;
        activeOverlayId = defaultOverlayForTable(data.joinedTableId) || 'ov_default';
        explorerExpandedTables.add(data.joinedTableId);
        renderProjectExplorer();
        pendingSliceOffset = 0;
        requestSlice(0);
        setStatus(`Linked and opened joined view (${data.relationshipId})`);
      } else if (pendingImportResult?.tableId) {
        setActiveTable(pendingImportResult.tableId);
        setStatus(`Linked result to source (${data.relationshipId})`);
      } else {
        setStatus(`Linked result to source (${data.relationshipId})`);
      }
    } else if (data.op === 'relationshipUpdated') {
      setStatus(`Updated join ${data.relationshipId}`);
    } else if (data.op === 'relationshipUnlinked') {
      setStatus(`Removed join ${data.relationshipId}`);
    } else if (data.op === 'importResultReady') {
      showImportResultPanel(data);
      setActiveTable(data.tableId);
    } else if (data.op === 'importStatus') {
      if (data.state === 'loading') {
        setStatus(`Importing ${data.detail}…`);
      } else if (data.state === 'pickSheet') {
        setStatus(`Choose a worksheet from ${basename(data.detail)}`);
      } else if (data.state === 'error') {
        setStatus(`Import failed: ${data.detail}`);
        hideSheetPicker();
      } else if (data.state === 'done') {
        setStatus(`Imported ${data.detail}`);
        hideSheetPicker();
      }
    } else if (data.op === 'xlsxSheets') {
      showSheetPicker(data);
    }
  });
}

function setupTextCellScroll() {
  const viewport = document.getElementById('grid-viewport');
  if (!viewport || viewport.dataset.textScrollBound === '1') {
    return;
  }
  viewport.dataset.textScrollBound = '1';

  viewport.addEventListener('wheel', (event) => {
    const scroller = event.target.closest('.col-text-scroller');
    if (!scroller) {
      return;
    }

    const maxScroll = scroller.scrollWidth - scroller.clientWidth;
    if (maxScroll <= 0) {
      return;
    }

    const delta = Math.abs(event.deltaX) > Math.abs(event.deltaY) ? event.deltaX : event.deltaY;
    const prev = scroller.scrollLeft;
    const next = Math.max(0, Math.min(maxScroll, prev + delta));
    if (next === prev) {
      return;
    }

    scroller.scrollLeft = next;
    event.preventDefault();
    event.stopPropagation();
  }, { passive: false });
}

function setupGridVirtualScroll() {
  initGridScrollSurface();
  document.getElementById('grid-viewport').addEventListener('scroll', onViewportScroll, { passive: true });
  setupTextCellScroll();
}

function writePingBuffer() {
  const buf = writeBuffers.get('ping');
  if (!buf) {
    pendingPingWrite = true;
    postControl({ op: 'requestWriteBuffers' });
    setStatus('Requesting ping write buffer…');
    return;
  }
  const view = new Float64Array(buf);
  view[0] = Math.random() * 1000;
  view[1] = Math.random() * 1000;
  postControl({ op: 'bufferFilled', bufferId: 'ping', byteLength: 16, datasetId: getDatasetId() });
  setStatus('Posted bufferFilled for ping');
}

async function requestViaHostObject() {
  if (!window.chrome?.webview?.hostObjects?.nativeHost) {
    setStatus('nativeHost not available');
    return;
  }
  const result = await window.chrome.webview.hostObjects.nativeHost.requestDataset(getDatasetId());
  setStatus(`Host object ack: ${result}`);
}

function setupClientErrorLogging() {
  window.addEventListener('error', (event) => {
    const where = event.filename
      ? `${event.filename}:${event.lineno ?? 0}:${event.colno ?? 0}`
      : 'unknown';
    const detail = `${event.message || 'Unknown window error'} @ ${where}${event.error?.stack ? `\n${event.error.stack}` : ''}`;
    logToHost('error', 'Window', detail);
  });
  window.addEventListener('unhandledrejection', (event) => {
    logToHost('error', 'Promise', String(event.reason ?? 'Unhandled rejection'));
  });
}

document.getElementById('btn-request').addEventListener('click', requestViaHostObject);
document.getElementById('btn-chart-mode').addEventListener('click', toggleChartMode);
document.getElementById('btn-write').addEventListener('click', writePingBuffer);
document.getElementById('btn-materialize-summary')?.addEventListener('click', materializeSummaryTable);

setupSharedBufferListener();
setupWebMessageListener();
setupGridVirtualScroll();
setupColumnResizeHandlers();
setupGridPanelToggle();
setupChartAxisControls();
setupChartSetupControls();
setupSheetPickerControls();
setupProjectPickers();
setupClientErrorLogging();
applyEmptyDatasetUi();
renderEmptyChart();
updateChartModeUi();
window.addEventListener('resize', () => { if (chart) chart.reflow(); });

postControl({ op: 'ready' });
