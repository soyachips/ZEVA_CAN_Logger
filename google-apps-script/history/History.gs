// ZEVA logger history page (Google Apps Script web app).
//
// A SEPARATE Apps Script project from the upload endpoint (Code.gs), so this
// page can be deployed with "Who has access: Only myself" — only you, signed
// in to Google, can open it — while the upload endpoint stays open for the
// logger page. Both read the same Drive folder.
//
// Setup (see the README, "History page"):
//   1. New project at script.google.com; add this file and History.html.
//   2. Project Settings > Script Properties: DRIVE_FOLDER_ID = the same
//      folder ID the upload script uses.
//   3. Deploy > New deployment > Web app: Execute as Me, Who has access:
//      Only myself. Open the URL (bookmark it / add it to the home screen).
//
// It reads <folder>/sessions/sessions-index.json, written by Code.gs v3+,
// and individual session CSVs on demand.

function doGet() {
  return HtmlService.createHtmlOutputFromFile('History')
    .setTitle('ZEVA BMS Cell Health')
    .addMetaTag('viewport', 'width=device-width, initial-scale=1');
}

// The "sessions" folder, or null if nothing has been synced yet
function sessionsFolder_() {
  var folderId = PropertiesService.getScriptProperties().getProperty('DRIVE_FOLDER_ID');
  if (!folderId) throw new Error('DRIVE_FOLDER_ID script property is not set (Project Settings > Script Properties).');
  var it = DriveApp.getFolderById(folderId).getFoldersByName('sessions');
  return it.hasNext() ? it.next() : null;
}

// An empty index before anything has been synced, so the page shows its
// "nothing synced yet" message rather than an error
function readIndex_() {
  var folder = sessionsFolder_();
  if (!folder) return { sessions: {} };
  var it = folder.getFilesByName('sessions-index.json');
  if (!it.hasNext()) return { sessions: {} };
  return JSON.parse(it.next().getBlob().getDataAsString());
}

// Called from the page: the whole index, as JSON text
function getIndex() {
  return JSON.stringify(readIndex_());
}

// Called from the page: one session's CSV. Only sessions listed in the index
// can be read, so this can't be used to open arbitrary Drive files.
function getSessionCsv(id) {
  var entry = readIndex_().sessions[id];
  if (!entry || !entry.fileId) throw new Error('Unknown session: ' + id);
  return DriveApp.getFileById(entry.fileId).getBlob().getDataAsString();
}
