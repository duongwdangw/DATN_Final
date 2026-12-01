/**
 * ESP32 Chấm công - Google Apps Script (Web App)
 *
 * Tầng 1: ChamCong     (log thô, chỉ thêm, không sửa)
 * Tầng 2: TongHopNgay  (mỗi nhân viên mỗi ngày 1 dòng)
 * Tầng 3: TongQuan     (số liệu hôm nay + thống kê tháng)
 *
 * Bên gọi:
 *  - ESP32 MAIN  (google_sheet.c): POST {token,id,method,device,event_id}
 *      cần phản hồi chứa "ok":true và "event_id":"<giống hệt>".
 *  - Laptop      (attendance_store.py): POST {action:"attendance_today",token}
 *      chỉ đọc, trả danh sách chấm công hôm nay.
 *
 * TRIỂN KHAI (sau MỖI lần sửa code):
 *   Deploy -> Manage deployments -> chọn deployment đang dùng -> bút chì
 *   -> Version: "New version" -> Deploy.  (URL giữ nguyên.)
 *   Execute as: Me  |  Who has access: Anyone
 *   Trước khi deploy: chạy configureSpreadsheet() trong editor và cấp quyền.
 *   Kiểm tra nhanh: mở URL /exec trên trình duyệt, xem version và ready.
 */

const API_VERSION = '2026-12-01-fix1';
const SPREADSHEET_KEY = 'ATTENDANCE_SPREADSHEET_ID';

const CFG = {
  // ID nằm giữa "/d/" và "/edit" trên URL Google Sheet.
  // Có thể để trống nếu script gắn với Sheet: chạy configureSpreadsheet()
  // MỘT LẦN trong editor để lưu ID vào Script Properties.
  // Với script độc lập, điền ID thật vào đây rồi chạy configureSpreadsheet().
  SPREADSHEET_ID: '',

  // Phải GIỐNG HỆT:
  //  - GSHEET_TOKEN trong ESP32_MAIN_IDF52/main/google_sheet.c
  //  - "attendance_token" trong LAPTOP_SERVER/config.json
  API_TOKEN: 'ESP32_CHAM_CONG_2026',

  TZ: 'Asia/Ho_Chi_Minh',

  SH_STAFF: 'NhanVien',                // A = ID, B = HoTen, C = TrangThai
  SH_LOG:   'ChamCong',
  SH_DAY:   'TongHopNgay',
  SH_DASH:  'TongQuan',
  ACTIVE_TEXT: 'hoạt động',            // so sánh không phân biệt hoa thường

  ON_TIME_FROM:  '07:00',              // bắt đầu cửa sổ check-in đúng giờ
  ON_TIME_UNTIL: '09:30',              // tính cả phút 09:30
  WORK_HOURS:    9,                    // giờ ra chuẩn = giờ vào thực tế + 9 tiếng
  ABSENCE_FROM:  '18:30',              // mốc kết thúc ca muộn nhất đúng giờ
  DEDUPE_MIN: 5,                       // khoảng cách tối thiểu giữa giờ vào và giờ ra; log vẫn ghi mọi sự kiện
  OFF_DAYS: [0],                       // ngày nghỉ tuần: 0=CN, 6=T7 (ví dụ [0,6])
  MAX_EMP: 200                         // số dòng nhân viên tối đa ở bảng tháng
};

const LOG_HEADERS = ['ThoiGian', 'ID', 'HoTen', 'PhuongThuc', 'ThietBi', 'EventID'];
const DAY_HEADERS = ['Ngày', 'ID', 'Họ tên', 'Giờ vào', 'Giờ ra', 'Số lần quét', 'Phương thức', 'Trạng thái', 'Key', 'LastScan'];
const DAY_FORMATS = ['dd/MM/yyyy', '@', 'General', 'HH:mm:ss', 'HH:mm:ss', '0', 'General', 'General', 'General', 'HH:mm:ss'];
const EVENT_ID_RE = /^[0-9a-f]{32}$/;
const METHODS = ['RFID', 'FINGER', 'FACE'];

/* ============================ Helpers ============================ */

let ssCache_ = null;

/** Chạy từ EDITOR một lần; không sửa hoặc xóa dữ liệu bảng tính. */
function configureSpreadsheet() {
  const configured = String(CFG.SPREADSHEET_ID || '').trim();
  const ss = configured ? SpreadsheetApp.openById(configured) : SpreadsheetApp.getActiveSpreadsheet();
  if (!ss) throw new Error('Mở Apps Script từ Google Sheet hoặc điền CFG.SPREADSHEET_ID.');
  PropertiesService.getScriptProperties().setProperty(SPREADSHEET_KEY, ss.getId());
  ssCache_ = ss;
  Logger.log('Đã liên kết bảng tính: ' + ss.getName());
  diagnose();
}

/** Web App và trigger luôn mở bảng tính bằng ID, không dùng active sheet. */
function ss_() {
  if (ssCache_) return ssCache_;
  const id = String(CFG.SPREADSHEET_ID || '').trim() ||
    PropertiesService.getScriptProperties().getProperty(SPREADSHEET_KEY);
  if (!id) throw new Error('SPREADSHEET_NOT_CONFIGURED');
  ssCache_ = SpreadsheetApp.openById(id);
  return ssCache_;
}

function ensureRows_(sh, required) {
  const max = sh.getMaxRows();
  if (required > max) sh.insertRowsAfter(max, required - max);
}

// Không cho dữ liệu text từ client bị diễn giải thành công thức.
function safeText_(value) {
  const s = String(value == null ? '' : value);
  return /^[=+@\-]/.test(s) ? "'" + s : s;
}

function reject_(code, extra) {
  console.warn('ATTENDANCE_REJECT ' + code);
  return json_(Object.assign({ok: false, error: code}, extra || {}));
}

function fmt_(d, f) { return Utilities.formatDate(d, CFG.TZ, f); }
function dayStart_(d) { return Utilities.parseDate(fmt_(d, 'yyyy-MM-dd'), CFG.TZ, 'yyyy-MM-dd'); }
function keyOf_(day, id) { return fmt_(day, 'yyyy-MM-dd') + '|' + String(id); }
function toMin_(hhmm) { const p = hhmm.split(':'); return Number(p[0]) * 60 + Number(p[1]); }
function minOfDay_(d) { return Number(fmt_(d, 'HH')) * 60 + Number(fmt_(d, 'mm')); }
function dow_(d) { return Number(fmt_(d, 'u')) % 7; }            // 0 = Chủ nhật
function json_(o) {
  return ContentService.createTextOutput(JSON.stringify(o)).setMimeType(ContentService.MimeType.JSON);
}

function isActive_(status) {
  return String(status || '').trim().normalize('NFC').toLowerCase() ===
         CFG.ACTIVE_TEXT.normalize('NFC').toLowerCase();
}

/** ID trong sheet có thể là số (101) hoặc chữ ("101"): chuẩn hóa về chuỗi. */
function normId_(v) {
  if (typeof v === 'number' && isFinite(v) && Math.floor(v) === v) return String(v);
  return String(v == null ? '' : v).trim();
}

function getStaff_() {
  const sh = ss_().getSheetByName(CFG.SH_STAFF);
  const list = [];
  if (!sh || sh.getLastRow() < 2) return list;
  sh.getRange(2, 1, sh.getLastRow() - 1, 3).getDisplayValues().forEach(r => {
    const id = normId_(r[0]);
    if (id) list.push({ id: id, name: String(r[1]).trim(), status: String(r[2]).trim(), active: isActive_(r[2]) });
  });
  return list;
}

/* Quy tắc giờ làm linh hoạt, theo ngày lịch Việt Nam.
 * Check-in 07:00–09:30 (tính cả phút 09:30): đúng giờ.
 * Trước 07:00: đến sớm; sau 09:30: đi muộn.
 * Giờ ra chuẩn = thời điểm check-in thực tế + 9 giờ.
 * Giữ nguyên điều kiện nhận giờ ra cách giờ vào ít nhất DEDUPE_MIN phút.
 * Lưu ý (OT) là nhãn thời gian, không phải phê duyệt tăng ca.
 */
function expectedOut_(first) {
  return new Date(first.getTime() + CFG.WORK_HOURS * 3600000);
}

function status_(day, first, last, count, now) {
  if (count === 0) return 'Vắng';
  const hasOut = count >= 2 &&
    last.getTime() - first.getTime() >= CFG.DEDUPE_MIN * 60000;
  const fm = minOfDay_(first);
  const expected = expectedOut_(first).getTime();
  const parts = [];

  if (fm < toMin_(CFG.ON_TIME_FROM)) parts.push('Đến sớm');
  else if (fm > toMin_(CFG.ON_TIME_UNTIL)) parts.push('Đi muộn');

  if (!hasOut) {
    const isToday = day.getTime() === dayStart_(now).getTime();
    parts.push(isToday && now.getTime() < expected ? 'Đang làm' : 'Thiếu giờ ra');
  } else if (last.getTime() < expected) {
    parts.push('Về sớm');
  } else if (last.getTime() > expected) {
    parts.push('Lưu ý (OT)');
  }
  return parts.length ? parts.join(', ') : 'Đúng giờ';
}

function buildRow_(day, id, name, first, last, count, methods, now) {
  const key = keyOf_(day, id);
  if (count === 0) return [day, id, name, '', '', 0, '', 'Vắng', key, ''];
  const hasOut = (last.getTime() - first.getTime()) >= CFG.DEDUPE_MIN * 60000;
  return [day, id, name, first, hasOut ? last : '', count, methods.join(', '),
          status_(day, first, last, count, now), key, last];
}

/** Bảo đảm cột F của log là "EventID". Trả về mã lỗi hoặc ''. */
function ensureEventColumn_(logSheet) {
  const header = String(logSheet.getRange(1, 6).getValue()).trim();
  if (header === 'EventID') return '';
  if (header) return 'EVENT_COLUMN_CONFLICT';
  const n = logSheet.getLastRow();
  if (n > 1 && logSheet.getRange(2, 6, n - 1, 1).getValues().some(r => r[0] !== '')) {
    return 'EVENT_COLUMN_CONFLICT';
  }
  logSheet.getRange(1, 6).setValue('EventID').setFontWeight('bold');
  return '';
}

/* ============================ Nhận dữ liệu từ ESP32 ============================ */

/** Mở URL /exec trên trình duyệt để kiểm tra deployment đang chạy phiên bản nào. */
function doGet() {
  // Kiểm tra cấu hình, không trả tên bảng tính, token hoặc dữ liệu nhân viên.
  try {
    const ss = ss_();
    const ready = !!(ss.getSheetByName(CFG.SH_STAFF) && ss.getSheetByName(CFG.SH_LOG));
    return json_({ok: ready, version: API_VERSION, ready: ready,
      message: ready ? 'ESP32 Attendance API is running' : 'SHEET_NOT_FOUND'});
  } catch (err) {
    console.error('doGet: ' + err);
    return json_({ok: false, version: API_VERSION, ready: false,
      error: String(err.message || err) === 'SPREADSHEET_NOT_CONFIGURED' ?
        'SPREADSHEET_NOT_CONFIGURED' : 'SPREADSHEET_OPEN_FAILED'});
  }
}

function doPost(e) {
  const lock = LockService.getScriptLock();
  let locked = false;
  try {
    if (!e || !e.postData || !e.postData.contents) return reject_('NO_DATA');
    let data;
    try { data = JSON.parse(e.postData.contents); }
    catch (err) { return reject_('BAD_JSON'); }
    if (!data || data.token !== CFG.API_TOKEN) return reject_('INVALID_TOKEN');

    // API chỉ đọc của laptop giữ nguyên schema cũ.
    if (data.action === 'attendance_today') return attendanceToday_();
    if (data.action) return reject_('UNKNOWN_ACTION');

    const id = normId_(data.id);
    let method = String(data.method || '').trim().toUpperCase();
    const device = String(data.device || '').trim();
    const eventId = data.event_id == null ? '' : String(data.event_id);
    // Tương thích tên phương thức vân tay; lưu tên chuẩn FINGER.
    if (method === 'FINGERPRINT') method = 'FINGER';
    if (!id) return reject_('MISSING_ID');
    if (!method) return reject_('MISSING_METHOD');
    if (METHODS.indexOf(method) < 0) return reject_('INVALID_METHOD', {method: method});
    if (eventId && !EVENT_ID_RE.test(eventId)) return reject_('INVALID_EVENT_ID');

    const ss = ss_();
    const logSheet = ss.getSheetByName(CFG.SH_LOG);
    if (!ss.getSheetByName(CFG.SH_STAFF) || !logSheet) return reject_('SHEET_NOT_FOUND');

    // Firmware timeout 8000 ms mỗi HTTP hop; không chờ lock 20 giây như bản cũ.
    if (!lock.tryLock(3000)) return reject_('SERVER_BUSY');
    locked = true;
    const colErr = ensureEventColumn_(logSheet);
    if (colErr) return reject_(colErr);
    if (logSheet.getLastRow() === 1 && !logSheet.getRange(1, 1).getValue()) {
      logSheet.getRange(1, 1, 1, 6).setValues([LOG_HEADERS]);
    }

    // Kiểm tra EventID trước trạng thái nhân viên để retry bản ghi đã lưu
    // vẫn được xác nhận kể cả khi thông tin nhân viên thay đổi sau đó.
    if (eventId && logSheet.getLastRow() > 1) {
      const found = logSheet.getRange(2, 6, logSheet.getLastRow() - 1, 1)
        .createTextFinder(eventId).matchEntireCell(true).matchCase(true).findNext();
      if (found) {
        const old = logSheet.getRange(found.getRow(), 1, 1, 6).getDisplayValues()[0];
        const oldMethod = String(old[3]).trim().toUpperCase().replace(/^FINGERPRINT$/, 'FINGER');
        if (normId_(old[1]) !== id || oldMethod !== method || String(old[4]) !== device) {
          return reject_('EVENT_ID_CONFLICT');
        }
        return json_({ok: true, id: id, name: String(old[2]), method: method,
          device: device, event_id: eventId, duplicate: true});
      }
    }

    // Giữ chính sách xác thực nhân viên từ bản gốc.
    const emp = getStaff_().find(s => s.id === id);
    if (!emp) return reject_('EMPLOYEE_NOT_FOUND', {id: id});
    if (!emp.active) return reject_('EMPLOYEE_INACTIVE', {id: id, status: emp.status});

    const now = new Date();
    const row = logSheet.getLastRow() + 1;
    ensureRows_(logSheet, row);
    const range = logSheet.getRange(row, 1, 1, 6);
    range.setNumberFormats([['dd/MM/yyyy HH:mm:ss', '@', '@', '@', '@', '@']]);
    range.setValues([[now, safeText_(id), safeText_(emp.name), method, safeText_(device), eventId]]);
    // Chỉ báo OK sau khi yêu cầu ghi log thô đã được flush.
    SpreadsheetApp.flush();
    console.info('ATTENDANCE_WRITTEN row=' + row + ' method=' + method + ' event=' + eventId);

    // Lỗi tổng hợp không được biến một log thô đã lưu thành thất bại.
    if (ss.getSheetByName(CFG.SH_DAY)) {
      try { upsertDay_(emp.id, emp.name, method, now); SpreadsheetApp.flush(); }
      catch (err) { console.error('SUMMARY_UPDATE_FAILED: ' + err); }
    }
    // JSON.stringify tạo đúng chuỗi "ok":true và "event_id":"..." cho firmware.
    return json_({ok: true, id: id, name: emp.name, method: method, device: device, event_id: eventId});
  } catch (err) {
    console.error('ATTENDANCE_ERROR ' + (err.stack || err));
    return reject_(String(err.message || err) === 'SPREADSHEET_NOT_CONFIGURED' ?
      'SPREADSHEET_NOT_CONFIGURED' : 'SERVER_ERROR');
  } finally {
    if (locked) lock.releaseLock();
  }
}

function upsertDay_(id, name, method, now) {
  const sh = ss_().getSheetByName(CFG.SH_DAY);
  const day = dayStart_(now);
  const key = keyOf_(day, id);

  let rowIdx = 0;
  if (sh.getLastRow() >= 2) {
    const f = sh.getRange(2, 9, sh.getLastRow() - 1, 1).createTextFinder(key).matchEntireCell(true).findNext();
    if (f) rowIdx = f.getRow();
  }

  let first = now, count = 1, methods = [method];
  if (rowIdx) {
    const r = sh.getRange(rowIdx, 1, 1, 10).getValues()[0];
    if (Number(r[5]) > 0) {
      if (r[3] instanceof Date) first = r[3];
      count = Number(r[5]) + 1;
      methods = String(r[6]).split(', ').filter(Boolean);
      if (methods.indexOf(method) < 0) methods.push(method);
    }
  }
  const row = buildRow_(day, id, name, first, now, count, methods, now);
  row[1] = safeText_(row[1]);
  row[2] = safeText_(row[2]);

  if (!rowIdx) {                       // dòng mới chèn lên đầu: ngày mới nhất nằm trên cùng
    sh.insertRowBefore(2);
    rowIdx = 2;
    sh.getRange(rowIdx, 1, 1, 10).clearFormat();
  }
  const rg = sh.getRange(rowIdx, 1, 1, 10);
  rg.setNumberFormats([DAY_FORMATS]);
  rg.setValues([row]);
}

/* ============================ Tổng hợp lại toàn bộ từ log thô ============================ */

function rebuildSummary() {
  const lock = LockService.getScriptLock();
  lock.waitLock(30000);
  try {
    const now = new Date();
    const today = dayStart_(now);
    const staff = getStaff_();
    const nameOf = {};
    staff.forEach(s => nameOf[s.id] = s.name);

    const logSh = ss_().getSheetByName(CFG.SH_LOG);
    const groups = {};
    let minDay = today;
    if (logSh && logSh.getLastRow() >= 2) {
      logSh.getRange(2, 1, logSh.getLastRow() - 1, 4).getValues().forEach(r => {
        if (!(r[0] instanceof Date)) return;
        const id = normId_(r[1]);
        if (!id) return;
        const day = dayStart_(r[0]);
        if (day < minDay) minDay = day;
        const k = keyOf_(day, id);
        let g = groups[k];
        if (!g) g = groups[k] = { day: day, id: id, name: nameOf[id] || String(r[2] || ''),
                                  first: r[0], last: r[0], count: 0, methods: [] };
        if (r[0] < g.first) g.first = r[0];
        if (r[0] > g.last) g.last = r[0];
        g.count++;
        const m = String(r[3]).toUpperCase();
        if (m && g.methods.indexOf(m) < 0) g.methods.push(m);
      });
    }

    const rows = Object.keys(groups).map(k => {
      const g = groups[k];
      return buildRow_(g.day, g.id, g.name, g.first, g.last, g.count, g.methods, now);
    });

    // Dòng "Vắng": nhân viên Hoạt Động, ngày làm việc, không có lần quét nào
    const shiftEnded = minOfDay_(now) >= toMin_(CFG.ABSENCE_FROM);
    for (let d = new Date(minDay); d <= today; d = dayStart_(new Date(d.getTime() + 86400000 + 3600000))) {
      if (CFG.OFF_DAYS.indexOf(dow_(d)) >= 0) continue;
      if (d.getTime() === today.getTime() && !shiftEnded) continue;
      staff.forEach(s => {
        if (s.active && !groups[keyOf_(d, s.id)])
          rows.push(buildRow_(new Date(d), s.id, s.name, null, null, 0, [], now));
      });
    }

    rows.sort((a, b) => (b[0] - a[0]) || String(a[1]).localeCompare(String(b[1]), undefined, { numeric: true }));

    const sh = ss_().getSheetByName(CFG.SH_DAY);
    if (!sh) throw new Error('SHEET_NOT_FOUND: TongHopNgay');
    if (sh.getLastRow() >= 2) sh.getRange(2, 1, sh.getLastRow() - 1, 10).clear();
    if (rows.length) {
      ensureRows_(sh, rows.length + 1);
      rows.forEach(r => { r[1] = safeText_(r[1]); r[2] = safeText_(r[2]); });
      const rg = sh.getRange(2, 1, rows.length, 10);
      rg.setNumberFormats(rows.map(() => DAY_FORMATS));
      rg.setValues(rows);
    }
  } finally {
    lock.releaseLock();
  }
}

/* ============================ Thiết lập (chạy 1 lần) ============================ */

function setup() {
  configureSpreadsheet();
  const ss = ss_();
  ss.setSpreadsheetTimeZone(CFG.TZ);
  const getOrCreate = n => ss.getSheetByName(n) || ss.insertSheet(n);
  const staff = getOrCreate(CFG.SH_STAFF);
  if (staff.getLastRow() === 0) {
    staff.getRange(1, 1, 1, 3).setValues([['ID', 'HoTen', 'TrangThai']]);
    staff.getRange('A2:A').setNumberFormat('@');
  }
  const log = getOrCreate(CFG.SH_LOG);
  const day = getOrCreate(CFG.SH_DAY);
  const dash = getOrCreate(CFG.SH_DASH);

  // Log thô: sửa lại hàng tiêu đề (không đụng dữ liệu)
  const colErr = ensureEventColumn_(log);
  if (colErr) throw new Error(colErr + ': ô F1 của ChamCong đang có tiêu đề khác "EventID"');
  log.getRange(1, 1, 1, 6).setValues([LOG_HEADERS]).setFontWeight('bold');
  log.getRange('A2:A').setNumberFormat('dd/MM/yyyy HH:mm:ss');
  if (log.getProtections(SpreadsheetApp.ProtectionType.SHEET).length === 0)
    log.protect().setDescription('Log thô - không sửa').setWarningOnly(true);

  // Tổng hợp ngày
  // Không xóa toàn sheet; rebuildSummary() sẽ tái tạo dữ liệu từ log thô.
  day.getRange(1, 1, 1, 10).setValues([DAY_HEADERS]).setFontWeight('bold').setBackground('#1f4e79').setFontColor('#ffffff');
  day.setFrozenRows(1);
  day.hideColumns(9, 2);
  [95, 60, 170, 85, 85, 90, 140, 220].forEach((w, i) => day.setColumnWidth(i + 1, w));
  day.getRange('A2:A').setNumberFormat('dd/MM/yyyy');
  day.getRange('D2:E').setNumberFormat('HH:mm:ss');
  if (day.getFilter()) day.getFilter().remove();
  day.getRange(1, 1, day.getMaxRows(), 8).createFilter();

  const rng = day.getRange(2, 8, day.getMaxRows() - 1, 1);
  const rule = (txt, bg, fg) => SpreadsheetApp.newConditionalFormatRule()
    .whenTextContains(txt).setBackground(bg).setFontColor(fg).setRanges([rng]).build();
  day.setConditionalFormatRules([
    rule('Vắng',         '#f4c7c3', '#a61c00'),
    rule('Thiếu giờ ra', '#fce8b2', '#7f6000'),
    rule('Lưu ý',        '#e1d5f0', '#4a2c7a'),
    rule('Đi muộn',      '#fff2cc', '#7f6000'),
    rule('Về sớm',       '#fff2cc', '#7f6000'),
    rule('Đang làm',     '#d9e8fb', '#1c4587'),
    rule('Đúng giờ',     '#d9ead3', '#274e13')
  ]);

  setupDashboard_(dash);
  rebuildSummary();
  installTrigger();
  Logger.log('Setup xong. Nhớ Deploy -> Manage deployments -> New version cho Web App.');
}

function setupDashboard_(dash) {
  dash.clear();
  const D = CFG.SH_DAY, S = CFG.SH_STAFF;
  dash.getRange('A1').setValue('TỔNG QUAN CHẤM CÔNG').setFontSize(16).setFontWeight('bold');

  // Nhãn (cột A) ghi bằng setValues; công thức (cột B) ghi bằng setFormulas.
  // (setFormulas với chữ thường sẽ gây "Formula parse error".)
  const writeRows = (startRow, rows) => {
    dash.getRange(startRow, 1, rows.length, 1).setValues(rows.map(r => [r[0]]));
    dash.getRange(startRow, 2, rows.length, 1).setFormulas(rows.map(r => [r[1]]));
  };

  writeRows(3, [['Hôm nay', '=TODAY()']]);
  dash.getRange('B3').setNumberFormat('dd/MM/yyyy');

  writeRows(4, [
    ['Tổng nhân viên (Hoạt Động)', '=COUNTIF(' + S + '!C2:C,"Hoạt Động")'],
    ['Có mặt',           '=COUNTIFS(' + D + '!A:A,$B$3,' + D + '!F:F,">0")'],
    ['Chưa chấm / vắng', '=B4-B5'],
    ['Đi muộn',          '=COUNTIFS(' + D + '!A:A,$B$3,' + D + '!H:H,"*Đi muộn*")'],
    ['Thiếu giờ ra',     '=COUNTIFS(' + D + '!A:A,$B$3,' + D + '!H:H,"*Thiếu giờ ra*")'],
    ['Về sớm',           '=COUNTIFS(' + D + '!A:A,$B$3,' + D + '!H:H,"*Về sớm*")'],
    ['Lưu ý (OT)',       '=COUNTIFS(' + D + '!A:A,$B$3,' + D + '!H:H,"*Lưu ý*")']
  ]);

  writeRows(12, [
    ['Từ ngày (đổi để xem tháng khác)', '=DATE(YEAR(TODAY()),MONTH(TODAY()),1)'],
    ['Đến ngày', '=EOMONTH(B12,0)']
  ]);
  dash.getRange('B12:B13').setNumberFormat('dd/MM/yyyy');

  dash.getRange('A15:H15').setValues([['ID', 'Họ tên', 'Số ngày công', 'Đi muộn', 'Về sớm', 'Thiếu giờ ra', 'Lưu ý (OT)', 'Vắng']])
    .setFontWeight('bold').setBackground('#1f4e79').setFontColor('#ffffff');

  const cnt = (r, extra) =>
    '=IF($A' + r + '="","",COUNTIFS(' + D + '!$B:$B,$A' + r + ',' + D + '!$A:$A,">="&$B$12,' +
    D + '!$A:$A,"<="&$B$13,' + extra + '))';
  const formulas = [];
  for (let i = 0; i < CFG.MAX_EMP; i++) {
    const r = 16 + i, s = 2 + i;
    formulas.push([
      '=IF(' + S + '!A' + s + '="","",' + S + '!A' + s + ')',
      '=IF($A' + r + '="","",' + S + '!B' + s + ')',
      cnt(r, D + '!$F:$F,">0"'),
      cnt(r, D + '!$H:$H,"*Đi muộn*"'),
      cnt(r, D + '!$H:$H,"*Về sớm*"'),
      cnt(r, D + '!$H:$H,"*Thiếu giờ ra*"'),
      cnt(r, D + '!$H:$H,"*Lưu ý*"'),
      cnt(r, D + '!$H:$H,"Vắng"')
    ]);
  }
  ensureRows_(dash, 15 + CFG.MAX_EMP);
  dash.getRange(16, 1, CFG.MAX_EMP, 8).setFormulas(formulas);
  dash.getRange('A3:A13').setFontWeight('bold');
  dash.setColumnWidth(1, 260);
  dash.setColumnWidth(2, 170);
  [3, 4, 5, 6, 7, 8].forEach(c => dash.setColumnWidth(c, 110));
}

/* Trigger: mỗi ngày 23h tự tổng hợp lại, chốt Vắng / Thiếu giờ ra */
function installTrigger() {
  ScriptApp.getProjectTriggers().forEach(t => {
    if (t.getHandlerFunction() === 'rebuildSummary') ScriptApp.deleteTrigger(t);
  });
  ScriptApp.newTrigger('rebuildSummary').timeBased().everyDays(1).atHour(23).inTimezone(CFG.TZ).create();
}

/* ============================ Web laptop: chấm công hôm nay (chỉ đọc) ============================ */

/* Read-only daily view. Called through authenticated POST, not public GET.
 * Định dạng khớp LAPTOP_SERVER/attendance_store.py (_validate_sheet). */
function attendanceToday_() {
  const sh = ss_().getSheetByName(CFG.SH_LOG);
  if (!sh) return json_({ ok: false, error: 'SHEET_NOT_FOUND' });
  const now = new Date();
  const today = fmt_(now, 'yyyy-MM-dd');
  const groups = new Map();
  const n = sh.getLastRow();
  if (n > 1) {
    const hasEvent = String(sh.getRange(1, 6).getValue()).trim() === 'EventID';
    const rows = sh.getRange(2, 1, n - 1, hasEvent ? 6 : 5).getValues();
    rows.forEach((r, i) => {
      if (!(r[0] instanceof Date) || !Number.isFinite(r[0].getTime()) || fmt_(r[0], 'yyyy-MM-dd') !== today) return;
      const id = normId_(r[1]);
      if (!id) return;
      const entry = { time: fmt_(r[0], 'HH:mm:ss'), timestamp_ms: r[0].getTime(), method: String(r[3]),
                      event_id: hasEvent ? String(r[5] || '') : '', device: String(r[4]), row: i + 2 };
      if (!groups.has(id)) groups.set(id, { id: id, name: String(r[2]), events: [] });
      groups.get(id).events.push(entry);
    });
  }
  const people = Array.from(groups.values()).map(g => {
    g.events.sort((a, b) => a.timestamp_ms - b.timestamp_ms || a.row - b.row);
    const first = g.events[0], last = g.events[g.events.length - 1];
    const firstDate = new Date(first.timestamp_ms);
    const lastDate = new Date(last.timestamp_ms);
    const expected = expectedOut_(firstDate);
    return { id: g.id, name: g.name, arrival: first,
      departure: last.timestamp_ms - first.timestamp_ms >= CFG.DEDUPE_MIN * 60000 ? last : null,
      count: g.events.length,
      expected_departure: fmt_(expected, 'HH:mm:ss'),
      expected_departure_date: fmt_(expected, 'yyyy-MM-dd'),
      status: status_(dayStart_(firstDate), firstDate, lastDate, g.events.length, now) };
  });
  people.sort((a, b) => a.arrival.timestamp_ms - b.arrival.timestamp_ms ||
                        a.id.localeCompare(b.id, undefined, { numeric: true }));
  return json_({ ok: true, date: today, timezone: CFG.TZ, people: people });
}

/* ============================ Chẩn đoán (chạy trong editor) ============================ */

/**
 * Chọn hàm "diagnose" -> Run -> xem Execution log.
 * Không ghi dữ liệu. Báo đúng lý do mà doPost sẽ từ chối.
 */
function diagnose() {
  const out = [];
  const ok = (m) => out.push('OK   ' + m);
  const bad = (m) => out.push('LỖI  ' + m);
  try {
    const ss = ss_();
    ok('Mở được bảng tính: "' + ss.getName() + '"');
    ok('Múi giờ bảng tính: ' + ss.getSpreadsheetTimeZone() + (ss.getSpreadsheetTimeZone() === CFG.TZ ? '' : '  (nên chạy setup())'));

    [CFG.SH_STAFF, CFG.SH_LOG, CFG.SH_DAY, CFG.SH_DASH].forEach(n =>
      ss.getSheetByName(n) ? ok('Có sheet ' + n) : bad('Thiếu sheet ' + n + ' (chạy setup())'));

    const log = ss.getSheetByName(CFG.SH_LOG);
    if (log) {
      const f1 = String(log.getRange(1, 6).getValue()).trim();
      if (f1 === 'EventID') ok('ChamCong!F1 = EventID');
      else if (!f1) ok('ChamCong!F1 trống: sẽ tự ghi "EventID" ở lần chấm đầu');
      else bad('ChamCong!F1 = "' + f1 + '" -> EVENT_COLUMN_CONFLICT');
      const n = log.getLastRow();
      if (n > 1) {
        const last = log.getRange(n, 1, 1, 4).getValues()[0];
        ok('Dòng log cuối: ' + (last[0] instanceof Date ? fmt_(last[0], 'dd/MM/yyyy HH:mm:ss') : last[0]) +
           ' | ID ' + last[1] + ' | ' + last[3]);
      }
    }

    const staff = getStaff_();
    const active = staff.filter(s => s.active);
    ok('Nhân viên: ' + staff.length + ', đang "' + CFG.ACTIVE_TEXT + '": ' + active.length);
    staff.filter(s => !s.active).forEach(s =>
      bad('ID ' + s.id + ' (' + s.name + ') trạng thái "' + s.status + '" -> EMPLOYEE_INACTIVE'));

    ok('API_TOKEN dài ' + CFG.API_TOKEN.length + ' ký tự (phải khớp GSHEET_TOKEN trong firmware)');
    ok('API_VERSION ' + API_VERSION + ' (mở URL /exec: version phải giống, nếu không -> chưa Deploy New version)');
  } catch (err) {
    bad(String(err));
  }
  Logger.log('\n' + out.join('\n'));
}

/** Giả lập một lần chấm công trong editor (GHI THẬT 1 dòng). Đổi ID trước khi chạy. */
function testPostOnce() {
  const fake = { postData: { contents: JSON.stringify({
    token: CFG.API_TOKEN, id: '101', method: 'RFID', device: 'EDITOR-TEST',
    event_id: Utilities.getUuid().replace(/-/g, '') }) } };
  Logger.log(doPost(fake).getContent());
}

function testConnection() { Logger.log(JSON.stringify({ ok: true, message: 'Google Apps Script OK' })); }

/* Menu tiện dụng khi mở Google Sheet (chỉ có khi script gắn với sheet). */
function onOpen() {
  try {
    SpreadsheetApp.getUi().createMenu('Chấm công')
      .addItem('Liên kết bảng tính', 'configureSpreadsheet')
      .addItem('Chẩn đoán (diagnose)', 'diagnose')
      .addItem('Tổng hợp lại (rebuildSummary)', 'rebuildSummary')
      .addItem('Thiết lập lại (setup)', 'setup')
      .addToUi();
  } catch (x) {}
}
