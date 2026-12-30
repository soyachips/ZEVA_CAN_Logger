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

var SCRIPT_VERSION = 2;
var SESSION_ID_PATTERN = /^(\d{8})-(\d{6})-(ride|charge|legacy)-([0-9a-f]{4,8})$/;
var INDEX_NAME = 'sessions-index.json';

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

// --- Session index (for the history page) -----------------------------------

// Keeps one summary per session, updated from just the rows each upload adds.
// Columns: timestamp, packV, packI, cell1..cellN.
function updateIndex_(root, id, match, file, added) {
  var indexFile = null;
  var it = root.getFilesByName(INDEX_NAME);
  var index = { version: 1, sessions: {} };
  if (it.hasNext()) {
    indexFile = it.next();
    try { index = JSON.parse(indexFile.getBlob().getDataAsString()); } catch (err) { /* rebuilt below */ }
    if (!index.sessions) index.sessions = {};
  }

  var s = index.sessions[id] || {
    id: id, kind: match[3], name: file.getName(), fileId: file.getId(),
    start: null, end: null, rows: 0, cells: 0,
    minPackV: null, maxPackV: null, minPackI: null, maxPackI: null,
    minCell: null, maxCell: null, maxSpreadMv: 0,
  };

  var lines = added.split('\n');
  for (var i = 0; i < lines.length; i++) {
    var line = lines[i].trim();
    if (!line || line.indexOf('timestamp') === 0) continue;
    var cols = line.split(',');
    if (cols.length < 3) continue;
    var ts = cols[0], v = parseFloat(cols[1]), a = parseFloat(cols[2]);
    if (!s.start || ts < s.start) s.start = ts;
    if (!s.end || ts > s.end) s.end = ts;
    s.rows++;
    s.minPackV = minOf_(s.minPackV, v); s.maxPackV = maxOf_(s.maxPackV, v);
    s.minPackI = minOf_(s.minPackI, a); s.maxPackI = maxOf_(s.maxPackI, a);
    var lo = null, hi = null;
    for (var c = 3; c < cols.length; c++) {
      var cell = parseFloat(cols[c]);
      if (isNaN(cell)) continue;
      lo = minOf_(lo, cell); hi = maxOf_(hi, cell);
    }
    if (lo !== null) {
      s.cells = Math.max(s.cells, cols.length - 3);
      s.minCell = minOf_(s.minCell, lo); s.maxCell = maxOf_(s.maxCell, hi);
      s.maxSpreadMv = Math.max(s.maxSpreadMv, Math.round((hi - lo) * 1000));
    }
  }
  s.bytes = file.getSize();
  s.updated = new Date().toISOString();
  index.sessions[id] = s;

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
