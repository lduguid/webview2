// columnar-v1 decoder — mirrors C++ ColumnarFormat layout.

export const COLUMNAR_MAGIC = 0x434f4c31; // 'COL1'
export const COLUMNAR_VERSION = 1;
export const FIXED_HEADER_SIZE = 24;
export const COLUMN_BLOB_ALIGNMENT = 8;

const TYPE = { f64: 0, i32: 1, utf8: 2 };

function alignUp(value, alignment) {
  return Math.ceil(value / alignment) * alignment;
}

function decodeUtf8Column(buffer, start, byteLength, rowCount) {
  const view = new DataView(buffer, start, byteLength);
  const offsets = new Uint32Array(rowCount + 1);
  for (let i = 0; i <= rowCount; i++) {
    offsets[i] = view.getUint32(i * 4, true);
  }
  const bytesStart = start + (rowCount + 1) * 4;
  const bytes = new Uint8Array(buffer, bytesStart, byteLength - (rowCount + 1) * 4);
  const decoder = new TextDecoder();

  return (rowIndex) => {
    const a = offsets[rowIndex];
    const b = offsets[rowIndex + 1];
    if (a === b) return '';
    return decoder.decode(bytes.subarray(a, b));
  };
}

export function decodeColumnarBuffer(buffer) {
  const view = new DataView(buffer);
  const magic = view.getUint32(0, true);
  const version = view.getUint32(4, true);
  if (magic !== COLUMNAR_MAGIC || version !== COLUMNAR_VERSION) {
    throw new Error(`Invalid columnar header: magic=${magic.toString(16)} version=${version}`);
  }

  const rowCount = Number(view.getBigUint64(8, true));
  const columnCount = view.getUint32(16, true);
  const directoryByteLength = view.getUint32(20, true);

  let offset = FIXED_HEADER_SIZE;
  const columns = [];
  for (let i = 0; i < columnCount; i++) {
    const nameLen = view.getUint16(offset, true);
    offset += 2;
    const nameBytes = new Uint8Array(buffer, offset, nameLen);
    const name = new TextDecoder().decode(nameBytes);
    offset += nameLen;
    const typeCode = view.getUint8(offset);
    offset += 4; // type + padding
    const byteOffset = Number(view.getBigUint64(offset, true));
    offset += 8;
    const byteLength = Number(view.getBigUint64(offset, true));
    offset += 8;

    const type = typeCode === TYPE.i32 ? 'i32' : typeCode === TYPE.utf8 ? 'utf8' : 'f64';
    columns.push({ name, type, byteOffset, byteLength });
  }

  const blobBase = alignUp(FIXED_HEADER_SIZE + directoryByteLength, COLUMN_BLOB_ALIGNMENT);
  const decoded = { rowCount, columns, views: {}, accessors: {} };
  for (const col of columns) {
    const start = blobBase + col.byteOffset;
    if (col.type === 'f64') {
      decoded.views[col.name] = new Float64Array(buffer, start, rowCount);
    } else if (col.type === 'i32') {
      decoded.views[col.name] = new Int32Array(buffer, start, rowCount);
    } else {
      decoded.accessors[col.name] = decodeUtf8Column(buffer, start, col.byteLength, rowCount);
    }
  }
  return decoded;
}

export function zipXY(xValues, yValues) {
  const n = Math.min(xValues.length, yValues.length);
  const out = new Array(n);
  for (let i = 0; i < n; i++) {
    out[i] = [xValues[i], yValues[i]];
  }
  return out;
}

export function readColumnValue(decoded, columnName, rowIndex) {
  if (decoded.views[columnName] != null) {
    return decoded.views[columnName][rowIndex];
  }
  const accessor = decoded.accessors[columnName];
  return accessor ? accessor(rowIndex) : '';
}
