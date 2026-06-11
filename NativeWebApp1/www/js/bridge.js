import { decodeColumnarBuffer } from './columnar.js';

const GRID_SLICE_ROWS = 5000;
let totalRows = 0;
let datasetTotalRows = 0;
let datasetColumns = [];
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
let chartDrillContext = {
  pointRows: null,
  xSemantic: null,
  sliceOffset: 0,
  sliceCount: 0,
};

let gridFilter = null; // { groupBy, groupValue, splitBy?, splitValue?, filteredTotal? }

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
  const names = columns.map((c) => c.name.toLowerCase());
  const hintHits = DECOMP_COMPONENT_HINTS.filter((h) => names.includes(h)).length;
  if (hintHits >= 2) {
    return true;
  }
  const valueCols = columns.filter(isValueColumn);
  const hasTextCategory = columns.some((c) => c.type === 'utf8');
  return valueCols.length >= 2 && valueCols.length === columns.length && !hasTextCategory;
}

function inferComponentsChartConfig(columns) {
  const valueCandidates = columns.filter(isValueColumn);
  const indexColumn = columns.find((c) => c.name.toLowerCase() === 'ds')?.name
    ?? columns.find((c) => c.semantic === 'datetime')?.name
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
  if (looksLikeDecomposition(columns)) {
    return inferComponentsChartConfig(columns);
  }

  const categoryCandidates = columns.filter(isCategoryEligible);
  const valueCandidates = columns.filter(isValueColumn);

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

  const catCol = columns.find((c) => c.name === categoryColumn);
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
  const col = datasetColumns.find((c) => c.name === name);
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
  if (!chartConfig.categoryColumn) {
    return { ok: false, message: 'Select a category (X) column.' };
  }
  if (!chartConfig.valueColumns.length) {
    return { ok: false, message: 'Select at least one numeric value column.' };
  }

  const catCol = datasetColumns.find((c) => c.name === chartConfig.categoryColumn);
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
    const col = datasetColumns.find((c) => c.name === name);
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
    const col = datasetColumns.find((c) => c.name === name);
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
  if (chartConfig.transposeHeaders) {
    if (!chartConfig.valueColumns.length) {
      return { ok: false, message: 'Select at least one component column (wide layout).' };
    }
    for (const name of chartConfig.valueColumns) {
      const col = datasetColumns.find((c) => c.name === name);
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
    const catCol = datasetColumns.find((c) => c.name === chartConfig.categoryColumn);
    if (!catCol || catCol.type !== 'utf8') {
      return { ok: false, message: 'Component column must be text.' };
    }
    const valCol = datasetColumns.find((c) => c.name === chartConfig.valueColumns[0]);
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

  for (const col of datasetColumns.filter(isCategoryEligible)) {
    const opt = document.createElement('option');
    opt.value = col.name;
    const kind = col.type === 'utf8' ? 'text' : col.semantic === 'datetime' ? 'date' : 'numeric';
    opt.textContent = `${col.name} (${kind})`;
    categorySelect.appendChild(opt);
  }

  if (chartConfig.categoryColumn && datasetColumns.some((c) => c.name === chartConfig.categoryColumn)) {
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
    for (const col of datasetColumns.filter((c) => isValueColumn(c) || c.semantic === 'datetime')) {
      const opt = document.createElement('option');
      opt.value = col.name;
      const kind = col.semantic === 'datetime' ? 'date' : 'numeric';
      opt.textContent = `${col.name} (${kind})`;
      indexSelect.appendChild(opt);
    }
    indexSelect.value = chartConfig.indexColumn
      && datasetColumns.some((c) => c.name === chartConfig.indexColumn)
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
    for (const col of datasetColumns.filter(isSplitEligible)) {
      const opt = document.createElement('option');
      opt.value = col.name;
      opt.textContent = col.name;
      splitSelect.appendChild(opt);
    }
    splitSelect.value =
      chartConfig.splitBy && datasetColumns.some((c) => c.name === chartConfig.splitBy)
        ? chartConfig.splitBy
        : '';
    chartConfig.splitBy = splitSelect.value || null;
  }

  valueContainer.replaceChildren();
  const isComponents = chartConfig.mode === 'components';
  const longComponents = isComponents && !chartConfig.transposeHeaders;
  for (const col of datasetColumns.filter(isValueColumn)) {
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
        chartConfig.valueColumns = datasetColumns.filter(isValueColumn).map((c) => c.name);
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

  if (!ok) {
    setStatus(`Decode error: ${error}`);
    releaseIfNeeded(pending.buffer);
    return;
  }

  if (purpose === 'chart') {
    if (sequence != null && sequence < lastChartSequence) {
      setStatus(`Ignored stale chart seq=${sequence}`);
      releaseIfNeeded(pending.buffer);
      return;
    }
    if (sequence != null) lastChartSequence = sequence;
    renderChart(payload.series, pending.meta?.slice, payload.chartMeta ?? pending.meta?.chart);
  } else {
    onGridSliceLoaded(payload);
  }

  postControl({ op: 'consumed', sequence, purpose, sliceOffset: payload.sliceOffset ?? -1 });
  releaseIfNeeded(pending.buffer);
  pending.resolve(payload);
};

function releaseIfNeeded(buffer) {
  if (buffer && window.chrome?.webview?.releaseBuffer) {
    window.chrome.webview.releaseBuffer(buffer);
  }
}

function postControl(obj) {
  window.chrome?.webview?.postMessage(obj);
}

function decodeInWorker(buffer, meta) {
  const requestId = ++workerRequestId;
  const purpose = meta.purpose ?? 'grid';
  return new Promise((resolve, reject) => {
    pendingWorker.set(requestId, { resolve, reject, buffer, meta });
    worker.postMessage({ type: 'decode', buffer, meta, requestId, purpose }, [buffer]);
  });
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
  const nameLen = column.name?.length ?? 4;
  return Math.min(
    MAX_COL_WIDTH,
    Math.max(MIN_COL_WIDTH, Math.ceil(nameLen * CHAR_PX) + HEADER_COL_PADDING),
  );
}

function defaultWidthForColumn(column) {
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
    const defaultWidth = defaultWidthForColumnIndex(colIndex);
    const current = columnWidths[colIndex] ?? defaultWidth;
    th.classList.toggle('col-header-expanded', current >= MAX_COL_WIDTH);
  });
}

function getGridColumnWidths() {
  if (columnWidths.length !== datasetColumns.length) {
    columnWidths = datasetColumns.map((col) => defaultWidthForColumn(col));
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
  applyGridTableWidths();

  const headHtml = `<th class="col-index">#</th>${
    datasetColumns.map((column, colIndex) =>
      `<th class="${columnCellClass(column)}" data-col-index="${colIndex}"` +
      ` title="Double-click to expand or restore column width">` +
      `<span class="col-header-label">${escapeHtml(column.name)}</span>` +
      `<span class="col-resize-handle" data-col-index="${colIndex}" role="separator" aria-orientation="vertical" aria-label="Resize ${escapeHtml(column.name)} column"></span>` +
      `</th>`).join('')}`;

  const headRow = document.querySelector('#grid-head thead tr');
  if (headRow) {
    headRow.innerHTML = headHtml;
  }
  updateColumnHeaderExpandState();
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

function onDatasetInfo(data) {
  datasetTotalRows = Number(data.rowCount) || 0;
  totalRows = datasetTotalRows;
  datasetColumns = Array.isArray(data.columns) ? data.columns : [];

  if (totalRows === 0 && datasetColumns.length === 0) {
    applyEmptyDatasetUi();
    renderEmptyChart();
    setStatus('Ready — open a file or request demo data');
    return;
  }

  resetDatasetState();
  initializeColumnWidths();
  buildGridHeader();
  initGridScrollSurface();
  chartConfig = inferDefaultChartConfig(datasetColumns);
  populateChartSetupUi();
  if (totalRows > 0 && validateChartConfig().ok) {
    refreshChartForMode();
  }
  const subtitle = document.querySelector('.header-subtitle');
  if (subtitle) {
    subtitle.textContent =
      `${totalRows.toLocaleString()} rows · ${datasetColumns.length} columns · columnar-v1 SharedBuffer`;
  }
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
  chartDrillContext = { pointRows: null, xSemantic: null, sliceOffset: 0, sliceCount: 0 };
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

function updateGridMeta(firstVisible, sliceOffset) {
  const metaEl = document.getElementById('grid-meta');
  if (!metaEl) return;

  if (gridFilter?.groupBy) {
    let label = `${gridFilter.groupBy} = ${gridFilter.groupValue}`;
    if (gridFilter.splitBy && gridFilter.splitValue) {
      label += `, ${gridFilter.splitBy} = ${gridFilter.splitValue}`;
    }
    const count = gridFilter.filteredTotal ?? totalRows;
    metaEl.innerHTML =
      `<span class="grid-filter-label">Filtered: ${escapeHtml(label)} (${count.toLocaleString()} rows)</span>` +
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
  const viewport = document.getElementById('grid-viewport');
  if (viewport) viewport.scrollTop = 0;
  initGridScrollSurface();
  requestSlice(0);
  setStatus('Grid filter cleared');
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

function ensureSliceForRow(row) {
  if (totalRows <= 0) {
    return;
  }
  const sliceStart = sliceStartForRow(row);
  if (sliceStart === loadedSliceOffset) {
    renderVisibleWindow();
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

function onGridSliceLoaded(payload) {
  if (pendingSliceOffset >= 0 && payload.sliceOffset !== pendingSliceOffset) {
    return;
  }
  loadedSliceOffset = payload.sliceOffset;
  loadedRows = payload.rows;
  pendingSliceOffset = -1;

  if (payload.filter) {
    gridFilter = {
      groupBy: payload.filter.groupBy,
      groupValue: payload.filter.groupValue,
      splitBy: payload.filter.splitBy || null,
      splitValue: payload.filter.splitValue || null,
      filteredTotal: payload.filteredTotal ?? payload.rowCount,
    };
    totalRows = gridFilter.filteredTotal ?? totalRows;
  } else if (!gridFilter) {
    totalRows = datasetTotalRows;
  }

  renderVisibleWindow();

  if (pendingGridDrillRow >= 0) {
    const row = pendingGridDrillRow;
    pendingGridDrillRow = -1;
    highlightedGridRow = row;
    scrollGridToRow(row);
    renderVisibleWindow();
    setStatus(`Showing grid row ${row.toLocaleString()}`);
  } else if (gridFilter?.groupBy) {
    let label = `${gridFilter.groupBy} = ${gridFilter.groupValue}`;
    if (gridFilter.splitBy) {
      label += `, ${gridFilter.splitBy} = ${gridFilter.splitValue}`;
    }
    setStatus(`Grid filtered to ${label} (${totalRows.toLocaleString()} rows)`);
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

function onChartPointClick(point) {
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
  const rowIndex = resolveChartPointRow(point);
  if (rowIndex == null || !drillDownToGridRow(rowIndex)) {
    setStatus('No matching grid row for this chart point');
    return;
  }
  if (pendingGridDrillRow < 0) {
    setStatus(`Grid row ${rowIndex.toLocaleString()} (from chart)`);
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

function resetChartAxisControls() {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  const panLabel = document.getElementById('chart-pan-label');
  if (!gran && !pan) {
    if (chart) {
      chartAxisSync = true;
      chart.xAxis[0].setExtremes(null, null, true, false, { trigger: 'sync' });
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
  if (chart) {
    chartAxisSync = true;
    chart.xAxis[0].setExtremes(null, null, true, false, { trigger: 'sync' });
    chartAxisSync = false;
  }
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
        afterSetExtremes(e) {
          if (chartAxisSync || e.trigger === 'sync' || e.trigger === 'playback') return;
          stopChartPlayback();
          syncChartControlsFromAxis();
        },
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
        afterSetExtremes(e) {
          if (chartAxisSync || e.trigger === 'sync' || e.trigger === 'playback') return;
          stopChartPlayback();
          syncChartControlsFromAxis();
        },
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
      afterSetExtremes(e) {
        if (chartAxisSync || e.trigger === 'sync' || e.trigger === 'playback') return;
        stopChartPlayback();
        syncChartControlsFromAxis();
      },
    },
  };
}

function formatHighchartsSeries(series, chartType, chartMeta) {
  const { type, stacking } = resolveSeriesType(chartType);

  if (type === 'pie') {
    const categories = Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : [];
    const first = series[0] ?? { name: 'Series', data: [] };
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

  return series.map((s, i) => ({
    name: s.name,
    type,
    stacking,
    data: s.data,
    color: SERIES_COLORS[i % SERIES_COLORS.length],
    ...seriesPointStyle(chartType),
  }));
}

function buildFacetedChartOptions(title, series, chartMeta) {
  const xSemantic = chartMeta?.xSemantic ?? 'linear';
  const categories = Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : null;
  const n = Math.max(series.length, 1);
  const gap = 2;
  const paneHeight = (100 - gap * (n - 1)) / n;
  const base = baseChartOptions(title, xSemantic);
  const yAxis = series.map((s, i) => ({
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
    series: series.map((s, i) => ({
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

  if (!Array.isArray(series) || !series.length) {
    renderEmptyChart();
    return;
  }

  const sliceOffset = slice?.offset ?? 0;
  const sliceCount = slice?.count ?? totalRows;
  const isFullDataset = sliceCount >= totalRows;
  const sliceEnd = Math.min(sliceOffset + sliceCount - 1, totalRows - 1);
  const yNames = chartMeta?.yColumns ?? (chartMeta?.yColumn ? [chartMeta.yColumn] : series.map((s) => s.name));
  const yLabel = yNames.length > 1 ? `${yNames.length} series` : (yNames[0] ?? series[0]?.name ?? 'value');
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
    xSemantic: chartMeta?.xSemantic ?? null,
    sliceOffset,
    sliceCount,
    summary: isSummary,
    pointCategories: Array.isArray(chartMeta?.pointCategories) ? chartMeta.pointCategories : null,
    aggLabel: chartMeta?.aggLabel ?? null,
    groupByColumn: chartMeta?.groupByColumn ?? null,
    splitByColumn: chartMeta?.splitByColumn ?? null,
    chartType,
    seriesCount: series.length,
  };

  cacheExtentsFromPayload(series);
  const granValue = Number(document.getElementById('chart-granularity')?.value ?? FULL_RANGE_SLIDER);
  const panRatio = Number(document.getElementById('chart-pan')?.value ?? 0) / 100;
  const preserveWindow = granValue < FULL_RANGE_SLIDER && isDatetimeChartAxis();

  const renderKey = `${chartType}|${chartMeta?.xSemantic}|${series.length}|${chartMeta?.pointCategories?.length ?? 0}|${isComponents ? 'c' : isSummary ? 's' : 'r'}`;

  if (!chart || lastChartRenderKey !== renderKey) {
    if (chart) {
      chart.destroy();
    }
    chart = Highcharts.chart('chart', buildChartOptions(title, series, chartMeta));
    lastChartRenderKey = renderKey;
    stopChartPlayback();
    resetChartAxisControls();
  } else {
    chart.setTitle({ text: title });
    chart.update({ chart: { inverted: chartType === 'bar' } }, false);
    chart.xAxis[0].update(buildXAxisOptions(chartMeta?.xSemantic, chartMeta?.pointCategories, chartType), false);
    syncChartSeries(chart, series, chartType, chartMeta);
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

  const pointCount = series[0]?.data?.length ?? 0;
  if (isSummary) {
    setStatus(`Summary chart updated (${pointCount} groups, ${series.length} series, computed on host)`);
  } else if (isComponents) {
    setStatus(`Components chart updated (${series.length} series, ${pointCount} pts, downsampled on host)`);
  } else {
    const statusDetail = isFullDataset
      ? `all ${totalRows.toLocaleString()} rows`
      : `rows ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()}`;
    setStatus(`Chart updated (${statusDetail}, ${pointCount} pts, ${series.length} series)`);
  }
}

function requestSlice(offset, count = GRID_SLICE_ROWS) {
  const payload = { op: 'getSlice', offset, count, datasetId: 'sales-demo' };
  if (gridFilter?.groupBy && gridFilter.groupValue) {
    payload.filterGroupBy = gridFilter.groupBy;
    payload.filterGroupValue = gridFilter.groupValue;
    if (gridFilter.splitBy && gridFilter.splitValue) {
      payload.filterSplitBy = gridFilter.splitBy;
      payload.filterSplitValue = gridFilter.splitValue;
    }
  }
  postControl(payload);
}

function chartRequestPayload(offset, count) {
  if (chartConfig.mode === 'summary') {
    return {
      op: 'requestChart',
      offset: 0,
      count: 0,
      datasetId: 'sales-demo',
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
      op: 'requestChart',
      offset: 0,
      count: 0,
      datasetId: 'sales-demo',
      mode: 'components',
      categoryColumn: chartConfig.categoryColumn ?? '',
      indexColumn: chartConfig.indexColumn ?? '',
      transposeHeaders: chartConfig.transposeHeaders !== false,
      valueColumns: chartConfig.valueColumns,
      chartType: chartConfig.chartType,
    };
  }
  return {
    op: 'requestChart',
    offset,
    count,
    datasetId: 'sales-demo',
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
    decodeInWorker(buffer, meta).catch((err) => setStatus(String(err)));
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
    } else if (data.op === 'datasetInfo') {
      onDatasetInfo(data);
    } else if (data.op === 'chartError') {
      setStatus(`Chart error: ${data.detail}`);
      const hint = document.getElementById('chart-setup-hint');
      if (hint) {
        hint.textContent = data.detail;
        hint.classList.add('is-error');
        hint.classList.remove('is-ok');
      }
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
  postControl({ op: 'bufferFilled', bufferId: 'ping', byteLength: 16, datasetId: 'sales-demo' });
  setStatus('Posted bufferFilled for ping');
}

async function requestViaHostObject() {
  if (!window.chrome?.webview?.hostObjects?.nativeHost) {
    setStatus('nativeHost not available');
    return;
  }
  const result = await window.chrome.webview.hostObjects.nativeHost.requestDataset('sales-demo');
  setStatus(`Host object ack: ${result}`);
}

document.getElementById('btn-request').addEventListener('click', requestViaHostObject);
document.getElementById('btn-chart-mode').addEventListener('click', toggleChartMode);
document.getElementById('btn-write').addEventListener('click', writePingBuffer);

setupSharedBufferListener();
setupWebMessageListener();
setupGridVirtualScroll();
setupColumnResizeHandlers();
setupGridPanelToggle();
setupChartAxisControls();
setupChartSetupControls();
setupSheetPickerControls();
applyEmptyDatasetUi();
renderEmptyChart();
updateChartModeUi();
window.addEventListener('resize', () => { if (chart) chart.reflow(); });

postControl({ op: 'ready' });
