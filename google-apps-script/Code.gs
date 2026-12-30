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

var SCRIPT_VERSION = 3;
var SESSION_ID_PATTERN = /^(\d{8})-(\d{6})-(ride|charge|legacy)-([0-9a-f]{4,8})$/;
var INDEX_NAME = 'sessions-index.json';
var STATS_FOLDER = 'stats';

// Cell health thresholds (see healthOf_)
var REST_CURRENT_A = 2;    // |current| below this counts as "at rest"
var LOAD_CURRENT_A = 30;   // discharge current at or above this counts as "under load"
var TAIL_ROWS = 10;        // rows averaged for the end-of-session (end of charge) offset
var MIN_CURRENT_STD_A = 10; // current must vary at least this much to estimate resistance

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
//   loadMv  average offset from the median under load (>= 30 A discharge), mV.
//   minV    lowest voltage the cell reached.
//   endMv   average offset over the session's last 10 rows, mV (for a charge:
//           where each cell finished relative to the others).
// Columns of each row: timestamp, packV, packI, cell1..cellN. Discharge
// current is positive.

function updateIndex_(root, id, match, file, added) {
  var statsFolder = getOrCreateFolder_(root, STATS_FOLDER);
  var statsName = id + '.json';
  var it = statsFolder.getFilesByName(statsName);
  var statsFile = it.hasNext() ? it.next() : null;
  var st = null;
  if (statsFile) {
    try { st = JSON.parse(statsFile.getBlob().getDataAsString()); } catch (err) { st = null; }
  }
  if (!st) st = newStats_(id, match[3]);

  foldRows_(st, added);
  st.name = file.getName();
  st.fileId = file.getId();
  st.bytes = file.getSize();
  st.updated = new Date().toISOString();

  var statsJson = JSON.stringify(st);
  if (statsFile) statsFile.setContent(statsJson);
  else statsFolder.createFile(statsName, statsJson, 'application/json');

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
    restN: 0, restD: [], loadN: 0, loadD: [],
    minV: [], maxV: [], tail: [],
  };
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
    if (!line || line.indexOf('timestamp') === 0) continue;
    var cols = line.split(',');
    if (cols.length < 4) continue;
    var ts = cols[0], v = parseFloat(cols[1]), a = parseFloat(cols[2]);
    if (isNaN(a)) continue;
    var cells = [];
    for (var c = 3; c < cols.length; c++) {
      var cell = parseFloat(cols[c]);
      if (isNaN(cell) || cell < 1) break; // unused/absent cells read near 0
      cells.push(cell);
    }
    if (!cells.length) continue;

    if (!st.start || ts < st.start) st.start = ts;
    if (!st.end || ts > st.end) st.end = ts;
    st.rows++;
    st.minPackV = minOf_(st.minPackV, v); st.maxPackV = maxOf_(st.maxPackV, v);
    st.minPackI = minOf_(st.minPackI, a); st.maxPackI = maxOf_(st.maxPackI, a);
    st.cells = Math.max(st.cells, cells.length);

    var med = median_(cells);
    var lo = cells[0], hi = cells[0], d = [];
    st.n++; st.sI += a; st.sII += a * a;
    var atRest = Math.abs(a) < REST_CURRENT_A, underLoad = a >= LOAD_CURRENT_A;
    if (atRest) st.restN++;
    if (underLoad) st.loadN++;
    for (var k = 0; k < cells.length; k++) {
      var x = cells[k], dk = x - med;
      lo = Math.min(lo, x); hi = Math.max(hi, x);
      d.push(dk);
      st.sD[k] = (st.sD[k] || 0) + dk;
      st.sDI[k] = (st.sDI[k] || 0) + dk * a;
      if (atRest) st.restD[k] = (st.restD[k] || 0) + dk;
      if (underLoad) st.loadD[k] = (st.loadD[k] || 0) + dk;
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

function healthOf_(st) {
  var cells = st.cells, h = { relIR: [], restMv: [], loadMv: [], minV: [], endMv: [] };
  var den = st.n * st.sII - st.sI * st.sI; // n^2 * variance of current
  var irOk = st.n >= 20 && den > st.n * st.n * MIN_CURRENT_STD_A * MIN_CURRENT_STD_A;
  for (var k = 0; k < cells; k++) {
    var slope = irOk ? (st.n * (st.sDI[k] || 0) - st.sI * (st.sD[k] || 0)) / den : null; // V per A
    h.relIR.push(slope === null ? null : round_(-slope * 1000, 2));
    h.restMv.push(st.restN >= 5 ? round_((st.restD[k] || 0) / st.restN * 1000, 1) : null);
    h.loadMv.push(st.loadN >= 5 ? round_((st.loadD[k] || 0) / st.loadN * 1000, 1) : null);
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
    id: st.id, kind: st.kind, name: st.name, fileId: st.fileId,
    start: st.start, end: st.end, rows: st.rows, cells: st.cells,
    minPackV: st.minPackV, maxPackV: st.maxPackV, minPackI: st.minPackI, maxPackI: st.maxPackI,
    minCell: st.minCell, maxCell: st.maxCell, maxSpreadMv: st.maxSpreadMv,
    restRows: st.restN, loadRows: st.loadN,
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
