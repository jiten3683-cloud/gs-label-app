import 'dart:convert';
import 'dart:io';
import 'package:flutter/foundation.dart';
import 'package:path/path.dart' as p;
import 'package:path_provider/path_provider.dart';
import 'package:sqflite/sqflite.dart';

class DbService {
  late Database _db;

  /// Incremented whenever templates are created, updated, or deleted.
  final templateVersion = ValueNotifier<int>(0);
  // Bumped on every new print record so open lists (Reports) can refresh.
  final printsVersion   = ValueNotifier<int>(0);

  Future<void> init() async {
    final dir = await getApplicationDocumentsDirectory();
    _db = await openDatabase(
      p.join(dir.path, 'gs_label.db'),
      version: 7,
      onCreate: _onCreate,
      onUpgrade: _onUpgrade,
    );
  }

  Future<void> _onCreate(Database db, int v) async {
    await db.execute('''
      CREATE TABLE templates (
        id        INTEGER PRIMARY KEY AUTOINCREMENT,
        name      TEXT NOT NULL,
        width_mm  INTEGER NOT NULL,
        height_mm INTEGER NOT NULL,
        gap_mm    INTEGER NOT NULL DEFAULT 3,
        json      TEXT NOT NULL DEFAULT '[]',
        lines     TEXT NOT NULL DEFAULT '[]',
        updated   INTEGER NOT NULL
      )
    ''');
    await db.execute('''
      CREATE TABLE products (
        id          INTEGER PRIMARY KEY AUTOINCREMENT,
        code        TEXT,
        name        TEXT NOT NULL,
        category    TEXT NOT NULL DEFAULT '',
        purity      TEXT NOT NULL DEFAULT '',
        hsn         TEXT NOT NULL DEFAULT '',
        rate        REAL NOT NULL DEFAULT 0,
        making      REAL NOT NULL DEFAULT 0,
        template_id INTEGER,
        rate_on_tare INTEGER NOT NULL DEFAULT 0
      )
    ''');
    await db.execute('''
      CREATE TABLE prints (
        id           INTEGER PRIMARY KEY AUTOINCREMENT,
        serial       TEXT NOT NULL,
        product      TEXT,
        purity       TEXT,
        hsn          TEXT,
        gross_g      REAL,
        tare_g       REAL,
        net_g        REAL,
        stone_g      REAL DEFAULT 0,
        rate         REAL,
        making       REAL,
        amount       REAL,
        barcode      TEXT DEFAULT '',
        qr_data      TEXT DEFAULT '',
        operator_name TEXT DEFAULT '',
        printer_name TEXT DEFAULT '',
        copies       INTEGER DEFAULT 1,
        ts           INTEGER NOT NULL,
        template     TEXT,
        job_snapshot TEXT DEFAULT ''
      )
    ''');
    await db.execute('CREATE INDEX idx_prints_ts     ON prints(ts)');
    await db.execute('CREATE INDEX idx_prints_serial ON prints(serial)');
    await db.execute('''
      CREATE TABLE settings (
        key   TEXT PRIMARY KEY,
        value TEXT NOT NULL DEFAULT ''
      )
    ''');
    await db.execute('''
      CREATE TABLE print_queue (
        id         INTEGER PRIMARY KEY AUTOINCREMENT,
        job_json   TEXT NOT NULL,
        label_info TEXT NOT NULL DEFAULT '',
        ts         INTEGER NOT NULL
      )
    ''');
  }

  Future<void> _onUpgrade(Database db, int oldV, int newV) async {
    if (oldV < 2) {
      await db.execute('''
        CREATE TABLE IF NOT EXISTS settings (
          key TEXT PRIMARY KEY, value TEXT NOT NULL DEFAULT ''
        )
      ''');
    }
    if (oldV < 3) {
      await db.execute('''
        CREATE TABLE IF NOT EXISTS print_queue (
          id INTEGER PRIMARY KEY AUTOINCREMENT,
          job_json TEXT NOT NULL, label_info TEXT NOT NULL DEFAULT '',
          ts INTEGER NOT NULL
        )
      ''');
      for (final sql in [
        'ALTER TABLE prints ADD COLUMN hsn TEXT',
        'ALTER TABLE prints ADD COLUMN making REAL',
        "ALTER TABLE products ADD COLUMN category TEXT NOT NULL DEFAULT ''",
        "ALTER TABLE products ADD COLUMN hsn TEXT NOT NULL DEFAULT ''",
        'ALTER TABLE products ADD COLUMN making REAL NOT NULL DEFAULT 0',
      ]) { try { await db.execute(sql); } catch (_) {} }
    }
    if (oldV < 4) {
      try { await db.execute("ALTER TABLE templates ADD COLUMN lines TEXT NOT NULL DEFAULT '[]'"); } catch (_) {}
    }
    if (oldV < 5) {
      // Add extended print log columns (safe: ALTER TABLE ADD COLUMN is idempotent via try/catch)
      for (final sql in [
        'ALTER TABLE prints ADD COLUMN stone_g REAL DEFAULT 0',
        "ALTER TABLE prints ADD COLUMN barcode TEXT DEFAULT ''",
        "ALTER TABLE prints ADD COLUMN qr_data TEXT DEFAULT ''",
        "ALTER TABLE prints ADD COLUMN operator_name TEXT DEFAULT ''",
        "ALTER TABLE prints ADD COLUMN printer_name TEXT DEFAULT ''",
        'ALTER TABLE prints ADD COLUMN copies INTEGER DEFAULT 1',
      ]) { try { await db.execute(sql); } catch (_) {} }
      try { await db.execute('CREATE INDEX IF NOT EXISTS idx_prints_serial ON prints(serial)'); } catch (_) {}
    }
    if (oldV < 6) {
      // Store complete resolved job JSON for label preview & reprint from reports
      try { await db.execute("ALTER TABLE prints ADD COLUMN job_snapshot TEXT DEFAULT ''"); } catch (_) {}
    }
    if (oldV < 7) {
      // Jewellery: tare = stone weight, rate charged on the stone (tare)
      try { await db.execute('ALTER TABLE products ADD COLUMN rate_on_tare INTEGER NOT NULL DEFAULT 0'); } catch (_) {}
    }
  }

  // ── Templates ────────────────────────────────────────────────────────────────

  Future<void> seedDefaultTemplates() async {
    if ((await _db.query('templates', limit: 1)).isNotEmpty) return;
    // Try restoring from auto-backup before creating the factory default
    if (await restoreTemplatesFromBackup()) return;
    await saveTemplate(
      name: 'Gold/Silver Tag (50×25)', wMm: 50, hMm: 25, gapMm: 3, json: [],
      lines: ['{product}  {purity}', 'G:{gross}  N:{net}', 'T:{tare}  {date}', 'SN:{serial}'],
    );
    await _seedBuiltin81x12();
  }

  // Seed the 81×12 built-in template if it doesn't exist.
  // Called on every startup so existing installs also receive it.
  Future<void> ensureBuiltinTemplates() => _seedBuiltin81x12();

  static const _kBuiltin81x12Elements = [
    {'t':'qr',     'x':157,'y':15, 'text':'',         'font':'3','xs':1,'ys':1,'rot':0,'bold':false,'data':'{product},{serial},{net},{gross},{code}','btype':'128','bh':60,'bw':120,'ecc':'M','qs':2,'xe':100,'ye':50, 'th':2,'pre':'', 'suf':'','wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'text',   'x':15, 'y':12, 'text':'{product}','font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':584,'ye':28,'th':2,'pre':'', 'suf':'','wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'weight', 'x':18, 'y':27, 'text':'',         'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':584,'ye':52,'th':2,'pre':'G:','suf':' ','wt':1,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'weight', 'x':18, 'y':61, 'text':'',         'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':584,'ye':76,'th':2,'pre':'N:','suf':' ','wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'serial', 'x':256,'y':54, 'text':'',         'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':100,'ye':100,'th':2,'pre':'','suf':'', 'wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'text',   'x':256,'y':17, 'text':'{purity}', 'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':100,'ye':100,'th':2,'pre':'','suf':'', 'wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'text',   'x':254,'y':36, 'text':'{shop}',   'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':100,'ye':100,'th':2,'pre':'','suf':'', 'wt':0,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
    {'t':'weight', 'x':16, 'y':45, 'text':'',         'font':'1','xs':1,'ys':1,'rot':0,'bold':false,'data':'',                                       'btype':'128','bh':60,'bw':120,'ecc':'M','qs':4,'xe':100,'ye':100,'th':2,'pre':'T:','suf':' ','wt':2,'logo_path':'','logo_bmp':'','logo_bmpw':0,'logo_w':80,'logo_h':48},
  ];

  Future<void> _seedBuiltin81x12() async {
    final existing = await _db.query('templates',
        where: 'name=?', whereArgs: ['81*12_11'], limit: 1);
    if (existing.isNotEmpty) return;
    await saveTemplate(
      name: '81*12_11', wMm: 81, hMm: 12, gapMm: 3,
      json: _kBuiltin81x12Elements,
    );
  }

  static List<String> parseLines(Map<String, dynamic> row) {
    try {
      final raw = row['lines'] as String? ?? '[]';
      final list = jsonDecode(raw);
      if (list is List) {
        final r = list.map((e) => e.toString()).toList();
        while (r.length < 4) r.add('');
        return r;
      }
    } catch (_) {}
    return ['', '', '', ''];
  }

  Future<int> saveTemplate({
    int? id, required String name,
    required int wMm, required int hMm, int gapMm = 3,
    required Object json, List<String>? lines,
  }) async {
    final row = <String, dynamic>{
      'name': name, 'width_mm': wMm, 'height_mm': hMm, 'gap_mm': gapMm,
      'json': jsonEncode(json),
      'updated': DateTime.now().millisecondsSinceEpoch,
    };
    if (lines != null) row['lines'] = jsonEncode(lines);
    int savedId;
    if (id == null) {
      savedId = await _db.insert('templates', row);
    } else {
      await _db.update('templates', row, where: 'id=?', whereArgs: [id]);
      savedId = id;
    }
    templateVersion.value++;
    _writeTemplateBackup();   // fire-and-forget
    return savedId;
  }

  // Write all templates to a JSON backup file in app documents directory.
  // Runs silently after every save — does not block or throw.
  void _writeTemplateBackup() {
    Future(() async {
      try {
        final rows = await _db.query('templates', orderBy: 'updated DESC');
        final payload = jsonEncode({
          'format': 'jbc-gs-template',
          'version': 1,
          'backed_up': DateTime.now().toIso8601String(),
          'templates': rows.map((r) {
            dynamic jsonData;
            try { jsonData = jsonDecode(r['json'] as String? ?? '[]'); } catch (_) { jsonData = []; }
            dynamic linesData;
            try { linesData = jsonDecode(r['lines'] as String? ?? '[]'); } catch (_) { linesData = []; }
            return {
              'name':      r['name'],
              'width_mm':  r['width_mm'],
              'height_mm': r['height_mm'],
              'gap_mm':    r['gap_mm'] ?? 3,
              'json':      jsonData,
              'lines':     linesData,
            };
          }).toList(),
        });
        final dir  = await getApplicationDocumentsDirectory();
        final file = File(p.join(dir.path, 'templates_backup.json'));
        await file.writeAsString(payload);
      } catch (_) {}
    });
  }

  // Restore templates from the auto-backup file if the templates table is empty.
  // Called once on startup after seedDefaultTemplates() finds nothing.
  Future<bool> restoreTemplatesFromBackup() async {
    try {
      final dir  = await getApplicationDocumentsDirectory();
      final file = File(p.join(dir.path, 'templates_backup.json'));
      if (!await file.exists()) return false;
      final data = jsonDecode(await file.readAsString()) as Map<String, dynamic>;
      if (data['format'] != 'jbc-gs-template') return false;
      final list = (data['templates'] as List).cast<Map<String, dynamic>>();
      if (list.isEmpty) return false;
      for (final t in list) {
        final linesRaw = t['lines'];
        List<String>? lines;
        if (linesRaw is List) lines = linesRaw.map((e) => e.toString()).toList();
        await saveTemplate(
          name:  t['name']      as String? ?? 'Restored Template',
          wMm:   (t['width_mm']  as num?)?.toInt() ?? 50,
          hMm:   (t['height_mm'] as num?)?.toInt() ?? 25,
          gapMm: (t['gap_mm']    as num?)?.toInt() ?? 3,
          json:  t['json'] ?? [],
          lines: lines,
        );
      }
      return true;
    } catch (_) {
      return false;
    }
  }

  Future<void> saveTemplateLines(int id, List<String> lines) async {
    await _db.update('templates',
        {'lines': jsonEncode(lines), 'updated': DateTime.now().millisecondsSinceEpoch},
        where: 'id=?', whereArgs: [id]);
    templateVersion.value++;
  }

  /// Marks which designer elements (by index) are "Edit before print" lines.
  /// Leaves 'updated' alone so the template list keeps its order.
  Future<void> setEditableLines(int id, Set<int> indexes) async {
    final row = await getTemplate(id);
    if (row == null) return;
    final list = jsonDecode(row['json'] as String? ?? '[]');
    if (list is! List) return;
    var i = 0;
    for (final m in list) {
      if (m is Map) {
        if (indexes.contains(i)) { m['ed'] = true; } else { m.remove('ed'); }
      }
      i++;
    }
    await _db.update('templates', {'json': jsonEncode(list)},
        where: 'id=?', whereArgs: [id]);
    templateVersion.value++;
    _writeTemplateBackup();
  }

  Future<List<Map<String, dynamic>>> listTemplates() =>
      _db.query('templates', orderBy: 'updated DESC');

  Future<Map<String, dynamic>?> getTemplate(int id) async {
    final r = await _db.query('templates', where: 'id=?', whereArgs: [id]);
    return r.isEmpty ? null : r.first;
  }

  Future<void> deleteTemplate(int id) async {
    await _db.delete('templates', where: 'id=?', whereArgs: [id]);
    templateVersion.value++;
  }

  Future<int> duplicateTemplate(int id) async {
    final t = await getTemplate(id);
    if (t == null) throw Exception('Template not found');
    return saveTemplate(
      name: '${t['name']} (copy)', wMm: t['width_mm'] as int,
      hMm: t['height_mm'] as int, gapMm: t['gap_mm'] as int,
      json: jsonDecode(t['json'] as String) as Object,
      lines: parseLines(t),
    );
  }

  // ── Products ─────────────────────────────────────────────────────────────────

  Future<int> saveProduct({
    int? id, required String name, String code = '',
    String category = '', String purity = '', String hsn = '',
    double rate = 0, double making = 0, int? templateId,
    bool rateOnTare = false,
  }) async {
    final row = <String, dynamic>{
      'name': name, 'code': code.isEmpty ? null : code,
      'category': category, 'purity': purity, 'hsn': hsn,
      'rate': rate, 'making': making, 'template_id': templateId,
      'rate_on_tare': rateOnTare ? 1 : 0,
    };
    if (id == null) return _db.insert('products', row);
    await _db.update('products', row, where: 'id=?', whereArgs: [id]);
    return id;
  }

  Future<List<Map<String, dynamic>>> listProducts({String? search}) {
    if (search != null && search.isNotEmpty) {
      return _db.query('products',
          where: 'name LIKE ? OR code LIKE ?',
          whereArgs: ['%$search%', '%$search%'],
          orderBy: 'name ASC');
    }
    return _db.query('products', orderBy: 'name ASC');
  }

  Future<Map<String, dynamic>?> getProduct(int id) async {
    final r = await _db.query('products', where: 'id=?', whereArgs: [id]);
    return r.isEmpty ? null : r.first;
  }

  Future<void> deleteProduct(int id) =>
      _db.delete('products', where: 'id=?', whereArgs: [id]);

  // ── Prints ───────────────────────────────────────────────────────────────────

  Future<int> logPrint(Map<String, dynamic> row) async {
    final id = await _db.insert('prints', row);
    printsVersion.value++;
    return id;
  }

  /// Advanced filtered query.
  /// [search] matches against serial, product, barcode, qr_data (any contains).
  Future<List<Map<String, dynamic>>> queryPrints({
    DateTime? from,
    DateTime? to,
    String?   search,
    String?   productLike,  // kept for backward compat
  }) {
    final where = <String>[];
    final args  = <Object?>[];

    if (from != null) { where.add('ts >= ?'); args.add(from.millisecondsSinceEpoch); }
    if (to   != null) {
      // Include the whole day of 'to'
      final endOfDay = DateTime(to.year, to.month, to.day, 23, 59, 59);
      where.add('ts <= ?');
      args.add(endOfDay.millisecondsSinceEpoch);
    }

    final term = (search?.trim().isNotEmpty == true ? search : productLike)?.trim();
    if (term != null && term.isNotEmpty) {
      where.add('(serial LIKE ? OR product LIKE ? OR barcode LIKE ? OR qr_data LIKE ?)');
      args.addAll(['%$term%', '%$term%', '%$term%', '%$term%']);
    }

    return _db.query('prints',
        where: where.isEmpty ? null : where.join(' AND '),
        whereArgs: args,
        orderBy: 'ts DESC');
  }

  /// Summary totals for a filtered set — returns count, total net, total gross, total amount.
  Future<Map<String, dynamic>> querySummary({DateTime? from, DateTime? to, String? search}) async {
    final where = <String>[];
    final args  = <Object?>[];
    if (from != null) { where.add('ts >= ?'); args.add(from.millisecondsSinceEpoch); }
    if (to   != null) {
      final endOfDay = DateTime(to.year, to.month, to.day, 23, 59, 59);
      where.add('ts <= ?'); args.add(endOfDay.millisecondsSinceEpoch);
    }
    if (search != null && search.trim().isNotEmpty) {
      where.add('(serial LIKE ? OR product LIKE ? OR barcode LIKE ?)');
      args.addAll(['%${search.trim()}%', '%${search.trim()}%', '%${search.trim()}%']);
    }
    final w = where.isEmpty ? '' : 'WHERE ${where.join(' AND ')}';
    final r = await _db.rawQuery(
        'SELECT COUNT(*) as cnt, SUM(net_g) as net, SUM(gross_g) as gross, '
        'SUM(amount) as amt FROM prints $w', args);
    return r.isNotEmpty ? r.first : {'cnt': 0, 'net': 0.0, 'gross': 0.0, 'amt': 0.0};
  }

  // Delete a single print record
  Future<void> deletePrint(int id) => _db.delete('prints', where: 'id=?', whereArgs: [id]);

  // Delete multiple print records by id list
  Future<void> deletePrints(List<int> ids) async {
    if (ids.isEmpty) return;
    final placeholders = ids.map((_) => '?').join(',');
    await _db.delete('prints', where: 'id IN ($placeholders)', whereArgs: ids);
  }

  // Delete all prints in a date range
  Future<void> deletePrintsByRange(DateTime from, DateTime to) async {
    final endOfDay = DateTime(to.year, to.month, to.day, 23, 59, 59);
    await _db.delete('prints',
        where: 'ts >= ? AND ts <= ?',
        whereArgs: [from.millisecondsSinceEpoch, endOfDay.millisecondsSinceEpoch]);
  }

  // Clear all print history
  Future<void> clearAllPrints() => _db.delete('prints');

  // ── Serial number ─────────────────────────────────────────────────────────────

  /// Returns the next serial and atomically increments the persistent counter.
  ///
  /// Uses the `serial_counter` settings key as the source of truth.
  /// On first call (no counter stored), bootstraps from print history or `serial_start`.
  /// Duplicate serials are impossible as long as all prints go through this method.
  Future<String> nextSerial(String prefix, {int padLen = 5, String suffix = ''}) async {
    const counterKey = 'serial_counter';
    final currentStr = await getSetting(counterKey, def: '');
    int current;

    if (currentStr.isEmpty) {
      // Bootstrap: try to derive the current counter from existing print history
      final r = await _db.rawQuery(
          "SELECT serial FROM prints WHERE serial LIKE ? ORDER BY id DESC LIMIT 1",
          ['$prefix%']);
      if (r.isNotEmpty) {
        final s = (r.first['serial'] as String).replaceFirst(prefix, '');
        final noSuf = suffix.isNotEmpty ? s.replaceAll(suffix, '') : s;
        current = int.tryParse(noSuf) ?? 0;
      } else {
        // No history — start from serial_start setting (default 1)
        final startStr = await getSetting('serial_start', def: '1');
        current = (int.tryParse(startStr) ?? 1) - 1;
      }
    } else {
      current = int.tryParse(currentStr) ?? 0;
    }

    final next = current + 1;
    final safeNext = next < 1 ? 1 : (next > 9999999 ? 9999999 : next);
    await setSetting(counterKey, safeNext.toString());
    return '$prefix${safeNext.toString().padLeft(padLen, '0')}$suffix';
  }

  /// Read-only preview of the next serial — does NOT increment the counter.
  /// Use this for UI display only; use [nextSerial] only when actually printing.
  Future<String> peekNextSerial(String prefix, {int padLen = 5, String suffix = ''}) async {
    const counterKey = 'serial_counter';
    final currentStr = await getSetting(counterKey, def: '');
    int current;
    if (currentStr.isEmpty) {
      final r = await _db.rawQuery(
          "SELECT serial FROM prints WHERE serial LIKE ? ORDER BY id DESC LIMIT 1",
          ['$prefix%']);
      if (r.isNotEmpty) {
        final s = (r.first['serial'] as String).replaceFirst(prefix, '');
        final noSuf = suffix.isNotEmpty ? s.replaceAll(suffix, '') : s;
        current = int.tryParse(noSuf) ?? 0;
      } else {
        final startStr = await getSetting('serial_start', def: '1');
        current = (int.tryParse(startStr) ?? 1) - 1;
      }
    } else {
      current = int.tryParse(currentStr) ?? 0;
    }
    final next = current + 1;
    final safeNext = next < 1 ? 1 : (next > 9999999 ? 9999999 : next);
    return '$prefix${safeNext.toString().padLeft(padLen, '0')}$suffix';
  }

  /// Reset the serial counter.  The very next print will use [startFrom].
  Future<void> resetSerialCounter(int startFrom) async {
    if (startFrom < 1) startFrom = 1;
    await setSetting('serial_start',   startFrom.toString());
    await setSetting('serial_counter', (startFrom - 1).toString());
    // The ESP32 keeps its own copy for button/auto prints and normally only
    // moves it forward; this flag makes the next device sync push the reset.
    await setSetting('serial_reset_pending', '1');
  }

  /// Last serial number used (0 if none yet). Read-only.
  Future<int> serialCounter() async =>
      int.tryParse(await getSetting('serial_counter', def: '0')) ?? 0;

  /// Move the counter forward to [n] — used when the ESP32 printed labels on
  /// its own (button/auto print). Never moves it backwards.
  Future<void> raiseSerialCounter(int n) async {
    if (n > await serialCounter()) await setSetting('serial_counter', n.toString());
  }

  /// True if a print record with this serial already exists.
  Future<bool> hasPrintSerial(String serial) async =>
      (await _db.query('prints', columns: ['id'], where: 'serial=?',
          whereArgs: [serial], limit: 1)).isNotEmpty;

  // ── Settings ─────────────────────────────────────────────────────────────────

  Future<String> getSetting(String key, {String def = ''}) async {
    final r = await _db.query('settings', where: 'key=?', whereArgs: [key]);
    return r.isEmpty ? def : (r.first['value'] as String? ?? def);
  }

  Future<void> setSetting(String key, String value) => _db.insert(
      'settings', {'key': key, 'value': value},
      conflictAlgorithm: ConflictAlgorithm.replace);

  Future<Map<String, String>> getAllSettings() async {
    final rows = await _db.query('settings');
    return {for (final r in rows) r['key'] as String: r['value'] as String? ?? ''};
  }

  // ── Offline queue ─────────────────────────────────────────────────────────────

  Future<int> enqueuePrint(Map<String, dynamic> job, {String labelInfo = ''}) =>
      _db.insert('print_queue', {
        'job_json': jsonEncode(job), 'label_info': labelInfo,
        'ts': DateTime.now().millisecondsSinceEpoch,
      });

  Future<List<Map<String, dynamic>>> getPendingQueue() =>
      _db.query('print_queue', orderBy: 'ts ASC');

  Future<void> dequeueprint(int id) =>
      _db.delete('print_queue', where: 'id=?', whereArgs: [id]);

  Future<int> queueCount() async {
    final r = await _db.rawQuery('SELECT COUNT(*) as c FROM print_queue');
    return (r.first['c'] as int?) ?? 0;
  }
}
