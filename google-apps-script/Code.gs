// ZEVA logger upload endpoint (Google Apps Script web app).
//
// Deploy as a web app: Execute as "Me", Who has access "Anyone" (the logger
// page posts to it anonymously). Script property DRIVE_FOLDER_ID = the Drive
// folder logs go in. See the README "Google Apps Script upload endpoint".
//
// Version 2 (firmware v11+): one Drive file per ride / charge session,
//   <folder>/sessions/<yyyy-mm>/<yyyy-mm-dd hh.mm.ss> <ride|charge>.csv
// plus <folder>/sessions/sessions-index.json summarising every session (for
// the history page). Uploads say which session and at which byte offset, so
// anything sent twice (e.g. the phone lost the connection after an upload
// landed but before it could tell the logger) is skipped rather than
// duplicated, and an actual gap is refused.
//
// The old single-file path (no "session" parameter: append to data.csv) is
// kept for firmware before v11.

// Version 4 (firmware v15+): reads columns by header name, so files with the
// ahRem (Ah remaining) and temp1..tempM (module temperature) columns are
// understood; each session also records its temperature range and Ah.
// Version 5: "under load" scales with each ride's peak current (see LOAD_FRACTION).
var SCRIPT_VERSION = 5;
var SESSION_ID_PATTERN = /^(\d{8})-(\d{6})-(ride|charge|legacy)-([0-9a-f]{4,8})$/;
var INDEX_NAME = 'sessions-index.json';
var STATS_FOLDER = 'stats';

// Cell health thresholds (see healthOf_)
var REST_CURRENT_A = 2;    // |current| below this counts as "at rest"
// "Under load" (v5 of this script) scales with each ride: rows whose current
// is in the top part of that ride's own peak, so it works for any pack size.
// Rows are grouped into LOAD_BIN_A bands as they arrive (the peak isn't known
// until the ride ends); the figure uses the bands at or above LOAD_FRACTION
// of the ride's peak discharge current.
var LOAD_FRACTION = 0.6;
var LOAD_BIN_A = 5;
var MIN_LOAD_PEAK_A = 10;  // rides that never pull this much get no load figure
var LOAD_CURRENT_A = 30;   // fixed threshold, only for sessions started under script v4 or earlier
var TAIL_ROWS = 10;        // rows averaged for the end-of-session (end of charge) offset
// Current must vary at least this much (standard deviation) to estimate
// resistance: a fraction of the session's peak current, so it suits any pack
var MIN_CURRENT_STD_FRACTION = 0.05;
var MIN_CURRENT_STD_A = 1;   // and never less than this

// The page calls this first: it proves the URL works and that this script is
// new enough for per-session uploads (an old one would append session data
// into data.csv).
function doGet(e) {
  return ContentService.createTextOutput('UPLOAD_READY v' + SCRIPT_VERSION);
}

function doPost(e) {
  try {
    if (e && e.parameter && e.parameter.session) {
      return ContentService.createTextOutput(uploadSessionChunk_(e));
    }
    return ContentService.createTextOutput(uploadLegacy_(e));
  } catch (error) {
    return ContentService.createTextOutput('UPLOAD_FAILED: ' + error.toString());
  }
}

// --- Per-session uploads -----------------------------------------------------

// POST ?session=<id>&offset=<byte offset>, body = CSV text starting at that
// offset of the session's file on the logger. Replies
//   "UPLOAD_SUCCESS have=<n>"  Drive now has the first n bytes of the session
//   "UPLOAD_FAILED: gap have=<n>"  the upload starts past what Drive has
// Offsets count bytes; the CSV is plain ASCII, so characters == bytes.
function uploadSessionChunk_(e) {
  var id = String(e.parameter.session);
  var match = SESSION_ID_PATTERN.exec(id);
  if (!match) throw new Error('bad session id: ' + id);
  var offset = parseInt(e.parameter.offset, 10);
  if (!(offset >= 0)) throw new Error('bad offset');
  var body = (e.postData && e.postData.contents) || '';

  var lock = LockService.getScriptLock();
  lock.waitLock(30000);
  try {
    var root = sessionsRoot_();
    var folder = getOrCreateFolder_(root, sessionMonthFolder_(match));
    var name = sessionFileName_(match);
    var files = folder.getFilesByName(name);
    var file = files.hasNext() ? files.next() : null;
    var existing = file ? file.getBlob().getDataAsString() : '';
    var have = existing.length;

    if (offset > have) return 'UPLOAD_FAILED: gap have=' + have;
    var skip = have - offset;                    // bytes Drive already has
    if (skip >= body.length) return 'UPLOAD_SUCCESS have=' + have;
    var added = body.substring(skip);

    if (file) {
      file.setContent(existing + added);
    } else {
      file = folder.createFile(name, added, 'text/csv');
    }
    updateIndex_(root, id, match, file, added);
    return 'UPLOAD_SUCCESS have=' + (have + added.length);
  } finally {
    lock.releaseLock();
  }
}

function sessionsRoot_() {
  var folderId = PropertiesService.getScriptProperties().getProperty('DRIVE_FOLDER_ID');
  if (!folderId) throw new Error('DRIVE_FOLDER_ID script property is not set.');
  return getOrCreateFolder_(DriveApp.getFolderById(folderId), 'sessions');
}

function getOrCreateFolder_(parent, name) {
  var it = parent.getFoldersByName(name);
  return it.hasNext() ? it.next() : parent.createFolder(name);
}

// "20261230" -> "2026-12"; sessions migrated from older firmware go in "legacy"
function sessionMonthFolder_(match) {
  if (match[3] === 'legacy') return 'legacy';
  return match[1].substring(0, 4) + '-' + match[1].substring(4, 6);
}

// "20261230-084512-ride-3fa9" -> "2026-12-30 08.45.12 ride.csv"
function sessionFileName_(match) {
  if (match[3] === 'legacy') return 'legacy ' + match[4] + '.csv';
  var d = match[1], t = match[2];
  return d.substring(0, 4) + '-' + d.substring(4, 6) + '-' + d.substring(6, 8) + ' ' +
    t.substring(0, 2) + '.' + t.substring(2, 4) + '.' + t.substring(4, 6) + ' ' + match[3] + '.csv';
}

// --- Session index and cell health (for the history page) --------------------
//
// Each upload's new rows are folded into running totals for that session,
// kept in sessions/stats/<id>.json, so nothing ever re-reads a whole file.
// From those totals, sessions/sessions-index.json holds a summary per
// session plus per-cell health figures. Every figure compares each cell with
// the pack *median* in the same row: state of charge and temperature move
// all cells together, so what's left is how a cell differs from its
// neighbours — the thing that marks a weak cell.
//
// Per cell, per session (arrays in cell order; null when there isn't enough
// data):
//   relIR   extra sag per amp versus the median cell, in milliohms: the slope
//           of (cell - median) against pack current. A weak or high-resistance
//           cell (or a bad connection to it) shows up as clearly positive.
//   restMv  average offset from the median at rest (|current| < 2 A), in mV.
//           Persistently low suggests lost capacity or self-discharge.
//   loadMv  average offset from the median under load, mV: rows at or above
//           60% of the ride's own peak discharge current (see LOAD_FRACTION).
//   minV    lowest voltage the cell reached.
//   endMv   average offset over the session's last 10 rows, mV (for a charge:
//           where each cell finished relative to the others).
// Columns are found by name from the file's header line (only the first
// upload of a session contains it, so the layout is kept in the stats).
// Firmware v15+ writes timestamp, packV, packI, ahRem, cell1..cellN,
// temp1..tempM; older files have just timestamp, packV, packI, cell1..cellN.
// Discharge current is positive.
//
// Per session (not per cell): tempMin / tempMax / tempAvg over every fitted
// module sensor (°C), and ahStart / ahEnd (EVMS Ah remaining at the first and
// last rows). Temperature matters because cold cells sag more for everyone;
// the per-cell figures are relative to the pack so mostly cancel it, but it
// explains odd sessions.

function updateIndex_(root, id, match, file, added) {
  var st = loadStats_(root, id) || newStats_(id, match[3]);
  foldRows_(st, added);
  saveStatsAndIndex_(root, st, file);
}

function loadStats_(root, id) {
  var it = getOrCreateFolder_(root, STATS_FOLDER).getFilesByName(id + '.json');
  if (!it.hasNext()) return null;
  try { return JSON.parse(it.next().getBlob().getDataAsString()); } catch (err) { return null; }
}

function saveStatsAndIndex_(root, st, file) {
  st.name = file.getName();
  st.fileId = file.getId();
  st.bytes = file.getSize();
  st.updated = new Date().toISOString();
  var statsFolder = getOrCreateFolder_(root, STATS_FOLDER);
  var it = statsFolder.getFilesByName(st.id + '.json');
  var json = JSON.stringify(st);
  if (it.hasNext()) it.next().setContent(json);
  else statsFolder.createFile(st.id + '.json', json, 'application/json');
  writeIndexEntry_(root, summaryOf_(st));
}

function newStats_(id, kind) {
  return {
    id: id, kind: kind, start: null, end: null, rows: 0, cells: 0,
    minPackV: null, maxPackV: null, minPackI: null, maxPackI: null,
    minCell: null, maxCell: null, maxSpreadMv: 0,
    // regression of (cell - median) on current: n, sum I, sum I^2, and per
    // cell sum D and sum D*I
    n: 0, sI: 0, sII: 0, sD: [], sDI: [],
    restN: 0, restD: [], loadBins: {},
    minV: [], maxV: [], tail: [],
    layout: null,
    tN: 0, tSum: 0, tMin: null, tMax: null,
    ahStart: null, ahStartTs: null, ahEnd: null, ahEndTs: null,
  };
}

// Column positions from a header line. Unknown columns are ignored.
function layoutFromHeader_(line) {
  var cols = line.split(','), L = { v: -1, a: -1, ah: -1, cells: [], temps: [] };
  for (var i = 0; i < cols.length; i++) {
    var c = cols[i].trim();
    if (c === 'packV') L.v = i;
    else if (c === 'packI') L.a = i;
    else if (c === 'ahRem') L.ah = i;
    else if (/^cell\d+$/.test(c)) L.cells.push(i);
    else if (/^temp\d+$/.test(c)) L.temps.push(i);
  }
  return L;
}

function median_(values) {
  var s = values.slice().sort(function (a, b) { return a - b; });
  var m = Math.floor(s.length / 2);
  return s.length % 2 ? s[m] : (s[m - 1] + s[m]) / 2;
}

function foldRows_(st, text) {
  var lines = text.split('\n');
  for (var i = 0; i < lines.length; i++) {
    var line = lines[i].trim();
    if (!line) continue;
    if (line.indexOf('timestamp') === 0) { st.layout = layoutFromHeader_(line); continue; }
    var cols = line.split(',');
    if (cols.length < 4) continue;
    var L = st.layout && st.layout.v >= 0 && st.layout.a >= 0 && st.layout.cells.length ? st.layout : null;
    var ts = cols[0], v = parseFloat(cols[L ? L.v : 1]), a = parseFloat(cols[L ? L.a : 2]);
    if (isNaN(a)) continue;
    var cells = [], c, cell;
    if (L) {
      for (c = 0; c < L.cells.length; c++) {
        cell = parseFloat(cols[L.cells[c]]);
        if (isNaN(cell) || cell < 1) { cells = []; break; } // damaged row: skip it whole
        cells.push(cell);
      }
    } else {
      // No header seen (stats from before v4): the original layout
      for (c = 3; c < cols.length; c++) {
        cell = parseFloat(cols[c]);
        if (isNaN(cell) || cell < 1) break; // unused/absent cells read near 0
        cells.push(cell);
      }
    }
    if (!cells.length) continue;

    if (L) {
      for (c = 0; c < L.temps.length; c++) {
        var tv = parseFloat(cols[L.temps[c]]);
        if (isNaN(tv)) continue; // sensor not fitted
        st.tN = (st.tN || 0) + 1; st.tSum = (st.tSum || 0) + tv;
        st.tMin = minOf_(st.tMin === undefined ? null : st.tMin, tv);
        st.tMax = maxOf_(st.tMax === undefined ? null : st.tMax, tv);
      }
      var ah = L.ah >= 0 ? parseFloat(cols[L.ah]) : NaN;
      if (!isNaN(ah)) {
        if (!st.ahStartTs || ts < st.ahStartTs) { st.ahStartTs = ts; st.ahStart = ah; }
        if (!st.ahEndTs || ts >= st.ahEndTs) { st.ahEndTs = ts; st.ahEnd = ah; }
      }
    }

    if (!st.start || ts < st.start) st.start = ts;
    if (!st.end || ts > st.end) st.end = ts;
    st.rows++;
    st.minPackV = minOf_(st.minPackV, v); st.maxPackV = maxOf_(st.maxPackV, v);
    st.minPackI = minOf_(st.minPackI, a); st.maxPackI = maxOf_(st.maxPackI, a);
    st.cells = Math.max(st.cells, cells.length);

    var med = median_(cells);
    var lo = cells[0], hi = cells[0], d = [];
    st.n++; st.sI += a; st.sII += a * a;
    var atRest = Math.abs(a) < REST_CURRENT_A;
    // Sessions started under script v4 or earlier keep the fixed threshold
    var binned = !!st.loadBins, underLoad = !binned && a >= LOAD_CURRENT_A;
    var bin = binned && a > 0 ? (st.loadBins[Math.floor(a / LOAD_BIN_A)] = st.loadBins[Math.floor(a / LOAD_BIN_A)] || { n: 0, d: [] }) : null;
    if (atRest) st.restN++;
    if (underLoad) st.loadN = (st.loadN || 0) + 1;
    if (bin) bin.n++;
    for (var k = 0; k < cells.length; k++) {
      var x = cells[k], dk = x - med;
      lo = Math.min(lo, x); hi = Math.max(hi, x);
      d.push(dk);
      st.sD[k] = (st.sD[k] || 0) + dk;
      st.sDI[k] = (st.sDI[k] || 0) + dk * a;
      if (atRest) st.restD[k] = (st.restD[k] || 0) + dk;
      if (underLoad) { st.loadD = st.loadD || []; st.loadD[k] = (st.loadD[k] || 0) + dk; }
      if (bin) bin.d[k] = (bin.d[k] || 0) + dk;
      st.minV[k] = minOf_(st.minV[k] === undefined ? null : st.minV[k], x);
      st.maxV[k] = maxOf_(st.maxV[k] === undefined ? null : st.maxV[k], x);
    }
    st.minCell = minOf_(st.minCell, lo); st.maxCell = maxOf_(st.maxCell, hi);
    st.maxSpreadMv = Math.max(st.maxSpreadMv, Math.round((hi - lo) * 1000));
    st.tail.push(d);
    if (st.tail.length > TAIL_ROWS) st.tail.shift();
  }
}

function round_(x, places) {
  if (x === null || x === undefined || isNaN(x)) return null;
  var f = Math.pow(10, places);
  return Math.round(x * f) / f;
}

// Rows and per-cell offset sums counted as "under load" for a session
function loadTotals_(st) {
  if (!st.loadBins) return { n: st.loadN || 0, d: st.loadD || [] };
  var out = { n: 0, d: [] };
  var peak = st.maxPackI;
  if (peak === null || peak === undefined || peak < MIN_LOAD_PEAK_A) return out;
  var threshold = LOAD_FRACTION * peak;
  Object.keys(st.loadBins).forEach(function (key) {
    if ((+key + 0.5) * LOAD_BIN_A < threshold) return; // band's middle below the threshold
    var b = st.loadBins[key];
    out.n += b.n;
    for (var k = 0; k < b.d.length; k++) out.d[k] = (out.d[k] || 0) + (b.d[k] || 0);
  });
  return out;
}

function healthOf_(st) {
  var cells = st.cells, h = { relIR: [], restMv: [], loadMv: [], minV: [], endMv: [] };
  var load = loadTotals_(st);
  var den = st.n * st.sII - st.sI * st.sI; // n^2 * variance of current
  var peakAbs = Math.max(Math.abs(st.maxPackI || 0), Math.abs(st.minPackI || 0));
  var minStd = Math.max(MIN_CURRENT_STD_A, MIN_CURRENT_STD_FRACTION * peakAbs);
  var irOk = st.n >= 20 && den > st.n * st.n * minStd * minStd;
  for (var k = 0; k < cells; k++) {
    var slope = irOk ? (st.n * (st.sDI[k] || 0) - st.sI * (st.sD[k] || 0)) / den : null; // V per A
    h.relIR.push(slope === null ? null : round_(-slope * 1000, 2));
    h.restMv.push(st.restN >= 5 ? round_((st.restD[k] || 0) / st.restN * 1000, 1) : null);
    h.loadMv.push(load.n >= 5 ? round_((load.d[k] || 0) / load.n * 1000, 1) : null);
    h.minV.push(round_(st.minV[k], 3));
    var tailSum = 0, tailN = 0;
    for (var t = 0; t < st.tail.length; t++) {
      if (st.tail[t][k] !== undefined) { tailSum += st.tail[t][k]; tailN++; }
    }
    h.endMv.push(tailN ? round_(tailSum / tailN * 1000, 1) : null);
  }
  return h;
}

function summaryOf_(st) {
  return {
    id: st.id, kind: st.kind, name: st.name, fileId: st.fileId, demo: !!st.demo,
    start: st.start, end: st.end, rows: st.rows, cells: st.cells,
    minPackV: st.minPackV, maxPackV: st.maxPackV, minPackI: st.minPackI, maxPackI: st.maxPackI,
    minCell: st.minCell, maxCell: st.maxCell, maxSpreadMv: st.maxSpreadMv,
    restRows: st.restN, loadRows: loadTotals_(st).n,
    tempMin: st.tMin === undefined ? null : st.tMin,
    tempMax: st.tMax === undefined ? null : st.tMax,
    tempAvg: st.tN ? round_(st.tSum / st.tN, 1) : null,
    ahStart: st.ahStart === undefined ? null : st.ahStart,
    ahEnd: st.ahEnd === undefined ? null : st.ahEnd,
    bytes: st.bytes, updated: st.updated,
    health: healthOf_(st),
  };
}

function writeIndexEntry_(root, entry) {
  var it = root.getFilesByName(INDEX_NAME);
  var indexFile = it.hasNext() ? it.next() : null;
  var index = null;
  if (indexFile) {
    try { index = JSON.parse(indexFile.getBlob().getDataAsString()); } catch (err) { index = null; }
  }
  if (!index || !index.sessions) index = { sessions: {} };
  index.version = 2;
  index.sessions[entry.id] = entry;
  var json = JSON.stringify(index);
  if (indexFile) indexFile.setContent(json);
  else root.createFile(INDEX_NAME, json, 'application/json');
}

function minOf_(a, b) { return (b === null || isNaN(b)) ? a : (a === null ? b : Math.min(a, b)); }
function maxOf_(a, b) { return (b === null || isNaN(b)) ? a : (a === null ? b : Math.max(a, b)); }

// --- One-off import of the old data.csv ---------------------------------------
//
// Firmware before v11 synced everything into one ever-growing data.csv. Run
// importLegacyDataCsv() once from the Apps Script editor (pick it in the
// function list, click Run) to split it into ride sessions, exactly as if
// each had been synced from the logger: a file per ride under sessions/,
// with health figures and index entries for the history page.
//   - A gap of more than IMPORT_GAP_MINUTES between rows starts a new ride.
//     Everything is filed as a ride (the old logs are all from riding).
//   - Old firmware wrote each row ~30 times; exact repeats are dropped.
//     Stray header lines and damaged rows (wrong number of cells) are skipped.
//   - It reads data.csv a few MB at a time, so its size doesn't matter. Apps
//     Script stops a run after 6 minutes, so the import saves its progress
//     and schedules itself to carry on a minute later until it's finished —
//     watch Executions (left sidebar) or check sessions/import-state.json.
//     Running it again after it finishes does nothing.
//   - resetLegacyImport() forgets the progress (it doesn't delete anything
//     already imported) — only needed to start over.
// data.csv itself is left untouched.

var IMPORT_GAP_MINUTES = 10;
var IMPORT_CHUNK_BYTES = 4 * 1024 * 1024;
var IMPORT_RUN_MS = 4.5 * 60 * 1000; // stop well inside Apps Script's 6-minute limit
var IMPORT_STATE_NAME = 'import-state.json';
var IMPORT_SOURCE_NAME = 'data.csv';

function importLegacyDataCsv() {
  var started = Date.now();
  deleteImportTriggers_();
  var folderId = PropertiesService.getScriptProperties().getProperty('DRIVE_FOLDER_ID');
  if (!folderId) throw new Error('DRIVE_FOLDER_ID script property is not set.');
  var srcIt = DriveApp.getFolderById(folderId).getFilesByName(IMPORT_SOURCE_NAME);
  if (!srcIt.hasNext()) { console.log('No ' + IMPORT_SOURCE_NAME + ' in the folder: nothing to import.'); return; }
  var source = srcIt.next();
  var size = source.getSize();
  var root = sessionsRoot_();
  var state = loadImportState_(root) || {
    offset: 0, carry: '', lastLine: null, lastMs: null,
    session: null, sessions: 0, rows: 0, repeats: 0, skipped: 0, done: false,
  };
  if (state.done) {
    console.log('Already imported: ' + state.sessions + ' rides, ' + state.rows + ' rows. (resetLegacyImport() to start over.)');
    return;
  }

  var pending = '';      // rows for the current session not yet written to Drive
  var st = state.session ? loadStats_(root, state.session.id) : null;

  // Writes what's pending for the current session and updates its figures
  function flush() {
    if (!state.session || !pending) return;
    var match = SESSION_ID_PATTERN.exec(state.session.id);
    var folder = getOrCreateFolder_(root, sessionMonthFolder_(match));
    var name = sessionFileName_(match);
    var it = folder.getFilesByName(name);
    var file;
    if (it.hasNext()) {
      file = it.next();
      file.setContent(file.getBlob().getDataAsString() + pending);
    } else {
      file = folder.createFile(name, csvHeader_(state.session.cells) + pending, 'text/csv');
    }
    foldRows_(st, pending);
    saveStatsAndIndex_(root, st, file);
    pending = '';
  }

  function startSession(ts, cells) {
    flush();
    // ID from the row's own timestamp digits: "2026-09-14 19:19:05" -> 20260914-191905
    var id = ts.substring(0, 4) + ts.substring(5, 7) + ts.substring(8, 10) + '-' +
      ts.substring(11, 13) + ts.substring(14, 16) + ts.substring(17, 19) + '-ride-' +
      ('000' + (state.sessions % 65536).toString(16)).slice(-4);
    state.session = { id: id, cells: cells };
    st = loadStats_(root, id) || newStats_(id, 'ride');
    state.sessions++;
  }

  while (state.offset < size && Date.now() - started < IMPORT_RUN_MS) {
    var end = Math.min(state.offset + IMPORT_CHUNK_BYTES, size) - 1;
    var text = state.carry + fetchRange_(source.getId(), state.offset, end);
    state.offset = end + 1;
    var lastNl = text.lastIndexOf('\n');
    if (state.offset < size) {
      state.carry = text.substring(lastNl + 1); // partial line: finish it next chunk
      text = text.substring(0, lastNl + 1);
    } else {
      state.carry = '';
    }
    var lines = text.split('\n');
    for (var i = 0; i < lines.length; i++) {
      var line = lines[i].replace(/\r$/, '');
      if (!line) continue;
      if (line.indexOf('timestamp') === 0) { state.skipped++; continue; }
      if (line === state.lastLine) { state.repeats++; continue; }
      var cols = line.split(',');
      var ms = parseRowTime_(cols[0]);
      if (ms === null || cols.length < 4) { state.skipped++; continue; }
      var cells = 0;
      for (var c = 3; c < cols.length && parseFloat(cols[c]) >= 1; c++) cells++;
      if (!state.session || state.lastMs === null || ms - state.lastMs > IMPORT_GAP_MINUTES * 60000) {
        startSession(cols[0], cells);
      } else if (cells !== state.session.cells) {
        state.skipped++; // damaged row
        continue;
      }
      pending += line + '\n';
      state.lastLine = line;
      state.lastMs = ms;
      state.rows++;
    }
    if (pending.length > 8 * 1024 * 1024) flush(); // keep memory in check on a very long ride
  }

  flush();
  state.done = state.offset >= size;
  saveImportState_(root, state);
  var progress = Math.round(state.offset / size * 100);
  if (state.done) {
    console.log('Import finished: ' + state.sessions + ' rides, ' + state.rows + ' rows kept, ' +
      state.repeats + ' repeated rows dropped, ' + state.skipped + ' skipped.');
  } else {
    ScriptApp.newTrigger('importLegacyDataCsv').timeBased().after(60 * 1000).create();
    console.log('Imported ' + progress + '% so far (' + state.sessions + ' rides); continuing automatically in a minute.');
  }
}

function resetLegacyImport() {
  deleteImportTriggers_();
  var it = sessionsRoot_().getFilesByName(IMPORT_STATE_NAME);
  if (it.hasNext()) it.next().setTrashed(true);
  console.log('Import progress forgotten. (Already-imported rides are still there; delete them from Drive and the index first if you want a clean re-import.)');
}

function deleteImportTriggers_() {
  ScriptApp.getProjectTriggers().forEach(function (t) {
    if (t.getHandlerFunction() === 'importLegacyDataCsv') ScriptApp.deleteTrigger(t);
  });
}

// Bytes [start, end] of a Drive file, without loading the whole file
function fetchRange_(fileId, start, end) {
  var resp = UrlFetchApp.fetch('https://www.googleapis.com/drive/v3/files/' + fileId + '?alt=media', {
    headers: { Authorization: 'Bearer ' + ScriptApp.getOAuthToken(), Range: 'bytes=' + start + '-' + end },
    muteHttpExceptions: true,
  });
  var code = resp.getResponseCode();
  if (code !== 206 && code !== 200) throw new Error('Reading data.csv failed: HTTP ' + code + ' ' + resp.getContentText().substring(0, 200));
  return resp.getContentText();
}

// "YYYY-MM-DD HH:MM:SS[.mmm]" -> milliseconds, ignoring time zones (only gaps matter)
function parseRowTime_(ts) {
  var m = /^(\d{4})-(\d{2})-(\d{2}) (\d{2}):(\d{2}):(\d{2})(?:\.(\d{1,3}))?$/.exec(ts);
  if (!m) return null;
  return Date.UTC(+m[1], +m[2] - 1, +m[3], +m[4], +m[5], +m[6], m[7] ? +m[7] : 0);
}

function csvHeader_(cells) {
  var h = 'timestamp,packV,packI';
  for (var i = 1; i <= cells; i++) h += ',cell' + i;
  return h + '\n';
}

function loadImportState_(root) {
  var it = root.getFilesByName(IMPORT_STATE_NAME);
  if (!it.hasNext()) return null;
  try { return JSON.parse(it.next().getBlob().getDataAsString()); } catch (err) { return null; }
}

function saveImportState_(root, state) {
  var it = root.getFilesByName(IMPORT_STATE_NAME);
  var json = JSON.stringify(state);
  if (it.hasNext()) it.next().setContent(json);
  else root.createFile(IMPORT_STATE_NAME, json, 'application/json');
}

// --- Demo data, for trying out the history page --------------------------------
//
// createDemoData() (run from the editor) writes about four months of MADE-UP
// rides and charges into sessions/, through the same health-figure code a
// real sync uses, so the history page has something to show. A story to
// spot in it: cell 26 is weak and slowly worsening; cell 24 starts healthy
// and drifts into "Watch"; cell 7 slowly sits lower at rest (capacity loss /
// self-discharge); in charges, cell 26 runs high at the end.
//
// removeDemoData() deletes all of it again. Demo sessions are recognised two
// ways — flagged demo in the index, AND an 8-character ID suffix starting
// "de30" (real and imported sessions always have 4) — and only sessions
// matching both are removed, so real data can't be touched.

var DEMO_SUFFIX = /-de30[0-9a-f]{4}$/;

function createDemoData() {
  var root = sessionsRoot_();
  // Kept fast: Drive calls are the slow part (~0.5-1 s each), so folders are
  // looked up once, nothing but the CSVs is written per session (demo data
  // needs no running-totals file: each session arrives whole), and the index
  // is read and written once at the end.
  var ctx = { root: root, folders: {}, entries: [] };
  var DAY = 864e5, made = 0;
  var start = Date.UTC(2026, 8, 7);              // 7 Sep 2026
  var weeks = 16;
  var rnd = seededRandom_(26);
  // Per-cell baseline resistance (absolute, mOhm) and rest offset (V)
  var baseR = [], baseOff = [];
  for (var c = 0; c < 26; c++) { baseR.push(1.0 + rnd() * 0.08); baseOff.push((rnd() - 0.5) * 0.004); }

  for (var w = 0; w < weeks; w++) {
    var k = w / (weeks - 1);                     // 0..1 through the four months
    var R = baseR.slice(), off = baseOff.slice();
    R[25] = 2.5 + 1.1 * k;   off[25] = -0.055 - 0.035 * k;   // cell 26: weak, worsening
    R[23] = 1.0 + 0.75 * k;                                   // cell 24: drifts into Watch
    off[6] = -0.03 * k;                                       // cell 7: sits lower at rest
    var days = [1, 4];                                        // rides on Tue and Fri
    for (var r = 0; r < days.length; r++) {
      var t0 = start + (w * 7 + days[r]) * DAY + (7.5 + rnd()) * 3600000;
      writeDemoSession_(ctx, t0, 'ride', made++, demoRide_(t0, R, off, rnd));
    }
    var c0 = start + (w * 7 + 5) * DAY + 19 * 3600000;       // a charge on Saturday evening
    writeDemoSession_(ctx, c0, 'charge', made++, demoCharge_(c0, R, off, rnd));
  }

  // One index update for all of them
  var it = root.getFilesByName(INDEX_NAME);
  var indexFile = it.hasNext() ? it.next() : null;
  var index = null;
  if (indexFile) {
    try { index = JSON.parse(indexFile.getBlob().getDataAsString()); } catch (err) { index = null; }
  }
  if (!index || !index.sessions) index = { sessions: {} };
  index.version = 2;
  ctx.entries.forEach(function (e) { index.sessions[e.id] = e; });
  var json = JSON.stringify(index);
  if (indexFile) indexFile.setContent(json);
  else root.createFile(INDEX_NAME, json, 'application/json');
  console.log('Demo data created: ' + made + ' sessions (' + weeks + ' weeks). Run removeDemoData() to delete them.');
}

function removeDemoData() {
  var root = sessionsRoot_();
  var it = root.getFilesByName(INDEX_NAME);
  if (!it.hasNext()) { console.log('No index: nothing to remove.'); return; }
  var indexFile = it.next();
  var index = JSON.parse(indexFile.getBlob().getDataAsString());
  var statsFolder = getOrCreateFolder_(root, STATS_FOLDER);
  var removed = 0;
  Object.keys(index.sessions || {}).forEach(function (id) {
    var s = index.sessions[id];
    if (!s.demo || !DEMO_SUFFIX.test(id)) return;   // both, or it isn't demo data
    try { DriveApp.getFileById(s.fileId).setTrashed(true); } catch (err) { /* already gone */ }
    var st = statsFolder.getFilesByName(id + '.json');
    if (st.hasNext()) st.next().setTrashed(true);
    delete index.sessions[id];
    removed++;
  });
  indexFile.setContent(JSON.stringify(index));
  console.log('Removed ' + removed + ' demo sessions (moved to Drive\'s Bin). Real and imported sessions are untouched.');
}

function writeDemoSession_(ctx, t0, kind, n, text) {
  var id = demoStamp_(t0, true) + '-' + kind + '-de30' + ('000' + n.toString(16)).slice(-4);
  var match = SESSION_ID_PATTERN.exec(id);
  var monthName = sessionMonthFolder_(match);
  var folder = ctx.folders[monthName] || (ctx.folders[monthName] = getOrCreateFolder_(ctx.root, monthName));
  var name = sessionFileName_(match);
  var old = folder.getFilesByName(name);
  if (old.hasNext()) old.next().setTrashed(true);   // re-running replaces, never duplicates
  var csv = csvHeader_(26) + text;
  var file = folder.createFile(name, csv, 'text/csv');
  var st = newStats_(id, kind);
  st.demo = true;
  foldRows_(st, text);
  st.name = name;
  st.fileId = file.getId();
  st.bytes = csv.length;
  st.updated = new Date().toISOString();
  ctx.entries.push(summaryOf_(st));
}

// A 15-20 minute ride: bursts to ~200 A, cruising, stops and a little regen,
// one row every 0.5 s while the cells sag with current and drift down with charge used.
function demoRide_(t0, R, off, rnd) {
  var rows = [], I = 0, soc = 0.9 - rnd() * 0.1, n = 1800 + Math.floor(rnd() * 600);
  for (var i = 0; i < n; i++) {
    var phase = (i % 400) / 400;
    var target = phase < 0.08 ? 180 + rnd() * 40 : phase < 0.7 ? 40 + rnd() * 50 : phase < 0.8 ? -15 : 0;
    I += (target - I) * 0.15 + (rnd() - 0.5) * 6;
    soc -= Math.max(I, 0) / 3600 / 2 / 100;                 // ~100 Ah pack, 0.5 s steps
    rows.push(demoRow_(t0 + i * 500, I, soc, R, off, rnd));
  }
  return rows.join('');
}

// A 3-hour charge at -15 A tapering at the top, one row every 30 s
function demoCharge_(t0, R, off, rnd) {
  var rows = [], soc = 0.5 + rnd() * 0.1;
  for (var i = 0; i < 360; i++) {
    var I = soc > 0.92 ? -15 * Math.max(0.1, (1 - soc) / 0.08) : -15;
    soc = Math.min(1, soc - I * 30 / 3600 / 100);
    var row = demoRow_(t0 + i * 30000, I, soc, R, off, rnd, soc > 0.9 ? 0.16 * (soc - 0.9) / 0.1 : 0);
    rows.push(row);
  }
  return rows.join('');
}

// One CSV row. Open-circuit voltage from state of charge, minus each cell's
// I*R sag, plus its offset; cell 26's offset grows as charge runs low (weak
// capacity), and `topBoost` lifts it near the top of a charge.
function demoRow_(ms, I, soc, R, off, rnd, topBoost) {
  var ocv = 3.4 + 0.75 * soc + 0.05 * Math.pow(soc, 4);
  var cells = [], sum = 0;
  for (var c = 0; c < 26; c++) {
    var v = ocv + off[c] - R[c] / 1000 * I + (rnd() - 0.5) * 0.002;
    if (c === 25) v -= 0.04 * (1 - soc) - (topBoost || 0);
    v = Math.round(v * 1000) / 1000;
    cells.push(v.toFixed(3));
    sum += v;
  }
  return demoStamp_(ms, false) + ',' + sum.toFixed(1) + ',' + I.toFixed(1) + ',' + cells.join(',') + '\n';
}

// UTC fields, so stamps come out the same whatever the script's time zone:
// "2026-09-08 08:12:00.500" (or "20260908-081200" for an ID)
function demoStamp_(ms, forId) {
  var d = new Date(ms), p = function (x, n) { return ('000' + x).slice(-(n || 2)); };
  var date = d.getUTCFullYear() + (forId ? '' : '-') + p(d.getUTCMonth() + 1) + (forId ? '' : '-') + p(d.getUTCDate());
  var time = p(d.getUTCHours()) + (forId ? '' : ':') + p(d.getUTCMinutes()) + (forId ? '' : ':') + p(d.getUTCSeconds());
  return forId ? date + '-' + time : date + ' ' + time + '.' + p(d.getUTCMilliseconds(), 3);
}

function seededRandom_(seed) {
  var s = seed;
  return function () { s = (s * 1103515245 + 12345) % 2147483648; return s / 2147483648; };
}

// --- Legacy single-file uploads (firmware before v11) ------------------------

// Appends the chunk to one persistent data.csv, stripping a leading header
// line from the first chunk of a sync if the file already exists.
function uploadLegacy_(e) {
  var folderId = PropertiesService.getScriptProperties().getProperty('DRIVE_FOLDER_ID');
  if (!folderId) throw new Error('DRIVE_FOLDER_ID script property is not set.');
  var folder = DriveApp.getFolderById(folderId);
  var filename = e.parameter.filename || 'data.csv';
  var isFirstChunk = e.parameter.first === 'true';
  var incoming = e.postData.contents;

  var existingFiles = folder.getFilesByName(filename);
  var file;
  if (existingFiles.hasNext()) {
    file = existingFiles.next();
    var existing = file.getBlob().getDataAsString();
    if (isFirstChunk) {
      var newlineIdx = incoming.indexOf('\n');
      if (newlineIdx !== -1 && incoming.substring(0, newlineIdx).indexOf('timestamp') === 0) {
        incoming = incoming.substring(newlineIdx + 1);
      }
    }
    file.setContent(existing + incoming);
  } else {
    file = folder.createFile(Utilities.newBlob(incoming, 'text/csv', filename));
  }
  return 'UPLOAD_SUCCESS: ' + file.getUrl();
}
