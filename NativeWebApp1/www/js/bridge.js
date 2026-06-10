import { decodeColumnarBuffer } from './columnar.js';

const GRID_SLICE_ROWS = 5000;
const TOTAL_ROWS = 100000;
const ROW_HEIGHT = 29;
const ROW_OVERSCAN = 10;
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
let pendingPingWrite = false;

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
    renderChart(payload.series, pending.meta?.slice);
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

function sliceStartForRow(row) {
  return Math.floor(row / GRID_SLICE_ROWS) * GRID_SLICE_ROWS;
}

function getVisibleRowRange() {
  const viewport = document.getElementById('grid-viewport');
  const rowHeight = measuredRowHeight;
  const first = Math.max(0, Math.floor(viewport.scrollTop / rowHeight));
  const visible = Math.ceil(viewport.clientHeight / rowHeight);
  const last = Math.min(TOTAL_ROWS - 1, first + visible + ROW_OVERSCAN);
  return { first: Math.max(0, first - ROW_OVERSCAN), last };
}

function initGridScrollSurface() {
  document.getElementById('grid-spacer').style.height = `${TOTAL_ROWS * measuredRowHeight}px`;
}

function formatTimestamp(ms) {
  return new Date(ms).toISOString().replace('T', ' ').replace('.000Z', ' UTC');
}

function formatValue(value) {
  return Number(value).toLocaleString(undefined, { minimumFractionDigits: 2, maximumFractionDigits: 2 });
}

function updateGridMeta(firstVisible, sliceOffset) {
  const sliceEnd = Math.min(sliceOffset + GRID_SLICE_ROWS - 1, TOTAL_ROWS - 1);
  document.getElementById('grid-meta').textContent =
    `View row ${firstVisible.toLocaleString()} · buffer ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()} of ${TOTAL_ROWS.toLocaleString()}`;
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
    tr.innerHTML =
      `<td class="col-index">${globalIndex.toLocaleString()}</td>` +
      `<td class="col-ts">${formatTimestamp(row.timestamp)}</td>` +
      `<td class="col-val">${formatValue(row.value)}</td>` +
      `<td class="col-cat">${row.category}</td>`;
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
  const sliceStart = sliceStartForRow(row);
  if (sliceStart === loadedSliceOffset) {
    renderVisibleWindow();
    return;
  }
  if (sliceStart === pendingSliceOffset) {
    return;
  }
  pendingSliceOffset = sliceStart;
  setStatus(`Requesting rows ${sliceStart.toLocaleString()}–${Math.min(sliceStart + GRID_SLICE_ROWS - 1, TOTAL_ROWS - 1).toLocaleString()}…`);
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
  renderVisibleWindow();
  setStatus(`Loaded rows ${loadedSliceOffset.toLocaleString()}–${(loadedSliceOffset + payload.rowCount - 1).toLocaleString()}`);
}

function onViewportScroll() {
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
  chartDataMin = Array.isArray(first) ? first[0] : first.x;
  chartDataMax = Array.isArray(last) ? last[0] : last.x;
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
  const trigger = fromPlayback ? 'playback' : 'sync';
  chartAxisSync = true;

  if (span >= fullSpan * 0.999) {
    chart.xAxis[0].setExtremes(null, null, true, false, { trigger });
    pan.disabled = true;
    pan.value = '0';
    document.getElementById('chart-pan-label').textContent = 'X scroll';
    updateGranularityLabel(fullSpan);
  } else {
    const travel = fullSpan - span;
    const ratio = Math.max(0, Math.min(1, panRatio));
    const xMin = chartDataMin + ratio * travel;
    const xMax = xMin + span;
    chart.xAxis[0].setExtremes(xMin, xMax, true, false, { trigger });
    pan.disabled = false;
    pan.value = String(Math.round(ratio * 100));
    document.getElementById('chart-pan-label').textContent = 'X scroll (or drag chart)';
    updateGranularityLabel(span);
  }

  chartAxisSync = false;
  return !pan.disabled;
}

function applyPanPosition(panRatio, { fromPlayback = false } = {}) {
  const pan = document.getElementById('chart-pan');
  if (pan.disabled) return false;
  const span = spanFromGranularity(Number(document.getElementById('chart-granularity').value));
  return applyChartXWindow(span, panRatio, fromPlayback);
}

function syncChartControlsFromAxis() {
  if (!chart || chartAxisSync) return;

  const axis = chart.xAxis[0];
  const fullSpan = chartDataMax - chartDataMin;
  if (fullSpan <= 0) return;

  const userMin = axis.min;
  const userMax = axis.max;
  if (userMin == null || userMax == null) {
    document.getElementById('chart-granularity').value = String(FULL_RANGE_SLIDER);
    document.getElementById('chart-pan').disabled = true;
    document.getElementById('chart-pan').value = '0';
    updateGranularityLabel(fullSpan);
    return;
  }

  const span = userMax - userMin;
  const travel = fullSpan - span;
  const panRatio = travel > 0 ? (userMin - chartDataMin) / travel : 0;

  chartAxisSync = true;
  document.getElementById('chart-granularity').value = String(granularityFromSpan(span));
  document.getElementById('chart-pan').value = String(Math.round(Math.max(0, Math.min(1, panRatio)) * 100));
  document.getElementById('chart-pan').disabled = span >= fullSpan * 0.999;
  document.getElementById('chart-pan-label').textContent =
    span >= fullSpan * 0.999 ? 'X scroll' : 'X scroll (or drag chart)';
  updateGranularityLabel(span);
  chartAxisSync = false;
}

function resetChartAxisControls() {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  gran.value = String(FULL_RANGE_SLIDER);
  pan.value = '0';
  pan.disabled = true;
  document.getElementById('chart-pan-label').textContent = 'X scroll';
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
  const value = Number(document.getElementById('chart-granularity').value);
  const span = spanFromGranularity(value);
  chartPlaybackPanRatio = Number(document.getElementById('chart-pan').value) / 100;
  applyChartXWindow(span, chartPlaybackPanRatio, fromPlayback);
}

function onPanSliderInput() {
  if (chartAxisSync || document.getElementById('chart-pan').disabled) return;
  stopChartPlayback();
  chartPlaybackPanRatio = Number(document.getElementById('chart-pan').value) / 100;
  applyPanPosition(chartPlaybackPanRatio);
}

function playbackSpeedMultiplier() {
  const speed = Number(document.getElementById('chart-playback-speed').value);
  return 0.5 + (speed / 100) * 15.5;
}

function updatePlaybackSpeedLabel() {
  const mult = playbackSpeedMultiplier();
  const label = document.getElementById('chart-playback-speed-label');
  label.textContent = mult >= 10 ? `Speed ${Math.round(mult)}×` : `Speed ${mult.toFixed(1)}×`;
}

function updatePlayButtonUi() {
  const btn = document.getElementById('btn-chart-play');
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
  if (pan.disabled) {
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

  chartPlaybackPanRatio = Number(document.getElementById('chart-pan').value) / 100;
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

function setupChartPlaybackControls() {
  const speed = document.getElementById('chart-playback-speed');
  document.getElementById('btn-chart-play').addEventListener('click', toggleChartPlayback);
  speed.addEventListener('input', updatePlaybackSpeedLabel);
  speed.addEventListener('change', updatePlaybackSpeedLabel);
  updatePlaybackSpeedLabel();
  updatePlayButtonUi();
}

function setupChartAxisControls() {
  const gran = document.getElementById('chart-granularity');
  const pan = document.getElementById('chart-pan');
  const onGranularity = () => onGranularitySliderInput();
  const onPan = () => onPanSliderInput();
  gran.addEventListener('input', onGranularity);
  gran.addEventListener('change', onGranularity);
  pan.addEventListener('input', onPan);
  pan.addEventListener('change', onPan);
}

function baseChartOptions(title) {
  return {
    chart: {
      backgroundColor: 'transparent',
      panning: { enabled: true, type: 'x' },
      zooming: { type: 'x', mouseWheel: { enabled: false } },
    },
    title: { text: title, style: { color: '#e7ecf3' } },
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
    legend: { itemStyle: { color: '#e7ecf3' } },
    credits: { enabled: false },
  };
}

function renderChart(series, slice) {
  if (typeof Highcharts === 'undefined') {
    setStatus('Highcharts failed to load');
    return;
  }

  const sliceOffset = slice?.offset ?? 0;
  const sliceCount = slice?.count ?? TOTAL_ROWS;
  const isFullDataset = sliceCount >= TOTAL_ROWS;
  const sliceEnd = Math.min(sliceOffset + sliceCount - 1, TOTAL_ROWS - 1);
  const title = isFullDataset
    ? `Full dataset (${TOTAL_ROWS.toLocaleString()} rows, downsampled)`
    : `Buffer rows ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()} (downsampled)`;

  cacheExtentsFromPayload(series);
  const granValue = Number(document.getElementById('chart-granularity').value);
  const panRatio = Number(document.getElementById('chart-pan').value) / 100;
  const preserveWindow = granValue < FULL_RANGE_SLIDER;

  if (!chart) {
    chart = Highcharts.chart('chart', {
      ...baseChartOptions(title),
      series: [{
        ...series[0],
        type: 'line',
        color: '#4da3ff',
        turboThreshold: 0,
      }],
    });
    stopChartPlayback();
    resetChartAxisControls();
  } else {
    chart.setTitle({ text: title });
    chart.series[0].setData(series[0].data, false, false, false);
    if (preserveWindow) {
      applyChartXWindow(spanFromGranularity(granValue), panRatio);
    } else {
      stopChartPlayback();
      resetChartAxisControls();
    }
  }

  updateChartDataExtents();

  const statusDetail = isFullDataset
    ? `all ${TOTAL_ROWS.toLocaleString()} rows`
    : `rows ${sliceOffset.toLocaleString()}–${sliceEnd.toLocaleString()}`;
  setStatus(`Chart updated (${statusDetail}, ${series[0].data.length} pts)`);
}

function requestSlice(offset, count = GRID_SLICE_ROWS) {
  postControl({ op: 'getSlice', offset, count, datasetId: 'sales-demo' });
}

function requestChartFull() {
  postControl({ op: 'requestChart', offset: 0, count: 0, datasetId: 'sales-demo' });
}

function requestChartWindow(offset, count = GRID_SLICE_ROWS) {
  postControl({ op: 'requestChart', offset, count, datasetId: 'sales-demo' });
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
    }
  });
}

function setupGridVirtualScroll() {
  initGridScrollSurface();
  document.getElementById('grid-viewport').addEventListener('scroll', onViewportScroll, { passive: true });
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
setupChartAxisControls();
setupChartPlaybackControls();
updateChartModeUi();
window.addEventListener('resize', () => { if (chart) chart.reflow(); });

postControl({ op: 'ready' });
