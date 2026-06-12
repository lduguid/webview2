import { decodeColumnarBuffer, zipXY, readColumnValue } from './columnar.js';

self.onmessage = (event) => {
  const { type, buffer, meta, requestId } = event.data;
  if (type !== 'decode') return;

  try {
    const decoded = decodeColumnarBuffer(buffer);
    let payload;
    if (meta.purpose === 'chart') {
      const chart = meta.chart ?? {};
      const xName = chart.xColumn ?? decoded.columns[0]?.name;
      const yNames = Array.isArray(chart.yColumns) && chart.yColumns.length
        ? chart.yColumns
        : [chart.yColumn ?? decoded.columns[1]?.name].filter(Boolean);
      const xValues = xName ? readColumnSeries(decoded, xName) : [];
      const chartType = chart.chartType ?? 'line';
      const isCategoryAxis = chart.xSemantic === 'category';
      const usesCategoryLayout = isCategoryAxis &&
        (chart.summary === true || chartType === 'column' || chartType === 'bar' ||
          chartType === 'stackedColumn' || chartType === 'stackedBar' || chartType === 'pie');

      const series = yNames.map((yName) => {
        const yValues = yName ? readColumnSeries(decoded, yName) : [];
        if (usesCategoryLayout) {
          // Highcharts expects null (not NaN) for missing category values.
          return {
            name: yName ?? 'Series',
            data: yValues.map((v) => (Number.isFinite(v) ? v : null)),
          };
        }
        return {
          name: yName ?? 'Series',
          data: zipXY(xValues, yValues),
        };
      });

      payload = {
        kind: 'chart',
        series,
        chartMeta: {
          ...chart,
          chartType,
          yColumns: yNames,
        },
      };
    } else {
      const columns = decoded.columns?.length
        ? decoded.columns.filter((col) => col?.name)
        : (meta.columns ?? []).filter((col) => col?.name);
      payload = {
        kind: 'grid',
        rowCount: decoded.rowCount,
        sliceOffset: meta.slice?.offset ?? 0,
        columns,
        rows: buildGridRows(decoded, columns),
        filteredTotal: meta.filteredTotal ?? null,
        filter: meta.filter ?? null,
        sourceRowIndices: Array.isArray(meta.sourceRowIndices) ? meta.sourceRowIndices : null,
      };
    }
    self.postMessage({ requestId, ok: true, payload, sequence: meta.sequence, purpose: meta.purpose });
  } catch (err) {
    self.postMessage({ requestId, ok: false, error: String(err) });
  }
};

function readColumnSeries(decoded, name) {
  const n = decoded.rowCount;
  const out = new Array(n);
  for (let i = 0; i < n; i++) {
    out[i] = readColumnValue(decoded, name, i);
  }
  return out;
}

function buildGridRows(decoded, columns) {
  const safeColumns = (columns ?? []).filter((col) => col?.name);
  const n = decoded.rowCount;
  const rows = new Array(n);
  for (let i = 0; i < n; i++) {
    const cells = safeColumns.map((col) => readColumnValue(decoded, col.name, i));
    rows[i] = { cells };
  }
  return rows;
}
