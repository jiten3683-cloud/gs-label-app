/*
 * ============================================================================
 *  Gold & Silver Label Printer Bridge — ESP32 Firmware
 * ============================================================================
 *
 *  Hardware (matches original JBCTAG wiring — no rewiring needed):
 *    - Scale  RS232 TX → MAX3232 → ESP32 GPIO16 (UART1 RX)
 *    - TSC TTP-244 Pro RS232 RX ← MAX3232 ← ESP32 GPIO1  (UART0 TX = Serial)
 *    - Flutter App ↔ ESP32 BLE GATT
 *    - Print button → GPIO13 (active LOW, internal pull-up)
 *    - Status LED   → GPIO2
 *
 *  Printer uses Serial (UART0 / GPIO1 TX) at 9600 baud — identical to the
 *  original JBCTAG firmware.  Debug messages also arrive at the printer but
 *  TSPL ignores unrecognised strings, so this is harmless.
 *
 *  BLE replaces Classic-BT SPP.  The Flutter app (flutter_blue_plus) uses
 *  BLE GATT; Classic-BT SPP is gone.
 *
 *  KEY FIX:  flutter_blue_plus splits JSON > 244 bytes across multiple BLE
 *            writes.  Fix: accumulate chunks in bleBuffer until JSON braces
 *            balance, then parse once.
 * ============================================================================
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Preferences.h>    // NVS persistent storage for offline template
#include <qrcode.h>         // esp_qrcode: draws QRs holding Tab/Enter as bitmaps
#include <vector>
#include <algorithm>

// ── Pin map ──────────────────────────────────────────────────────────────────
#define SCALE_RX_PIN   16    // UART1 RX  ← scale (via MAX3232) — GPIO16
// Printer TX = GPIO1 (UART0 / Serial) — same as original hardware

// Same pins for TSC and LMP printers (the LMP board is wired like the TSC one):
#define PRINT_BTN_PIN  13    // Active-LOW print button (INPUT_PULLUP)
#define LED_PIN        12    // BT status LED — HIGH=on, LOW=off (original JBCTAG BT_LED pin)
#define PRINT_LED_PIN  14    // Print activity LED (original JBCTAG Pirtn_LED pin)

#define SCALE_BAUD    9600
#define PRINTER_BAUD  9600   // default; the app can change it (cmd "pbaud", NVS "pbaud")

// ── BLE UUIDs (must match Flutter app) ───────────────────────────────────────
#define SERVICE_UUID      "6f0a0001-7b9a-4e9f-9b46-1d7b3a2c0001"
#define CHAR_WEIGHT_UUID  "6f0a0002-7b9a-4e9f-9b46-1d7b3a2c0001"
#define CHAR_COMMAND_UUID "6f0a0003-7b9a-4e9f-9b46-1d7b3a2c0001"
#define CHAR_STATUS_UUID  "6f0a0004-7b9a-4e9f-9b46-1d7b3a2c0001"

// ── Globals ───────────────────────────────────────────────────────────────────
HardwareSerial ScaleSerial(1);   // UART1, GPIO16 RX
Preferences    prefs;            // NVS namespace "gslbl"

BLEServer*         pServer      = nullptr;
BLECharacteristic* pCharWeight  = nullptr;
BLECharacteristic* pCharCommand = nullptr;
BLECharacteristic* pCharStatus  = nullptr;
bool     deviceConnected    = false;
bool     doStartAdv         = false;   // deferred re-advertise after disconnect
uint32_t disconnectMs       = 0;

// BLE chunk reassembly buffer
String bleBuffer = "";

// Deferred command: set by BLE onWrite(), consumed by loop()
// This keeps the BLE task unblocked while Serial sends TSPL at 9600 baud.
volatile bool cmdReady  = false;
String        cmdBuffer = "";

// Printer language: false = TSPL label printer (TSC/Gainscha), true = LMP
// thermal printer (ESC/POS text, as in JEW_LMP2_PRINT). Set by the app's
// "Printer Type" setting (job label 'pt' and "sync" 'pt'), kept in NVS "ptype"
// so boot/test/feed and old stored jobs use the right language.
bool lmpMode = false;

// Printer UART speed. 9600 is the factory default of TSC/Gainscha printers;
// the app's "Printer Baud Rate" changes printer and bridge together (cmd
// "pbaud"), because at 9600 a 300 dpi logo + QR bitmap takes ~5 s to send.
uint32_t printerBaud = PRINTER_BAUD;

// Logos kept in the printer (job flag 'lc'): each logo is DOWNLOADed once as
// a 1-bit BMP to printer flash ("GSL<slot>.BMP") and every label only sends a
// short PUTBMP. Slot = order of the logo in the job. NVS "lgh<slot>" = hash
// of the picture stored there; it is sent again when the picture changes and
// once after every bridge power-on (printer swapped / flash erased).
#define LOGO_SLOTS 4
uint32_t logoHash[LOGO_SLOTS]     = {0};
// The app's key for the logo in each slot ('lk': hash of its bitmap + dpi +
// direction). Reported to the app (sync / "lk" status) for slots stored this
// boot; the app then leaves the bitmap out of the job (much less to send
// over BLE) and the logo is printed from the printer. NVS "lgk<slot>".
uint32_t logoKey[LOGO_SLOTS]      = {0};
bool     logoSentBoot[LOGO_SLOTS] = {false};

// Last complete print-job JSON — used by button to reprint
String lastPrintJson = "";

// Serial number: the last number used. App prints set it (from the job's "sn"),
// button and auto prints advance it, so all three share one running sequence.
uint32_t snLast     = 0;        // NVS "snN"

// Wall clock from the app (local-time epoch seconds, set by "sync" on every
// connect), carried forward with millis(). 0 until the app has connected since
// power-on — the ESP32 has no RTC. Print jobs don't set it: a reprint from
// Reports or the offline queue carries an old time.
uint32_t clockEpoch = 0;
uint32_t clockAtMs  = 0;

// Auto print (Settings → Auto Print in the app)
bool     autoOn       = false;  // NVS "auto"
float    autoMin      = 0.05f;  // NVS "autoMin" — minimum net, raw scale unit
bool     autoArmed    = false;  // pan must drop below autoMin/2 between items
uint32_t autoStableMs = 0;

// What a live print actually put on the label — reported to the app so the
// record matches the printed label exactly.
struct LiveValues {
  String   serial;
  uint32_t serialNo = 0;
  float    gross = 0, tare = 0, net = 0, stone = 0, metal = 0;
  float    amount = 0, making = 0;
  uint8_t  dec = 3;
  String   unit, date, time;
};

// Button/auto print records waiting for the app to reconnect (RAM only)
#define REC_PENDING_MAX 30
String  recPending[REC_PENDING_MAX];
uint8_t recPendN = 0;

// Scale state
// `value` is the number EXACTLY as the scale sent it — never unit-converted.
// `unit` is the unit token read off the same line ("g", "kg", "ct", …); empty if
// the scale sends none. `decimals` is how many digits followed the decimal point
// in the raw string, so the reprint reproduces the scale's own precision.
struct WeightReading {
  float    value    = 0;
  char     unit[6]  = "";
  uint8_t  decimals = 3;
  bool     stable   = false;
  uint32_t tsMs     = 0;
};
WeightReading latest;
float    tareGrams   = 0.0f;   // tare snapshot, in the same raw unit as latest.value
char     scaleBuf[64];
uint8_t  scaleIdx    = 0;
bool     scaleInPkt  = false;   // true while inside a *…# packet
float    prevValue   = -9999.0f;
uint32_t stableMs    = 0;       // millis() when weight last changed

unsigned long lastWeightPushMs = 0;
const unsigned long WEIGHT_PUSH_MS = 200;   // 5 Hz

// Button debounce
unsigned long btnPressMs   = 0;
bool          btnArmed     = true;
bool          btnLongFired = false;


// ── Forward declarations ──────────────────────────────────────────────────────
void notifyStatus(const String& code, const String& msg);
void handleCommand(const String& payload);
void executePrintJob(JsonDocument& doc);
void _sendOrientationTest(uint8_t dir);

// ============================================================================
//  TSPL helpers  →  Serial (UART0 GPIO1 TX) = same port as original firmware
// ============================================================================
inline void tspl(const char* s) { Serial.print(s); }

// Label size the gap sensor was last calibrated for. Persisted in NVS ("calW"/"calH")
// and restored in setup() — if this lived only in RAM, the first print after every
// power-on would re-run GAPDETECT and feed out several blank labels.
static uint16_t lastLabelW = 0, lastLabelH = 0;

void tsplBegin(uint16_t w, uint16_t h, uint8_t gap = 3,
               uint8_t density = 8, uint8_t speed = 2, uint8_t dir = 0) {
  // When label size changes, send SIZE+GAP as DIRECT commands first, then GAPDETECT.
  // GAPDETECT feeds one label so the printer re-learns the gap boundary — this prevents
  // content from landing in the inter-label gap after a media change.
  if (w != lastLabelW || h != lastLabelH) {
    Serial.printf("SIZE %d mm,%d mm\r\n", w, h);
    Serial.printf("GAP %d mm,0\r\n", gap);
    Serial.flush();
    delay(200);
    Serial.print("GAPDETECT\r\n");
    Serial.flush();
    // Small labels need more time: 20×10mm at speed-2 (50mm/s) may advance 150–200mm
    // of media to detect 5–6 gaps; allow 6 s to be safe.
    delay(h <= 15 ? 6000 : 4000);
    lastLabelW = w;
    lastLabelH = h;
    prefs.putUShort("calW", w);
    prefs.putUShort("calH", h);
  }
  Serial.printf("SIZE %d mm,%d mm\r\n", w, h);
  Serial.printf("GAP %d mm,0\r\n", gap);
  Serial.printf("DENSITY %d\r\n", density);
  Serial.printf("SPEED %d\r\n", speed);
  Serial.print("SET TEAR ON\r\n");
  // dir=0: origin top-left (matches designer canvas). dir=1: rotated 180° for flipped printers.
  Serial.printf("DIRECTION %d\r\n", dir);
  Serial.print("CLS\r\n");
}

void tsplText(int x, int y, const String& font, int rot,
              int xm, int ym, const String& text) {
  Serial.printf("TEXT %d,%d,\"%s\",%d,%d,%d,\"%s\"\r\n",
                x, y, font.c_str(), rot, xm, ym, text.c_str());
}



// esp_qrcode_generate() hands the finished symbol to a callback with no user
// pointer, so the drawing parameters travel in these.
static int qbX, qbY, qbCell, qbRot;

static void qrBitmapDraw(esp_qrcode_handle_t qr) {
  const int n = esp_qrcode_get_size(qr);
  const int dots = n * qbCell;
  const int bw = (dots + 7) / 8;
  // Rotation turns the symbol about its anchor the way QRCODE does, so the
  // anchor moves to the corner that ends up top-left.
  int x = qbX, y = qbY;
  if (qbRot == 90 || qbRot == 180) x -= dots;
  if (qbRot == 180 || qbRot == 270) y -= dots;
  x = max(0, x); y = max(0, y);
  Serial.printf("BITMAP %d,%d,%d,%d,0,", x, y, bw, dots);
  for (int py = 0; py < dots; py++) {
    for (int b = 0; b < bw; b++) {
      uint8_t v = 0;
      for (int bit = 0; bit < 8; bit++) {
        int px = b * 8 + bit;
        if (px >= dots) break;
        int mx = px / qbCell, my = py / qbCell, sx = mx, sy = my;
        if      (qbRot == 90)  { sx = my;         sy = n - 1 - mx; }
        else if (qbRot == 180) { sx = n - 1 - mx; sy = n - 1 - my; }
        else if (qbRot == 270) { sx = n - 1 - my; sy = mx; }
        if (esp_qrcode_get_module(qr, sx, sy)) v |= 0x80 >> bit;
      }
      // The TSC reads BITMAP bytes MSB first with bit 0 = black (checked
      // against printed labels 2026-09-30); rotation is already in the matrix.
      Serial.write((uint8_t)~v);
    }
  }
  Serial.print("\r\n");
}

// Draws the QR for [d] and prints it as a BITMAP, [cell] dots per module.
void qrBitmap(int x, int y, const String& ecc, int cell, int rot, const String& d) {
  qbX = x; qbY = y; qbCell = constrain(cell, 1, 10); qbRot = rot;
  esp_qrcode_config_t cfg = ESP_QRCODE_CONFIG_DEFAULT();
  cfg.display_func = qrBitmapDraw;
  cfg.max_qrcode_version = 20;
  cfg.qrcode_ecc_level = ecc == "L" ? ESP_QRCODE_ECC_LOW  : ecc == "Q" ? ESP_QRCODE_ECC_QUART
                       : ecc == "H" ? ESP_QRCODE_ECC_HIGH : ESP_QRCODE_ECC_MED;
  esp_qrcode_generate(&cfg, d.c_str());
}

void tsplQR(int x, int y, const String& ecc, int cell,
            const String& mode, int rot, const String& data) {
  // Line breaks ({nl}) and tabs ({tab}) let a keyboard-mode scanner press
  // Enter / Tab between fields. The TSC printer strips TAB from QRCODE text
  // in every mode (manual "B" segments included) and turns the \[R]/\[L]
  // escapes into CR+LF plus a repeated character, so such a QR is drawn here
  // and sent as a BITMAP instead. Every line break becomes ONE CR: scanners
  // press Enter for CR and again for LF, so CR+LF left a blank row in Excel.
  String d = data;
  d.replace("\r\n", "\r");
  d.replace("\n", "\r");
  for (unsigned i = 0; i < d.length(); i++) {
    if ((uint8_t)d[i] < 0x20) { qrBitmap(x, y, ecc, cell, rot, d); return; }
  }
  Serial.printf("QRCODE %d,%d,%s,%d,%s,%d,\"%s\"\r\n",
                x, y, ecc.c_str(), cell, mode.c_str(), rot, d.c_str());
}

void tsplBarcode(int x, int y, const String& type, int h, int hr, int rot,
                 int narrow, int wide, const String& data) {
  Serial.printf("BARCODE %d,%d,\"%s\",%d,%d,%d,%d,%d,\"%s\"\r\n",
                x, y, type.c_str(), h, hr, rot, narrow, wide, data.c_str());
}

void tsplBox(int x, int y, int xe, int ye, int thick) {
  Serial.printf("BOX %d,%d,%d,%d,%d\r\n", x, y, xe, ye, thick);
}

void tsplLogo(int x, int y, const String& name) {
  Serial.printf("PUTBMP %d,%d,\"%s\"\r\n", x, y, name.c_str());
}

static uint32_t fnv1a(const uint8_t* d, size_t n, uint32_t h = 2166136261u) {
  for (size_t i = 0; i < n; i++) { h ^= d[i]; h *= 16777619u; }
  return h;
}

static void le16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void le32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

// Sends a finished BITMAP picture: [buf] = rows top to bottom, [bw] bytes per
// row, exactly the bytes the BITMAP command takes (MSB first, bit 0 = black).
// With [slot] >= 0 the picture is kept in the printer and printed by PUTBMP.
void notifyLogoKeys();

void sendLogoBitmap(int x, int y, int bw, int bh, const uint8_t* buf, int slot,
                    uint32_t key) {
  if (slot < 0 || slot >= LOGO_SLOTS) {
    Serial.printf("BITMAP %d,%d,%d,%d,0,", x, y, bw, bh);
    Serial.write(buf, (size_t)bw * bh);
    Serial.print("\r\n");
    return;
  }
  uint8_t dim[4]; le16(dim, bw); le16(dim + 2, bh);
  const uint32_t h = fnv1a(buf, (size_t)bw * bh, fnv1a(dim, 4)) | 1;   // never 0
  char name[16];
  snprintf(name, sizeof(name), "GSL%d.BMP", slot);
  if (!logoSentBoot[slot] || logoHash[slot] != h) {
    // 1-bit BMP, palette 0 = black / 1 = white, so the bits are the same as
    // BITMAP's. Rows bottom-up, each padded to 4 bytes with white.
    const int rowB = ((bw * 8 + 31) / 32) * 4;
    const uint32_t size = 62 + (uint32_t)rowB * bh;
    uint8_t hd[62] = {0};
    hd[0] = 'B'; hd[1] = 'M'; le32(hd + 2, size); le32(hd + 10, 62);
    le32(hd + 14, 40); le32(hd + 18, bw * 8); le32(hd + 22, bh);
    le16(hd + 26, 1); le16(hd + 28, 1); le32(hd + 34, (uint32_t)rowB * bh);
    le32(hd + 38, 2835); le32(hd + 42, 2835); le32(hd + 46, 2); le32(hd + 50, 2);
    // palette[0] = black (already 0), palette[1] = white
    hd[58] = 0xFF; hd[59] = 0xFF; hd[60] = 0xFF;
    Serial.printf("KILL F,\"%s\"\r\n", name);
    Serial.printf("DOWNLOAD F,\"%s\",%lu,", name, (unsigned long)size);
    Serial.write(hd, 62);
    for (int r = bh - 1; r >= 0; r--) {
      Serial.write(buf + (size_t)r * bw, bw);
      for (int pad = bw; pad < rowB; pad++) Serial.write((uint8_t)0xFF);
    }
    Serial.print("\r\n");
    Serial.flush();
    delay(150);                       // let the printer finish writing flash
    logoHash[slot] = h;
    logoSentBoot[slot] = true;
    char nk[8]; snprintf(nk, sizeof(nk), "lgh%d", slot);
    prefs.putULong(nk, h);
    logoKey[slot] = key;
    snprintf(nk, sizeof(nk), "lgk%d", slot);
    prefs.putULong(nk, key);
    notifyLogoKeys();
  } else if (key && logoKey[slot] != key) {
    // Same picture, new app key (e.g. app reinstalled): just remember it.
    logoKey[slot] = key;
    char nk[8]; snprintf(nk, sizeof(nk), "lgk%d", slot);
    prefs.putULong(nk, key);
    notifyLogoKeys();
  }
  Serial.printf("PUTBMP %d,%d,\"%s\"\r\n", x, y, name);
}

// Tells the app which logos are in the printer now (slots stored this boot).
void notifyLogoKeys() {
  if (!deviceConnected || !pCharStatus) return;
  StaticJsonDocument<160> r;
  r["status"] = "lk";
  JsonArray a = r.createNestedArray("k");
  for (int i = 0; i < LOGO_SLOTS; i++) a.add(logoSentBoot[i] ? logoKey[i] : 0);
  char out[160];
  size_t n = serializeJson(r, out, sizeof(out));
  pCharStatus->setValue((uint8_t*)out, n);
  pCharStatus->notify();
}

// TSPL "SET COM1" speed code: 96 = 9600, 19 = 19200 … 115 = 115200.
static const char* baudCode(uint32_t b) {
  switch (b) {
    case 19200:  return "19";
    case 38400:  return "38";
    case 57600:  return "57";
    case 115200: return "115";
    default:     return "96";
  }
}

void tsplPrint(uint16_t copies = 1) {
  Serial.printf("PRINT 1,%d\r\n", copies);
}

// ============================================================================
//  BLE status notification
// ============================================================================
void notifyStatus(const String& code, const String& msg) {
  if (!deviceConnected || !pCharStatus) return;
  StaticJsonDocument<160> doc;
  doc["status"] = code;
  doc["msg"]    = msg;
  char out[160];
  size_t n = serializeJson(doc, out, sizeof(out));
  pCharStatus->setValue((uint8_t*)out, n);
  pCharStatus->notify();
}

// Font character heights in dots at 203 DPI — mirrors app kFontDotH
static const uint8_t kFontH[9] = {0, 12, 20, 24, 32, 48, 19, 27, 21};
static const uint8_t kFontW[9] = {0,  8, 12, 16, 24, 32, 14, 21, 14};

// Reverse all 8 bits in a byte — used for 180° logo rotation
static inline uint8_t reverseByte(uint8_t b) {
  b = (b & 0xF0) >> 4 | (b & 0x0F) << 4;
  b = (b & 0xCC) >> 2 | (b & 0x33) << 2;
  b = (b & 0xAA) >> 1 | (b & 0x55) << 1;
  return b;
}

// ============================================================================
//  LMP thermal printer (ESC/POS) — ported from JEW_LMP2_PRINT_new_2_2inch.ino
//  Text uses the printer's own font (12x24, ESC ! double height / width),
//  placed at each element's x/y; see executeLmpJob.
// ============================================================================

static inline void lmpByte(uint8_t b) { Serial.write(b); }
static void lmpFont(uint8_t m)  { lmpByte(0x1B); lmpByte(0x21); lmpByte(m); }  // ESC ! m
static void lmpAlign(uint8_t a) { lmpByte(0x1B); lmpByte(0x61); lmpByte(a); }  // ESC a n
// LMP label command: feeds to the start of the next label (as in JEW_LMP2_PRINT).
static const uint8_t LMP_FEED = 0x0E;
static void lmpEnd() { lmpFont(0); lmpAlign(0); lmpByte(LMP_FEED); Serial.flush(); }

static void lmpBarcode(const String& d, int h) {
  if (d.isEmpty()) return;
  lmpByte(0x1D); lmpByte(0x68); lmpByte((uint8_t)constrain(h, 24, 200));  // GS h  height
  lmpByte(0x1D); lmpByte(0x77); lmpByte(2);                               // GS w  module 2
  lmpByte(0x1D); lmpByte(0x48); lmpByte(2);                               // GS H  HRI below
  String b = "{B" + d.substring(0, 60);
  lmpByte(0x1D); lmpByte(0x6B); lmpByte(73); lmpByte((uint8_t)b.length()); // GS k CODE128
  Serial.print(b);
}

static void lmpQR(String d, int cell, const String& ecc) {
  if (d.isEmpty()) return;
  d.replace("\r\n", "\r"); d.replace("\n", "\r");
  const uint8_t e = ecc == "L" ? 48 : ecc == "Q" ? 50 : ecc == "H" ? 51 : 49;
  const uint8_t f165[] = {0x1D,0x28,0x6B,4,0,0x31,0x41,0x32,0};                  // model 2
  const uint8_t f167[] = {0x1D,0x28,0x6B,3,0,0x31,0x43,(uint8_t)constrain(cell,1,16)};
  const uint8_t f169[] = {0x1D,0x28,0x6B,3,0,0x31,0x45,e};
  Serial.write(f165, sizeof(f165)); Serial.write(f167, sizeof(f167)); Serial.write(f169, sizeof(f169));
  const uint16_t n = d.length() + 3;
  const uint8_t f180[] = {0x1D,0x28,0x6B,(uint8_t)(n & 0xFF),(uint8_t)(n >> 8),0x31,0x50,0x30};
  Serial.write(f180, sizeof(f180)); Serial.print(d);                              // store
  const uint8_t f181[] = {0x1D,0x28,0x6B,3,0,0x31,0x51,0x30};
  Serial.write(f181, sizeof(f181));                                               // print
}

struct LmpItem { int y, x, w, h; uint8_t mode; uint8_t kind; String s; int size; String ecc; };

// Printable width of the LMP head: 2 inch = 384 dots at 203 dpi.
static const int LMP_HEAD_DOTS = 384;

// QR side in modules for byte data at ECC M (version 1-10), for paper tracking.
static int lmpQrModules(int len) {
  static const int cap[] = {14, 26, 42, 62, 84, 106, 122, 152, 180, 213};
  for (int v = 0; v < 10; v++) if (len <= cap[v]) return 17 + 4 * (v + 1);
  return 17 + 4 * 15;
}

// Feed paper by n dots (ESC J, max 255 per command).
static void lmpFeedDots(int n) {
  while (n > 0) { int k = min(n, 255); lmpByte(0x1B); lmpByte(0x4A); lmpByte((uint8_t)k); n -= k; }
}

// The label is laid out by position: the paper is fed down to each row's y
// (ESC J), every item is placed at its x (ESC $), each text row advances by
// exactly its height (ESC 3), and the label ends with 0x0E, the LMP's
// feed-to-next-label command, so the up/down position of every element is
// kept and items below the label height are dropped. Rotated 180 (dir 1) mirrors y and prints in upside-down mode.
void executeLmpJob(JsonDocument& doc) {
  JsonObject label = doc["label"];
  const int wDots  = (int)(label["w"] | 50) * 8;
  const int hDots  = (int)(label["h"] | 25) * 8;
  const uint8_t dir = label["dir"] | 0;
  const int lineW  = min(wDots, LMP_HEAD_DOTS);
  uint16_t copies  = doc["copies"] | 1;
  if (copies < 1) copies = 1;

  std::vector<LmpItem> items;
  for (JsonObject e : doc["elements"].as<JsonArray>()) {
    String type = e["type"] | "";
    if (type == "logo" && (e["qr"] | 0)) type = "qr";   // QR the app sent as a bitmap
    LmpItem it; it.x = e["x"] | 0; it.y = e["y"] | 0; it.w = 0; it.h = 24;
    it.mode = 0; it.size = 4;
    if (it.x < 0 || it.y < 0 || it.x >= wDots || it.y >= hDots) continue;
    if (type == "text") {
      int f = String(e["font"] | "3").toInt(); if (f < 1 || f > 8) f = 3;
      const int ys = e["ys"] | 1, xs = e["xs"] | 1;
      const int ch = kFontH[f] * ys, cw = kFontW[f] * xs;
      if (ch >= 40) it.mode |= 0x10;     // double height (font A 12x24 -> 12x48)
      if (cw >= 22) it.mode |= 0x20;     // double width
      it.kind = 0; it.s = e["text"] | "";
      it.h = (it.mode & 0x10) ? 48 : 24;
      // Fit the line on the head: the printer would wrap it otherwise.
      const int cwd = (it.mode & 0x20) ? 24 : 12;
      const int fit = max(0, (lineW - it.x) / cwd);
      if ((int)it.s.length() > fit) it.s = it.s.substring(0, fit);
      it.w = it.s.length() * cwd;
    } else if (type == "bar") {
      it.kind = 1; it.s = e["data"] | "";
      it.h = constrain((int)(e["height"] | 60), 24, 200) + 30;   // bars + text below
      it.w = (11 * ((int)it.s.length() + 2) + 13) * 2;
    } else if (type == "qr") {
      it.kind = 2; it.s = e["data"] | ""; it.ecc = String(e["ecc"] | "M");
      it.size = constrain((int)(e["size"] | 4), 1, 16);
      it.h = it.w = lmpQrModules(it.s.length()) * it.size;
    } else continue;                      // logo / box: not printable on the LMP
    if (dir == 1) it.y = max(0, hDots - it.y - it.h);   // 180: bottom row prints first
    items.push_back(it);
  }
  std::stable_sort(items.begin(), items.end(), [](const LmpItem& a, const LmpItem& b) {
    return a.y != b.y ? a.y < b.y : a.x < b.x;
  });

  auto setX = [](int x) { lmpByte(0x1B); lmpByte(0x24); lmpByte(x & 0xFF); lmpByte(x >> 8); };

  for (uint16_t c = 0; c < copies; c++) {
    lmpAlign(0);
    lmpByte(0x1B); lmpByte(0x7B); lmpByte(dir == 1 ? 1 : 0);   // ESC { upside-down
    int cur = 0;                                               // dots fed so far
    size_t i = 0;
    while (i < items.size()) {
      const LmpItem& first = items[i];
      if (first.y > cur) { lmpFeedDots(first.y - cur); cur = first.y; }
      if (first.kind == 1) {
        lmpFont(0); setX(first.x); lmpBarcode(first.s, first.h - 30);
        cur += first.h; i++; continue;
      }
      if (first.kind == 2) {
        lmpFont(0); setX(first.x); lmpQR(first.s, first.size, first.ecc);
        cur += first.h; i++; continue;
      }
      // Text row: every text item starting within half this row's height.
      size_t j = i; int rowH = 0;
      while (j < items.size() && items[j].kind == 0 &&
             items[j].y < first.y + max(8, first.h / 2)) { rowH = max(rowH, items[j].h); j++; }
      lmpByte(0x1B); lmpByte(0x33); lmpByte((uint8_t)rowH);   // ESC 3: line = row height
      for (size_t k = i; k < j; k++) {
        lmpFont(items[k].mode);
        setX(items[k].x);
        Serial.print(items[k].s);
      }
      lmpByte(0x0A);
      cur += rowH;
      i = j;
    }
    lmpByte(0x1B); lmpByte(0x7B); lmpByte(0);   // upside-down off
    lmpByte(0x1B); lmpByte(0x32);               // ESC 2: default line spacing
    lmpFont(0); lmpAlign(0);
    // 0x0E: the LMP feeds to the start of the next label (gap sensor),
    // exactly as JEW_LMP2_PRINT ends every slip.
    lmpByte(LMP_FEED);
    Serial.flush();
  }
  notifyStatus("ok", "printed");
}

void lmpTestPrint(const char* l2) {
  lmpAlign(1);
  lmpFont(0x30); Serial.print("GS-LABEL TEST\r\n");
  lmpFont(0);    Serial.print(l2); Serial.print("\r\n");
  lmpEnd();
}

void setPrinterType(const char* pt) {
  bool m = !strcmp(pt, "lmp");
  if (m != lmpMode) { lmpMode = m; prefs.putBool("ptype", lmpMode); }
}

// ============================================================================
//  Print job executor
// ============================================================================
void executePrintJob(JsonDocument& doc) {
  JsonObject label  = doc["label"];
  // Jobs without 'pt' (old app, old stored job) follow the saved printer type.
  if (!strcmp(label["pt"] | (lmpMode ? "lmp" : "tspl"), "lmp")) { executeLmpJob(doc); return; }
  uint16_t w        = label["w"]        | 50;
  uint16_t h        = label["h"]        | 25;
  uint8_t  gap      = label["gap"]      | 3;
  uint8_t  darkness = label["darkness"] | 8;
  uint8_t  dir      = label["dir"]      | 0;
  uint16_t copies   = doc["copies"]     | 1;

  // Labels are designed in 203 dpi dots (8 per mm). A 300 dpi printer
  // (11.81 dots/mm, e.g. Gainscha 300 dpi) gets every coordinate, size and
  // bitmap scaled by k, so the tag prints at the same physical size.
  const uint16_t dpi = label["dpi"] | 203;
  const float k = dpi >= 280 ? 11.811f / 8.0f : 1.0f;
  auto S = [&](int v) { return (int)lroundf(v * k); };
  const int wDots = S((int)w * 8);
  const int hDots = S((int)h * 8);

  // Always emit DIRECTION 0.  When dir=1 (reverse), every element's anchor is
  // mirrored to (wDots-x, hDots-y) and its rotation is flipped +180°.
  // This keeps the visual layout identical while the label feeds in reverse,
  // and avoids the coordinate-origin shift that DIRECTION 1 would introduce.
  tsplBegin(w, h, gap, darkness, 2, 0);

  // 'lc': keep logos in the printer (app setting "Keep logo in printer").
  const bool useLogoCache = (doc["lc"] | 0) != 0;
  int logoSlot = 0;

  for (JsonObject e : doc["elements"].as<JsonArray>()) {
    String type = e["type"] | "";
    // App >= 2026-09-30 sends a QR holding Tab/Enter as a ready bitmap
    // ('logo' + 'qr': 1). Without its picture (live print, or stripped for
    // NVS) it is drawn here from 'data'.
    // At 300 dpi it is always redrawn, with bigger modules, rather than scaled.
    if (type == "logo" && (e["qr"] | 0) && (!e["bmp"].is<const char*>() || k != 1.0f)) type = "qr";
    int x = S(e["x"] | 0);
    int y = S(e["y"] | 0);

    // Skip elements whose anchor is outside the label area
    if (x < 0 || y < 0 || x >= wDots || y >= hDots) continue;

    if (type == "text") {
      String txt  = e["text"] | "";
      txt.replace("\"", "'");
      String font = e["font"] | "3";
      int rot  = e["rot"] | 0;
      int ys   = e["ys"]  | 1;
      int xs   = e["xs"]  | 1;
      int fIdx = font.toInt(); if (fIdx < 1 || fIdx > 8) fIdx = 3;
      if (k != 1.0f) {
        // Built-in fonts are fixed dot sizes, so 300 dpi gets the font and
        // multipliers closest to the scaled size, never more than 8 % taller
        // or 10 % wider: a template that fits at 203 dpi always fits here.
        // Prefers a bigger font to a multiplied small one (blocky).
        // 16x24 -> 24x32, 12x20 -> 16x24, 24x32 -> 32x48, 8x12 -> 8x12.
        const float th = kFontH[fIdx] * ys * k, tw = kFontW[fIdx] * xs * k;
        int bestF = 1, bestY = 1, bestX = 1; float bestErr = 1e9f;
        for (int f = 1; f <= 8; f++) {
          for (int my = 1; my <= 10; my++) {
            if (kFontH[f] * my > th * 1.08f) continue;
            int mx = constrain((int)lroundf(tw / kFontW[f]), 1, 10);
            while (mx > 1 && kFontW[f] * mx > tw * 1.10f) mx--;
            if (kFontW[f] * mx > tw * 1.10f) continue;
            float err = fabsf(kFontH[f] * my - th) / th + fabsf(kFontW[f] * mx - tw) / tw
                      + 0.08f * ((my - 1) + (mx - 1));
            if (err < bestErr) { bestErr = err; bestF = f; bestY = my; bestX = mx; }
          }
        }
        fIdx = bestF; ys = bestY; xs = bestX;
        font = String(fIdx);
      }
      int textH = (int)kFontH[fIdx] * ys;
      if (dir == 1) {
        // 300 dpi: keep a bottom line inside the tag (the app clamps only in
        // 203 dpi dots). 203 dpi stays exactly as before.
        if (k != 1.0f && y + textH > hDots) y = max(0, hDots - textH);
        x = wDots - x; y = hDots - y; rot = (rot + 180) % 360;
      } else {
        // Clamp y so text height stays inside label (canvas clips visually; printer does not)
        if (y + textH > hDots) y = hDots - textH;
        if (y < 0) continue;
      }
      tsplText(x, y, font, rot, xs, ys, txt);

    } else if (type == "qr") {
      String d  = e["data"] | ""; d.replace("\"", "'");
      int rot   = e["rot"]  | 0;
      int cells = max(1, S(e["size"] | 4));
      int qrDots = cells * 25;   // ≈ 25 modules per side for a typical small QR
      if (dir == 1) {
        x = wDots - x; y = hDots - y; rot = (rot + 180) % 360;
      } else {
        if (x + qrDots > wDots) x = max(0, wDots - qrDots);
        if (y + qrDots > hDots) y = max(0, hDots - qrDots);
      }
      tsplQR(x, y, e["ecc"] | "M", cells, e["mode"] | "A", rot, d);

    } else if (type == "bar") {
      String d  = e["data"] | ""; d.replace("\"", "'");
      int rot   = e["rot"]    | 0;
      int barH  = S(e["height"] | 60);
      if (dir == 1) {
        x = wDots - x; y = hDots - y; rot = (rot + 180) % 360;
      } else {
        if (y + barH > hDots) barH = hDots - y;
        if (barH < 8) continue;
      }
      tsplBarcode(x, y, e["btype"] | "128", barH,
                  e["hr"] | 1, rot, max(1, S(e["narrow"] | 2)), max(1, S(e["wide"] | 2)), d);

    } else if (type == "box") {
      int xe = e["xe"].is<int>() ? S(e["xe"].as<int>()) : x + S(50);
      int ye = e["ye"].is<int>() ? S(e["ye"].as<int>()) : y + S(50);
      int t  = max(1, S(e["t"] | 2));
      if (dir == 1) {
        int nx = wDots - xe, ny = hDots - ye;
        xe = wDots - x;  ye = hDots - y;
        x  = nx;         y  = ny;
      }
      x  = max(0, x);       y  = max(0, y);
      xe = min(xe, wDots);  ye = min(ye, hDots);
      tsplBox(x, y, xe, ye, t);

    } else if (type == "logo") {
      // Builds the picture exactly as it is printed (bytes for BITMAP: rows
      // top to bottom, MSB first, bit 0 = black), then sends it — or, with
      // 'lc', keeps it in the printer and prints it by name.
      const bool isQr = (e["qr"] | 0) != 0;
      const int  slot = (!isQr && useLogoCache) ? logoSlot++ : -1;
      const uint32_t lk = e["lk"] | 0;
      int bw = e["bw"] | 0, bh = e["lh"] | 0;
      const char* hex = e["bmp"] | "";
      const bool hasBmp = bw > 0 && bh > 0 && (int)strlen(hex) >= bw * bh * 2;
      // Final size: 300 dpi enlarges by k, nearest dot.
      const int W2  = k != 1.0f ? (int)lroundf(bw * 8 * k) : bw * 8;
      const int H2  = k != 1.0f ? (int)lroundf(bh * k)     : bh;
      const int bw2 = (W2 + 7) / 8;
      if (dir == 1) { x = max(0, wDots - x - W2); y = max(0, hDots - y - H2); }

      if (!hasBmp) {
        // Job without the picture (NVS copy after a power cut): the logo is
        // still in the printer if it was stored there before.
        if (slot >= 0 && logoHash[slot] != 0 && bw > 0 && bh > 0
            && (lk == 0 || lk == logoKey[slot])) {
          Serial.printf("PUTBMP %d,%d,\"GSL%d.BMP\"\r\n", x, y, slot);
        } else {
          tsplLogo(x, y, e["name"] | "LOGO.BMP");
        }
        continue;
      }
      uint8_t* src = (uint8_t*)malloc((size_t)bw * bh);
      uint8_t* out = (uint8_t*)malloc((size_t)bw2 * H2);
      if (!src || !out) { free(src); free(out); continue; }
      for (int i = 0; i < bw * bh; i++) {
        char nb[3] = { hex[2 * i], hex[2 * i + 1], '\0' };
        src[i] = (uint8_t)strtol(nb, nullptr, 16);
      }
      // Byte the printer gets at (row, col) at 203 dpi: TSC reads BITMAP
      // bytes LSB-first relative to the app's data, and dir 1 is a full
      // 180° turn (rows and bytes reversed).
      auto sent = [&](int r, int c) {
        return dir == 1 ? reverseByte(src[(bh - 1 - r) * bw + (bw - 1 - c)])
                        : reverseByte(src[r * bw + c]);
      };
      if (k == 1.0f) {
        for (int r = 0; r < bh; r++)
          for (int c = 0; c < bw; c++) out[r * bw + c] = sent(r, c);
      } else {
        for (int oy = 0; oy < H2; oy++) {
          int r = min(bh - 1, (int)(oy / k));
          for (int ob = 0; ob < bw2; ob++) {
            uint8_t v = 0xFF;                       // all white
            for (int bit = 0; bit < 8; bit++) {
              int ox = ob * 8 + bit;
              if (ox >= W2) break;
              int px = min(bw * 8 - 1, (int)(ox / k));
              if (!(sent(r, px >> 3) & (0x80 >> (px & 7)))) v &= ~(0x80 >> bit);
            }
            out[oy * bw2 + ob] = v;
          }
        }
      }
      sendLogoBitmap(x, y, bw2, H2, out, slot, lk);
      free(src);
      free(out);
    }
  }

  tsplPrint(copies);
  notifyStatus("ok", "printed");
}

// ============================================================================
//  Orientation test print — prints a 50×25mm label with corner labels so the
//  user can verify which direction is "normal" for their printer.
// ============================================================================
void _sendOrientationTest(uint8_t dir) {
  Serial.print("SIZE 50 mm,25 mm\r\n");
  Serial.print("GAP 3 mm,0\r\n");
  Serial.printf("DIRECTION %d\r\n", dir);
  Serial.print("SET TEAR ON\r\n");
  Serial.print("DENSITY 8\r\n");
  Serial.print("CLS\r\n");
  // Corner labels so user can see which edge is the origin
  Serial.print("TEXT 8,8,\"2\",0,1,1,\"TOP-LEFT\"\r\n");
  Serial.print("TEXT 8,60,\"2\",0,1,1,\"BOTTOM-LEFT\"\r\n");
  // Direction indicator centred
  Serial.printf("TEXT 100,30,\"3\",0,1,1,\"%s\"\r\n",
                dir == 0 ? "DIR 0 - NORMAL" : "DIR 1 - ROTATED 180");
  // Barcode in lower half to distinguish orientation visually
  Serial.print("BARCODE 8,110,\"128\",40,1,0,2,2,\"ORIENT-TEST\"\r\n");
  Serial.print("PRINT 1,1\r\n");
}

// ============================================================================
//  Command dispatcher
// ============================================================================
void setClock(JsonDocument& doc) {
  uint32_t now = doc["now"] | 0;
  if (now > 1600000000UL) { clockEpoch = now; clockAtMs = millis(); }
}

void handleCommand(const String& payload) {
  DynamicJsonDocument doc(4096);
  DeserializationError err = deserializeJson(doc, payload);
  if (err) {
    notifyStatus("err", String("json:") + err.c_str());
    return;
  }

  String cmd = doc["cmd"] | "";

  if (cmd == "print") {
    // Never step the sequence backwards — a reprint from Reports carries an
    // old number. A deliberate reset arrives through "sync" instead.
    uint32_t n = doc["sn"]["n"] | 0;
    if (n > snLast) { snLast = n; prefs.putULong("snN", snLast); }
    // Button/auto prints must net off the same tare the app just printed with,
    // including one typed into the app by hand.
    if (doc.containsKey("tr")) tareGrams = doc["tr"] | 0.0f;
    if (doc["label"]["pt"].is<const char*>()) setPrinterType(doc["label"]["pt"]);
    disarmAutoPrint();
    lastPrintJson = payload;   // save in RAM for immediate button reprint
    savePrintJobToNvs(payload); // persist to NVS for power-cycle survival
    executePrintJob(doc);

  } else if (cmd == "sync") {
    // Sent by the app on every connect and whenever Settings are saved.
    setClock(doc);
    if (doc["pt"].is<const char*>()) setPrinterType(doc["pt"]);
    if (doc.containsKey("auto")) {
      autoOn = (doc["auto"] | 0) != 0;
      prefs.putBool("auto", autoOn);
    }
    if (doc.containsKey("min")) {
      autoMin = doc["min"] | 0.05f;
      if (autoMin <= 0) autoMin = 0.001f;
      prefs.putFloat("autoMin", autoMin);
    }
    if (doc.containsKey("sn")) {
      // Normally keep the higher counter; "force" is the app's serial reset.
      uint32_t n = doc["sn"] | 0;
      if ((doc["force"] | 0) || n > snLast) { snLast = n; prefs.putULong("snN", snLast); }
    }
    StaticJsonDocument<224> r;
    r["status"] = "sync";
    r["sn"]     = snLast;
    r["auto"]   = autoOn ? 1 : 0;
    r["ms"]     = millis();
    r["pb"]     = printerBaud;
    JsonArray lka = r.createNestedArray("lk");
    for (int i = 0; i < LOGO_SLOTS; i++) lka.add(logoSentBoot[i] ? logoKey[i] : 0);
    char out[224];
    size_t len = serializeJson(r, out, sizeof(out));
    pCharStatus->setValue((uint8_t*)out, len);
    pCharStatus->notify();
    delay(40);
    flushPrintRecords();   // labels printed while the app was away

  } else if (cmd == "tare") {
    tareGrams = latest.value;
    notifyStatus("ok", "tared");

  } else if (cmd == "zero") {
    tareGrams = 0;
    notifyStatus("ok", "zeroed");

  } else if (cmd == "feed") {
    if (lmpMode) lmpByte(LMP_FEED); else Serial.print("FORMFEED\r\n");
    notifyStatus("ok", "feed");

  } else if (cmd == "test_print") {
    // Orientation test print — dir 0 or 1
    uint8_t dir = doc["dir"] | 0;
    if (lmpMode) lmpTestPrint("LMP PRINTER OK"); else _sendOrientationTest(dir);
    notifyStatus("ok", "test-print");

  } else if (cmd == "pbaud") {
    // {"cmd":"pbaud","b":115200,"set":1}
    //   set 1: tell the printer first (TSPL SET COM1, at the current speed),
    //          then switch the bridge — both change together.
    //   set 0: the printer was set by its own tool; switch the bridge only.
    // Then a test label prints at the new speed: no label = speeds differ.
    uint32_t b = doc["b"] | 0;
    if (b != 9600 && b != 19200 && b != 38400 && b != 57600 && b != 115200) {
      notifyStatus("err", "baud");
      return;
    }
    if ((doc["set"] | 0) && !lmpMode) {
      Serial.printf("SET COM1 %s,N,8,1\r\n", baudCode(b));
      Serial.flush();
      delay(800);                 // printer applies the new speed
    }
    Serial.flush();
    Serial.updateBaudRate(b);
    printerBaud = b;
    prefs.putULong("pbaud", b);
    delay(200);
    char msg[32];
    snprintf(msg, sizeof(msg), "BAUD %lu OK", (unsigned long)b);
    if (lmpMode) {
      lmpTestPrint(msg);
    } else {
      Serial.print("CLS\r\n");
      Serial.printf("TEXT 40,20,\"3\",0,1,1,\"%s\"\r\n", msg);
      Serial.print("PRINT 1,1\r\n");
    }
    notifyStatus("ok", String("baud ") + b);

  } else if (cmd == "raw") {
    String r = doc["tspl"] | "";
    Serial.print(r);
    Serial.print("\r\n");
    notifyStatus("ok", "raw-sent");

  } else if (cmd == "status") {
    String s = "v=" + String(latest.value, (unsigned int)latest.decimals) +
               ",t=" + String(tareGrams, (unsigned int)latest.decimals) +
               ",u=" + String(latest.unit);
    notifyStatus("ok", s);

  } else {
    notifyStatus("err", "unknown:" + cmd);
  }
}

// ============================================================================
//  Test print — hardcoded label, no BLE needed.
//  Uses same TSPL2 DOWNLOAD mode as original JBCTAG firmware.
//  Fires on boot AND when button pressed with no prior app job.
// ============================================================================
void sendTestPrint() {
  if (lmpMode) { lmpTestPrint("BLE FIRMWARE OK"); return; }
  Serial.print("DENSITY 9\r\n");
  // Print on the media the gap sensor is calibrated for (if known), so the test
  // label doesn't knock the printer out of step with the loaded roll.
  if (lastLabelW && lastLabelH) {
    Serial.printf("SIZE %d mm,%d mm\r\n", lastLabelW, lastLabelH);
  } else {
    Serial.print("SIZE 81 mm,13 mm\r\n");
    Serial.print("GAP 2.5 mm,0 mm\r\n");
  }
  Serial.print("DIRECTION 0\r\n");
  Serial.print("SET TEAR ON\r\n");
  Serial.print("CLS\r\n");
  Serial.print("TEXT 40,5,\"2\",0,1,1,\"GS-LABEL TEST\"\r\n");
  Serial.print("TEXT 40,42,\"2\",0,1,1,\"BLE FIRMWARE OK\"\r\n");
  Serial.print("PRINT 1,1\r\n");
}

// ============================================================================
//  NVS helpers — persist last print template for offline button printing
// ============================================================================

// Strip large BITMAP data from logo elements before saving to NVS.
// The stripped copy falls back to PUTBMP (printer-stored file) in offline mode.
void savePrintJobToNvs(const String& jsonStr) {
  DynamicJsonDocument doc(8192);
  if (deserializeJson(doc, jsonStr) != DeserializationError::Ok) return;
  // Remove bmp hex from logo elements to stay within NVS 4 KB limit
  for (JsonObject e : doc["elements"].as<JsonArray>()) {
    if (String(e["type"] | "") == "logo") e.remove("bmp");
  }
  String stripped;
  serializeJson(doc, stripped);
  if (stripped.length() < 3900) {
    prefs.putString("lastJob", stripped);
  }
  // If still too large (e.g. many elements), skip NVS — RAM copy still used
}

// ============================================================================
//  Live print — the physical button and auto print both reprint the stored
//  template with the live weight and the next serial number, then report the
//  label to the app so it is saved in the print records.
//  Priority: RAM lastPrintJson → NVS stored job → hardcoded test print.
// ============================================================================

String formatSerial(JsonObject sn, uint32_t n) {
  char num[16];
  snprintf(num, sizeof(num), "%0*lu", (int)(sn["w"] | 5), (unsigned long)n);
  return String(sn["p"] | "") + num + String(sn["s"] | "");
}

// Fill the live values into every element of a stored job:
//   - elements with 'tpl' (text/QR/barcode/serial/date written with {tokens})
//   - weight elements tagged with 'wt_var'
// Every live print consumes the next serial number: app, button and auto
// prints all share one running sequence.
void fillLiveJob(JsonDocument& doc, LiveValues& lv) {
  // "Extra zero" setting from the app: pad one more decimal place so 200.20
  // prints as 200.200. Cosmetic only — the value is unchanged.
  lv.dec   = latest.decimals + ((doc["xz"] | 0) ? 1 : 0);
  lv.gross = latest.value;
  lv.tare  = tareGrams;
  lv.net   = max(0.0f, latest.value - tareGrams);
  // metal = live net − the stone deduction the operator entered in the app.
  lv.stone = doc["stone"] | 0.0f;
  lv.metal = max(0.0f, lv.net - lv.stone);
  float rate = doc["rate"] | 0.0f;
  float mk   = doc["mk"]   | 0.0f;
  lv.making = lv.metal * rate * mk / 100.0f;
  lv.amount = lv.metal * rate + lv.making;
  // 'rt' (product option "Stone weight = Tare"): the tare is the stone and the
  // rate is charged on it — amount = stone price. Mirrors _amount in the app.
  if (doc["rt"] | 0) {
    lv.stone  = lv.tare;
    lv.metal  = lv.net;
    lv.making = 0;
    lv.amount = lv.tare * rate;
  }
  lv.unit   = String(doc["wu"] | latest.unit);

  // Jobs without serial info (quick print, old app) print without one.
  JsonObject sn = doc["sn"];
  if (!sn.isNull()) {
    snLast++;
    lv.serial   = formatSerial(sn, snLast);
    lv.serialNo = snLast;
    prefs.putULong("snN", snLast);
  }

  // Date/time: the app's clock, carried forward with millis(). Until the app
  // has set it since power-on, fall back to the date/time of the stored job.
  if (clockEpoch) {
    time_t t = (time_t)(clockEpoch + (millis() - clockAtMs) / 1000UL);
    struct tm tmv;
    gmtime_r(&t, &tmv);   // epoch is already local time, so no TZ shift
    char d[12], h[8];
    strftime(d, sizeof(d), "%d-%m-%Y", &tmv);
    strftime(h, sizeof(h), "%H:%M", &tmv);
    lv.date = d; lv.time = h;
  } else {
    lv.date = String(doc["dt"]["d"] | "");
    lv.time = String(doc["dt"]["t"] | "");
  }

  auto fmtW = [&](float v) {
    char b[32];
    snprintf(b, sizeof(b), "%.*f%s%s", (int)lv.dec, v < 0 ? 0.0f : v,
             lv.unit.length() ? " " : "", lv.unit.c_str());
    return String(b);
  };
  auto fmtMoney = [](float v) {
    char b[24];
    snprintf(b, sizeof(b), "%.2f", v);
    return String(b);
  };

  // "Align weight units" ('al' from the app): right-align every weight in
  // text to one width so the unit sits in the same column on each line
  // (printer fonts are monospace). 'ss' is the stone text the app already
  // put, padded, into the tpl's; it is re-padded if a live weight is wider.
  // QR/barcode data is never padded.
  const bool align = doc["al"] | 0;
  const String ss  = String(doc["ss"] | "");
  int width = ss.length();
  if (align) {
    const float vs[] = {lv.gross, lv.net, lv.tare, lv.metal};
    for (float v : vs) width = max(width, (int)fmtW(v).length());
  }
  auto padL = [&](String t) {
    while ((int)t.length() < width) t = " " + t;
    return t;
  };

  for (JsonObject e : doc["elements"].as<JsonArray>()) {
    const char* tpl = e["tpl"] | "";
    const char* etype = e["type"] | "";
    if (*tpl && strcmp(etype, "bar") == 0 && (e["dig"] | 0)) {
      // "Numbers only" barcode (Code 128-C): each field becomes digits only,
      // weights with exactly 3 decimals; separators typed in the template
      // stay. Mirrors digitsOnlyFields() in the app.
      auto digitsOf = [](const String& in) {
        String d;
        for (unsigned i = 0; i < in.length(); i++) if (isDigit(in[i])) d += in[i];
        return d;
      };
      auto fixedD = [&](float v, int dec) {
        char b[24];
        snprintf(b, sizeof(b), "%.*f", dec, v < 0 ? 0.0f : v);
        return digitsOf(String(b));
      };
      String q = tpl;
      q.replace("{net}",    fixedD(lv.net, 3));
      q.replace("{gross}",  fixedD(lv.gross, 3));
      q.replace("{tare}",   fixedD(lv.tare, 3));
      q.replace("{metal}",  fixedD(lv.metal, 3));
      q.replace("{amount}", fixedD(lv.amount, 2));
      q.replace("{making}", fixedD(lv.making, 2));
      q.replace("{serial}", digitsOf(lv.serial));
      q.replace("{date}",   digitsOf(lv.date));
      q.replace("{time}",   digitsOf(lv.time));
      e["data"] = q;
      continue;
    }
    if (*tpl) {
      String q = tpl;
      const bool isData = strcmp(etype, "qr") == 0 || strcmp(etype, "bar") == 0 ||
                          (e["qr"] | 0);
      if (align && !isData) {
        if (ss.length()) { String t = ss; t.trim(); q.replace(ss, padL(t)); }
        q.replace("{net}",   padL(fmtW(lv.net)));
        q.replace("{gross}", padL(fmtW(lv.gross)));
        q.replace("{tare}",  padL(fmtW(lv.tare)));
        q.replace("{metal}", padL(fmtW(lv.metal)));
      }
      q.replace("{net}",    fmtW(lv.net));
      q.replace("{gross}",  fmtW(lv.gross));
      q.replace("{tare}",   fmtW(lv.tare));
      q.replace("{metal}",  fmtW(lv.metal));
      q.replace("{amount}", fmtMoney(lv.amount));
      q.replace("{making}", fmtMoney(lv.making));
      q.replace("{serial}", lv.serial);
      q.replace("{date}",   lv.date);
      q.replace("{time}",   lv.time);
      if (isData) e["data"] = q;
      else        e["text"] = q;
      // A QR the app sent as a bitmap: drop the stale picture so it is
      // redrawn from the new data (executePrintJob).
      if (e["qr"] | 0) e.remove("bmp");
      continue;
    }

    const char* wv = e["wt_var"] | "";
    if (!*wv) continue;

    float g = 0;
    if      (strcmp(wv, "net")   == 0) g = lv.net;
    else if (strcmp(wv, "gross") == 0) g = lv.gross;
    else if (strcmp(wv, "tare")  == 0) g = lv.tare;
    else if (strcmp(wv, "metal") == 0) g = lv.metal;
    else continue;  // stone: keep stored value

    // Unit is a plain suffix chosen in the app; fall back to whatever the scale
    // reports. Either way the number itself is printed unconverted.
    const char* pre  = e["pre"]  | "";
    const char* suf  = e["suf"]  | "";
    const char* unit = e["unit"] | latest.unit;
    char num[40];
    snprintf(num, sizeof(num), "%.*f%s%s", (int)lv.dec,
             g < 0 ? 0.0f : g, *unit ? " " : "", unit);
    String t = align ? padL(String(num)) : String(num);
    e["text"] = String(pre) + t + suf;
  }
}

// Load the stored job. False when there is nothing (valid) to reprint.
bool loadLastJob(DynamicJsonDocument& doc) {
  String jobStr = lastPrintJson;
  if (jobStr.isEmpty()) jobStr = prefs.getString("lastJob", "");
  if (jobStr.isEmpty()) return false;
  return deserializeJson(doc, jobStr) == DeserializationError::Ok;
}

// ============================================================================
//  Print records — each button/auto label is sent to the app, or held (up to
//  REC_PENDING_MAX, RAM only) until the app reconnects.
// ============================================================================
void sendPrintRecord(const String& rec) {
  if (deviceConnected && pCharStatus) {
    pCharStatus->setValue((uint8_t*)rec.c_str(), rec.length());
    pCharStatus->notify();
    return;
  }
  if (recPendN == REC_PENDING_MAX) {   // full: drop the oldest
    for (uint8_t i = 1; i < REC_PENDING_MAX; i++) recPending[i - 1] = recPending[i];
    recPendN--;
  }
  recPending[recPendN++] = rec;
}

void flushPrintRecords() {
  for (uint8_t i = 0; i < recPendN && deviceConnected; i++) {
    pCharStatus->setValue((uint8_t*)recPending[i].c_str(), recPending[i].length());
    pCharStatus->notify();
    recPending[i] = "";
    delay(40);   // back-to-back notifies can be dropped by the phone's BLE stack
  }
  recPendN = 0;
}

// src: "btn" (physical button) or "auto". Returns false if there is no stored
// template to print.
bool livePrint(const char* src) {
  DynamicJsonDocument doc(8192);
  if (!loadLastJob(doc)) return false;
  disarmAutoPrint();

  digitalWrite(PRINT_LED_PIN, HIGH); delay(80); digitalWrite(PRINT_LED_PIN, LOW);
  LiveValues lv;
  fillLiveJob(doc, lv);
  executePrintJob(doc);

  // Kept well under the 244-byte notify limit (MTU 247).
  StaticJsonDocument<320> r;
  r["status"] = "rec";
  r["src"] = src;
  r["v"]  = lv.serial;
  r["n"]  = lv.serialNo;
  r["g"]  = lv.gross;
  r["t"]  = lv.tare;
  r["nt"] = lv.net;
  r["st"] = lv.stone;
  r["m"]  = lv.metal;
  r["a"]  = lv.amount;
  r["mk"] = lv.making;
  r["d"]  = lv.dec;
  r["u"]  = lv.unit;
  r["dt"] = lv.date;
  r["tm"] = lv.time;
  r["ms"] = millis();   // lets the app date records delivered after a reconnect
  String rec;
  serializeJson(r, rec);
  sendPrintRecord(rec);
  return true;
}

void buttonReprint() {
  if (!livePrint("btn")) {
    digitalWrite(PRINT_LED_PIN, HIGH); delay(80); digitalWrite(PRINT_LED_PIN, LOW);
    sendTestPrint();   // nothing printed from the app yet
  }
}

// ============================================================================
//  Auto print — prints the stored template by itself once a new item settles
//  on the pan. Enabled from the app (Settings → Auto Print), kept in NVS.
// ============================================================================
// Any print (app, button, auto) counts as this item's label: auto print waits
// for the pan to be cleared before the next one, so nothing prints twice.
void disarmAutoPrint() {
  autoArmed    = false;
  autoStableMs = 0;
}

// Called every loop(). One label per item: after printing, the pan has to go
// back below half the minimum weight before the next item can trigger.
void serviceAutoPrint() {
  if (!autoOn) return;
  if (millis() - latest.tsMs > 2000) { autoStableMs = 0; return; }   // no scale data

  float net = latest.value - tareGrams;
  if (net < autoMin * 0.5f) { autoArmed = true; autoStableMs = 0; return; }
  if (!autoArmed || net < autoMin || !latest.stable) { autoStableMs = 0; return; }

  // Stable must hold a little longer, so a single "ST" frame from a still
  // settling scale does not fire a label.
  if (!autoStableMs) { autoStableMs = millis(); return; }
  if (millis() - autoStableMs < 500) return;

  livePrint("auto");
}

// ============================================================================
//  BLE chunk reassembly
// ============================================================================
bool isJsonComplete(const String& s) {
  int  depth   = 0;
  bool inStr   = false;
  bool esc     = false;
  bool started = false;
  for (char c : s) {
    if (esc)               { esc = false; continue; }
    if (c == '\\' && inStr){ esc = true;  continue; }
    if (c == '"')          { inStr = !inStr; continue; }
    if (inStr)             continue;
    if (c == '{')          { depth++; started = true; }
    else if (c == '}')     { depth--; if (started && depth == 0) return true; }
  }
  return false;
}

class CommandCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    String v = c->getValue();
    if (v.isEmpty()) return;
    bleBuffer += v;
    if (isJsonComplete(bleBuffer)) {
      // Hand off to loop() — never call Serial inside BLE task.
      // Serial.printf() at 9600 baud blocks for ~260 ms per label,
      // preventing Write Responses and breaking the second print.
      if (!cmdReady) {   // drop if loop hasn't consumed previous yet
        cmdBuffer = bleBuffer;
        cmdReady  = true;
      }
      bleBuffer = "";
    }
  }
};

// ============================================================================
//  BLE server callbacks
// ============================================================================
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer*) override {
    deviceConnected = true;
    bleBuffer = "";
    digitalWrite(LED_PIN, HIGH);             // LED ON when connected
    BLEDevice::getAdvertising()->stop();     // stop advertising while connected
  }
  void onDisconnect(BLEServer*) override {
    deviceConnected = false;
    bleBuffer       = "";
    digitalWrite(LED_PIN, LOW);              // LED OFF when disconnected
    doStartAdv   = true;
    disconnectMs = millis();
  }
};

// ============================================================================
//  Scale ASCII parser
// ============================================================================
// Throttle for scale raw diagnostic forwarding
uint32_t lastScaleDiagMs = 0;

void parseScaleLine(const char* line) {
  // Forward raw line via BLE status every 2 s for diagnostics (Scale Debug panel in app)
  if (millis() - lastScaleDiagMs >= 2000) {
    lastScaleDiagMs = millis();
    notifyStatus("scale", String(line));
  }

  // Find start of numeric value — skip all non-numeric except sign
  const char* p = line;
  while (*p && !((*p >= '0' && *p <= '9') || *p == '+' || *p == '-')) p++;
  if (!*p) return;

  char nb[20] = {0}; uint8_t i = 0;

  // Capture optional sign, then skip spaces between sign and digits (e.g. "+ 5.620")
  if (*p == '+' || *p == '-') {
    if (*p == '-') nb[i++] = '-';   // keep negative sign; drop '+'
    p++;
    while (*p == ' ') p++;           // skip space between sign and digits
  }

  // Capture digits and decimal point
  int8_t dot = -1;
  while (*p && i < 19 && (*p == '.' || (*p >= '0' && *p <= '9'))) {
    if (*p == '.') dot = i;
    nb[i++] = *p++;
  }

  if (i == 0) return;

  float v = atof(nb);

  // Digits after the decimal point in the raw string: "5.620" -> 3, "5" -> 0.
  uint8_t dec = (dot < 0) ? 0 : (uint8_t)(i - dot - 1);

  // Unit token — taken verbatim from immediately after the number, NEVER used to
  // rescale the value. Scanning the whole line would misfire: the "GS" in a
  // "ST,GS,+ 5.620 g" header contains a 'G'. Handles "5.620 g" and "1.234kg" alike.
  char unit[6] = "";
  {
    const char* q = p;
    while (*q == ' ') q++;
    uint8_t k = 0;
    while (*q && k < sizeof(unit) - 1 &&
           ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z'))) unit[k++] = *q++;
    unit[k] = 0;
  }

  // Time-based stability: stable if the reading is unchanged for 1.5 s.
  // The original JBCTAG scale sends no stability token — we derive it from motion.
  // The ±0.5 g threshold is the original tuning and is kept exactly; it just has to
  // be restated in the unit currently being reported, or a kg reading would never
  // move by 0.5 and everything would read STABLE. This factor is used ONLY to size
  // the motion window — it never touches the value that gets displayed or printed.
  float tol = 0.5f;
  if      (!strcasecmp(unit, "kg")) tol = 0.0005f;
  else if (!strcasecmp(unit, "mg")) tol = 500.0f;
  else if (!strcasecmp(unit, "ct")) tol = 2.5f;
  else if (!strcasecmp(unit, "lb")) tol = 0.0011f;
  else if (!strcasecmp(unit, "oz")) tol = 0.0176f;
  if (fabsf(v - prevValue) > tol) {
    prevValue = v;
    stableMs  = millis();
    latest.stable = false;
  } else {
    latest.stable = (millis() - stableMs >= 1500);
  }

  // Also honour any explicit stability markers (standard scale protocols)
  if (strstr(line, "ST") || strstr(line, "SB") || strstr(line, "STABLE"))
    latest.stable = true;
  if (strstr(line, "US,") || strstr(line, "US ") || strstr(line, "OL") ||
      strstr(line, "UNSTABLE"))
    latest.stable = false;

  latest.value    = v;
  latest.decimals = dec;
  strncpy(latest.unit, unit, sizeof(latest.unit) - 1);
  latest.unit[sizeof(latest.unit) - 1] = 0;
  latest.tsMs     = millis();
}

// Dual-mode scale reader:
//   Format A — original JBCTAG hardware:  *5.620#   (star = start, hash = end)
//   Format B — standard RS232 scales:     "ST,GS,+  5.620 g\r\n"
void serviceScale() {
  while (ScaleSerial.available()) {
    char ch = ScaleSerial.read();

    // ── Format A: *…# packet ─────────────────────────────────────────────────
    if (ch == '*') {
      scaleIdx   = 0;
      scaleInPkt = true;
      continue;
    }
    if (scaleInPkt) {
      if (ch == '#') {
        if (scaleIdx > 0) { scaleBuf[scaleIdx] = 0; parseScaleLine(scaleBuf); }
        scaleIdx   = 0;
        scaleInPkt = false;
      } else if (scaleIdx < (int)sizeof(scaleBuf) - 1) {
        scaleBuf[scaleIdx++] = ch;
      } else {
        scaleIdx   = 0;   // overflow — discard and resync
        scaleInPkt = false;
      }
      continue;
    }

    // ── Format B: newline-terminated ────────────────────────────────────────
    if (ch == '\r' || ch == '\n') {
      if (scaleIdx > 0) { scaleBuf[scaleIdx] = 0; parseScaleLine(scaleBuf); scaleIdx = 0; }
    } else if (scaleIdx < (int)sizeof(scaleBuf) - 1) {
      scaleBuf[scaleIdx++] = ch;
    } else { scaleIdx = 0; }
  }
}

void pushWeightOverBLE() {
  if (!deviceConnected) return;
  if (millis() - lastWeightPushMs < WEIGHT_PUSH_MS) return;
  lastWeightPushMs = millis();

  StaticJsonDocument<192> doc;
  doc["g"]  = latest.value;                 // raw, exactly as the scale sent it
  doc["t"]  = tareGrams;
  doc["n"]  = latest.value - tareGrams;
  doc["s"]  = latest.stable ? 1 : 0;
  doc["u"]  = latest.unit;                  // scale's own unit token ("" if none)
  doc["d"]  = latest.decimals;              // raw precision, so the app can match it
  doc["ts"] = latest.tsMs;
  char out[192];
  size_t n = serializeJson(doc, out, sizeof(out));
  pCharWeight->setValue((uint8_t*)out, n);
  pCharWeight->notify();
}

// ============================================================================
//  Setup
// ============================================================================
void setup() {
  pinMode(LED_PIN,       OUTPUT);
  pinMode(PRINT_LED_PIN, OUTPUT);
  pinMode(PRINT_BTN_PIN, INPUT_PULLUP);
  digitalWrite(LED_PIN,       LOW);   // off at boot
  digitalWrite(PRINT_LED_PIN, LOW);   // off at boot

  // Printer type (TSC or LMP) saved by the app — decides the boot test print.
  prefs.begin("gslbl", false);
  lmpMode = prefs.getBool("ptype", false);

  // UART0 / Serial = printer at 9600 baud (GPIO1 TX → MAX3232 → TSC printer)
  // Same as original JBCTAG firmware.  Debug text also flows here; printer
  // ignores non-TSPL lines.
  printerBaud = prefs.getULong("pbaud", PRINTER_BAUD);
  Serial.begin(printerBaud);
  for (int i = 0; i < LOGO_SLOTS; i++) {
    char key[8]; snprintf(key, sizeof(key), "lgh%d", i);
    logoHash[i] = prefs.getULong(key, 0);
    snprintf(key, sizeof(key), "lgk%d", i);
    logoKey[i] = prefs.getULong(key, 0);
  }

  // Scale UART1 (GPIO16 RX)
  ScaleSerial.begin(SCALE_BAUD, SERIAL_8N1, SCALE_RX_PIN, -1);

  // BLE
  BLEDevice::init("GS-LABEL-BRIDGE");
  BLEDevice::setMTU(247);
  pServer = BLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  BLEService* svc = pServer->createService(SERVICE_UUID);

  pCharWeight = svc->createCharacteristic(CHAR_WEIGHT_UUID,
                    BLECharacteristic::PROPERTY_NOTIFY);
  pCharWeight->addDescriptor(new BLE2902());

  pCharCommand = svc->createCharacteristic(CHAR_COMMAND_UUID,
                    BLECharacteristic::PROPERTY_WRITE |
                    BLECharacteristic::PROPERTY_WRITE_NR);
  pCharCommand->setCallbacks(new CommandCallbacks());

  pCharStatus = svc->createCharacteristic(CHAR_STATUS_UUID,
                    BLECharacteristic::PROPERTY_NOTIFY);
  pCharStatus->addDescriptor(new BLE2902());

  svc->start();

  // BLE advertising — use addServiceUUID() so m_customAdvData stays false.
  // This ensures start() always re-calls esp_ble_gap_config_adv_data() on
  // every restart, which is required after a stop() or disconnect.
  // setAdvertisementData() sets m_customAdvData=true and skips that step on
  // subsequent start() calls — leaving an empty packet that phones cannot see.
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  adv->setMinPreferred(0x06);
  adv->setMaxPreferred(0x12);

  BLEDevice::startAdvertising();

  // NVS namespace opened at the top of setup() — load persisted print job if any
  String storedJob = prefs.getString("lastJob", "");
  if (storedJob.length() > 10) {
    lastPrintJson = storedJob;  // restore last template into RAM on boot
  }
  // Restore the calibrated label size so the first button print skips GAPDETECT
  lastLabelW = prefs.getUShort("calW", 0);
  lastLabelH = prefs.getUShort("calH", 0);
  snLast  = prefs.getULong("snN", 0);
  autoOn  = prefs.getBool("auto", false);
  autoMin = prefs.getFloat("autoMin", 0.05f);

  // Boot test print — fires 3 s after power-on, no BLE needed.
  delay(3000);
  sendTestPrint();

  digitalWrite(LED_PIN, LOW);
}

// ============================================================================
//  Loop
// ============================================================================
void loop() {
  // Restart advertising 500 ms after disconnect.
  if (doStartAdv && (millis() - disconnectMs >= 500)) {
    doStartAdv = false;
    BLEDevice::startAdvertising();
  }

  // Periodic retry every 5 s while disconnected — safety net for missed restarts.
  static uint32_t lastAdvMs = 0;
  if (!deviceConnected && !doStartAdv && (millis() - lastAdvMs >= 5000)) {
    lastAdvMs = millis();
    BLEDevice::startAdvertising();
  }

  serviceScale();
  pushWeightOverBLE();
  serviceAutoPrint();

  // Process BLE command on the Arduino task — keeps BLE task free to ACK writes
  if (cmdReady) {
    cmdReady = false;
    handleCommand(cmdBuffer);
    cmdBuffer = "";
  }

  // Physical button (GPIO13, active LOW)
  // Short press (< 3 s): reprint last label
  // Long press  (≥ 3 s): force BLE restart + 3 LED blinks
  bool btnDown = (digitalRead(PRINT_BTN_PIN) == LOW);

  if (btnDown && btnArmed) {
    btnArmed     = false;
    btnPressMs   = millis();
    btnLongFired = false;
  }

  if (!btnArmed && !btnLongFired && (millis() - btnPressMs >= 2000)) {
    btnLongFired    = true;
    deviceConnected = false;
    bleBuffer       = "";
    // 3 blinks on BT LED (GPIO12)
    for (int i = 0; i < 3; i++) {
      digitalWrite(LED_PIN, HIGH); delay(200);
      digitalWrite(LED_PIN, LOW);  delay(200);
    }
    BLEDevice::startAdvertising();
  }

  if (!btnDown && !btnArmed) {
    if (!btnLongFired && (millis() - btnPressMs >= 50)) {
      buttonReprint();
    }
    btnArmed = true;
  }

  delay(2);
}