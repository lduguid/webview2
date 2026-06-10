import { decodeColumnarBuffer, zipXY } from './columnar.js';

self.onmessage = (event) => {
  const { type, buffer, meta, requestId } = event.data;
  if (type !== 'decode') return;

  try {
    const decoded = decodeColumnarBuffer(buffer);
    let payload;
    if (meta.purpose === 'chart') {
      payload = {
        kind: 'chart',
        series: [{
          name: 'Revenue',
          data: zipXY(decoded.views.timestamp, decoded.views.value),
        }],
      };
    } else {
      payload = {
        kind: 'grid',
        rowCount: decoded.rowCount,
        sliceOffset: meta.slice?.offset ?? 0,
        rows: buildGridRows(decoded),
      };
    }
    self.postMessage({ requestId, ok: true, payload, sequence: meta.sequence, purpose: meta.purpose });
  } catch (err) {
    self.postMessage({ requestId, ok: false, error: String(err) });
  }
};

function buildGridRows(decoded) {
  const n = decoded.rowCount;
  const ts = decoded.views.timestamp;
  const val = decoded.views.value;
  const cat = decoded.views.category;
  const rows = new Array(n);
  for (let i = 0; i < n; i++) {
    rows[i] = {
      timestamp: ts[i],
      value: val[i],
      category: cat ? cat[i] : 0,
    };
  }
  return rows;
}
