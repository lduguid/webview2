# WebView2 Win32 Host — Stashed Plan

**Status:** Implemented

**Saved:** 2026-06-09

**Scope:** C++ Win32 exe + WebView2 child window + JS/native bridge, with large (50 MB–1 GB) bidirectional data transfer via SharedBuffer.

When you create the new project folder, open a Cursor chat there and say something like:

> Build the WebView2 Win32 host from the stashed plan at `d:\home\cursor\plans\webview2-win32-host\PLAN.md`

Or copy this folder into the new repo as `docs/plan/` if you prefer it colocated with the project.

---

## Checklist (from plan)

- [x] Define versioned columnar buffer header (magic, rowCount, column directory, offsets) shared by C++ encoder and JS decoder
- [x] Implement C++ DataChannel: buffer pool, CreateSharedBuffer, slice encoder, PostSharedBufferToScript + control JSON
- [x] Implement JS sharedbufferreceived handler + Web Worker decoder; releaseBuffer + sequence validation
- [x] Add READ_WRITE ping-pong buffers and bufferFilled/ack control messages for JS→host large payloads
- [x] Wire virtual-scroll grid window requests and Highcharts host-side downsample before transfer

---

# WebView2 Large Buffer Transfer Architecture

## Problem framing

For **50 MB–1 GB bidirectional** payloads, these channels are **not** suitable as primary data paths:

| Channel | Why it fails at your scale |
|---------|---------------------------|
| `AddHostObjectToScript` return values | COM marshalling serializes everything; large returns deadlock/crash on some platforms |
| `PostWebMessageAsJson` / `ExecuteScript` | Full JSON stringify/parse + IPC copies; multiplies memory (often 4–8x for `WebResourceRequested`) |
| `WebResourceRequested` + `fetch()` | Entire response must be materialized before deferral completes; no true streaming; OOM risk on x86 and large payloads |

Microsoft’s intended solution for bulk binary is the **SharedBuffer API** ([spec](https://github.com/MicrosoftEdge/WebView2Feedback/blob/main/specs/SharedBuffer.md)): OS-backed shared memory exposed to JS as `ArrayBuffer`, with **one mapping** visible in both host and renderer.

```mermaid
sequenceDiagram
  participant Host as CppHost
  participant Control as WebMessages
  participant Buf as SharedMemory
  participant JS as JavaScriptUI
  participant Worker as WebWorker

  Host->>Control: PostWebMessageAsJson metadata only
  Host->>Buf: CreateSharedBuffer + memcpy column data
  Host->>JS: PostSharedBufferToScript
  JS->>JS: sharedbufferreceived event
  JS->>Worker: postMessage transfer ArrayBuffer
  Worker->>Worker: decode columnar layout
  Worker->>JS: typed views / chart-ready arrays
  JS->>Control: postMessage consumed / request next slice
  Host->>Buf: read or refill buffer
```

---

## Recommended architecture: split control plane and data plane

### Control plane (small JSON only)

Use `PostWebMessageAsJson` / `chrome.webview.postMessage` for **metadata and commands only** (typically < 4 KB):

```json
{
  "op": "datasetReady",
  "datasetId": "sales-q1",
  "bufferKind": "columnar-v1",
  "byteLength": 73400320,
  "rowCount": 500000,
  "columns": [
    { "name": "timestamp", "type": "f64", "offset": 0 },
    { "name": "value", "type": "f64", "offset": 4000000 }
  ],
  "slice": { "offset": 0, "count": 500000 }
}
```

Host object methods stay for **imperative APIs** (`openFile`, `showDialog`) — not for returning megabytes of data.

### Data plane (SharedBuffer)

**Host → JS (primary path for grid/chart data):**

1. `ICoreWebView2Environment12::CreateSharedBuffer(size)` (max < 2 GB)
2. Fill via `get_Buffer()` / `memcpy` or `OpenStream()->Write`
3. `ICoreWebView2_17::PostSharedBufferToScript(buffer, READ_ONLY, additionalDataAsJson)`
4. JS listens for `sharedbufferreceived`, calls `e.getBuffer()`, processes, then **`chrome.webview.releaseBuffer(buf)`**
5. Host calls `sharedBuffer->Close()` when native side is done (independent lifetimes; OS frees when both sides release)

**JS → Host (bidirectional at large scale):**

There is **no** API for JS to allocate shared memory and push it to native. The pattern is:

1. Host pre-allocates a **READ_WRITE** buffer and posts it once (or reuses a pool)
2. JS writes into the `ArrayBuffer` view
3. JS sends a small `postMessage`: `{ "op": "bufferFilled", "datasetId": "...", "byteLength": N }`
4. Host reads the same memory via `get_Buffer()` / `OpenStream()->Read`
5. Use **double-buffering (ping-pong)**: two shared buffers so host can read buffer A while JS fills buffer B

For live bidirectional traffic, add a tiny **handshake** in control messages: `readyToWrite`, `readyToRead`, `ack` — same pattern Microsoft documents for multi-frame refresh in the SharedBuffer spec.

---

## Data format: avoid JSON for records

At 50 MB–1 GB, **do not** serialize row arrays as JSON. Use a **versioned binary columnar layout**:

```
[Header: magic, version, rowCount, columnCount]
[Column directory: name, type, byteOffset, length]
[Column blobs: contiguous typed arrays — f64, i32, utf8 blob table, etc.]
```

**Why columnar:**

- Chart libraries (Highcharts) want numeric series — a single `Float64Array` slice is ideal
- Grids benefit from column-wise access and virtual scrolling (only decode visible columns/rows)
- Native C++ can write columns directly from DB/query results without building JS objects
- Parsing cost in JS is O(n) typed-array views, not JSON.parse

**Optional upgrade:** [Apache Arrow IPC stream](https://arrow.apache.org/docs/format/Columnar.html) if you want interoperability; otherwise a simple custom header is enough and smaller.

### Highcharts path

Native writes:

- `timestamps`: `Float64Array` or `Int64` epoch ms
- `values`: `Float64Array`

JS worker converts to Highcharts shape **once**:

```js
// After decoding shared buffer — no giant JSON crossing the boundary
series: [{ name: 'Revenue', data: zipXY(timestamps, values) }]
```

For 1 GB datasets, **downsample on the host** before transfer (LTTB/min-max bucket per pixel width) — the UI cannot meaningfully render a billion points anyway.

### Grid path

Do **not** bind 1 GB into the DOM at once. Combine SharedBuffer with **windowed slices**:

1. Host holds full dataset in native memory (or memory-mapped file)
2. UI requests `{ op: "getSlice", offset, count, columns }` via control message
3. Host fills SharedBuffer with only that window (e.g. 5k–20k rows)
4. Grid virtual-scroll triggers next slice

This keeps renderer memory bounded even when total data is near 1 GB.

---

## Threading model

```mermaid
flowchart LR
  subgraph uiThread [UIThread]
    WndProc[Win32 message loop]
    WV2[WebView2 callbacks]
  end
  subgraph workerNative [Native worker threads]
    Query[DB / file read]
    Encode[Column encode]
  end
  subgraph jsMain [JS main thread]
    Bridge[Bridge handler]
  end
  subgraph jsWorker [JS Web Worker]
    Decode[Decode + index build]
  end

  Query --> Encode
  Encode -->|"PostSharedBufferToScript"| Bridge
  Bridge -->|"transfer ArrayBuffer"| Decode
  Decode -->|"structured summary"| Bridge
```

- **Native:** produce buffers on thread pool; marshal `PostSharedBufferToScript` back to **UI thread** (WebView2 requirement)
- **JS:** immediately `postMessage` the `ArrayBuffer` to a **Web Worker** (`transfer` list) so decode/build-index work does not block UI
- Use `Atomics` + control messages only if you implement a lock-free ring buffer in READ_WRITE mode (advanced; ping-pong is simpler)

---

## Size-tier strategy for your targets

| Payload | Recommended approach |
|---------|---------------------|
| < 256 KB | `postMessage` JSON acceptable for convenience |
| 256 KB – 50 MB | Single SharedBuffer transfer, columnar binary |
| 50 MB – 1 GB | **Sliced SharedBuffer** (grid windows / chart downsample); never one DOM-bound blob |
| JS → Host large | Pre-posted READ_WRITE ping-pong buffers + `bufferFilled` ack |

At 1 GB, expect **one shared mapping** but still pay JS-side processing cost — windowing is mandatory for grids; downsampling is mandatory for charts.

---

## Lifecycle and memory rules (critical)

1. **Always** `chrome.webview.releaseBuffer()` on JS when done with a view
2. **Always** `ICoreWebView2SharedBuffer::Close()` on native when done
3. Re-use a fixed buffer pool sized to your max slice (e.g. 32 MB), not allocate per refresh
4. Pair buffer posts with control messages so JS can ignore stale buffers (`sequence` field)
5. Trusted content only — shared memory is a security boundary bypass ([WebView2 perf guidance](https://learn.microsoft.com/en-us/microsoft-edge/webview2/concepts/performance))

---

## What to build in the skeleton (next step)

When you proceed to the C++ skeleton, implement these pieces together (not SharedBuffer in isolation):

1. **Win32 host + virtual host mapping** for UI assets
2. **Thin host object** for commands (`requestDataset`, `submitDataset`) — returns ack/id only
3. **`DataChannel` class (C++)** managing buffer pool, slice encoding, sequence numbers
4. **JS `NativeBridge`** module:
   - `sharedbufferreceived` handler
   - worker-based decoder
   - `releaseBuffer` discipline
5. **One sample vertical slice:** host loads 100k-row CSV → columnar SharedBuffer → JS renders a simple table + line chart

### Key native APIs to link against

- `ICoreWebView2Environment12::CreateSharedBuffer`
- `ICoreWebView2_17::PostSharedBufferToScript`
- `ICoreWebView2SharedBuffer::{get_Buffer, OpenStream, Close}`
- `COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY` / `READ_WRITE`

Requires WebView2 SDK **1.0.1466+** (Stable runtime 107+); use a current Evergreen runtime.

---

## Alternatives if SharedBuffer is insufficient

Only consider if you hit WebView2 limits:

- **localhost socket / named pipe inside the app** — JS `fetch`/`WebSocket` to `127.0.0.1`; more copies but supports incremental protocol design (used by some graph/visualization apps with TB-scale data per [WebView2 issue #1005](https://github.com/MicrosoftEdge/WebView2Feedback/issues/1005))
- **Memory-mapped file on disk** + slice API — host keeps authoritative store; SharedBuffer becomes just the "current window cache"

For 50 MB–1 GB bidirectional in a single-process desktop app, **SharedBuffer + columnar slices + ping-pong** is the right default.

---

## Prior conversation context (for reference)

Earlier discussion covered the overall Win32 + WebView2 + host-object bridge architecture:

- Win32 exe owns the process, message loop, and all native API calls
- WebView2 renders HTML/CSS/JS UI in the client area
- `AddHostObjectToScript` for imperative native APIs (dialogs, window control, etc.)
- Virtual host mapping (`SetVirtualHostNameToFolderMapping`) for bundled UI assets
- Do **not** expose raw Win32 to JS — expose a curated capability API
- Large data is the subject of this plan (SharedBuffer, not host object returns)
