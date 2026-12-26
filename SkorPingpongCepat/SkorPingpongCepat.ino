#include <Arduino.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <esp_http_server.h>
#include <WebSocketsServer.h> // WebSockets oleh Markus Sattler
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include "webui_gz.h"

// ===================== VERSI & GITHUB OTA =====================
#define FW_VERSION "2.0.2"
#define GH_MANIFEST_URL "https://github.com/zufar1228/scorboard-pingpong/releases/latest/download/version.json"
#define GH_DEFAULT_BIN_URL "https://github.com/zufar1228/scorboard-pingpong/releases/latest/download/firmware.bin"

// ===================== AP & JARINGAN =====================
const char* apSsid = "SKOR_PINGPONG";
const char* apPass = "pingpong123";
WebSocketsServer kanal(81);
WiFiUDP dnsUdp;
Preferences prefs;
bool aktif = false;

String staSsid = "";
String staPass = "";
bool staConnecting = false;
uint32_t staConnectStart = 0;

volatile bool otaInProgress = false;
volatile bool pendingRestart = false;
uint32_t restartAt = 0;

// Status GitHub Cloud OTA (async task)
String ghOtaState = "idle"; // idle | downloading | done | error
String ghOtaMsg = "";
volatile int ghOtaProgress = 0;
String ghDownloadUrl = GH_DEFAULT_BIN_URL;

// ===================== PANEL HUB75 64x32 =====================
#define PANEL_WIDTH 64
#define PANEL_HEIGHT 32
#define PANEL_CHAIN 1
HUB75_I2S_CFG::i2s_pins pins = {
  2, 15, 4, 16, 27, 17,
  5, 18, 19, 21, 12, 26, 25, 22
};
MatrixPanel_I2S_DMA *display = nullptr;

// Diff-buffered framebuffer (8 KB total, zero flicker)
static uint16_t fb[PANEL_HEIGHT][PANEL_WIDTH];
static uint16_t prevFb[PANEL_HEIGHT][PANEL_WIDTH];
static bool prevFbValid = false;

// ===================== STATE PERTANDINGAN =====================
struct MatchSnap {
  int score[2];
  int set[2];
  bool swapped;
  bool decidingSwapped;
  bool celebrating;
  int winnerIdx;
  uint8_t firstServer;
};

struct MatchState {
  char name[2][9];      // max 8 chars + null
  uint32_t colScore[2]; // 0xRRGGBB per player
  uint32_t colName;
  uint32_t colLine;
  uint8_t brightness;   // 15..100 (%)
  uint8_t fontMode;     // 0 = 3x5, 1 = 4x6
  uint8_t bestOf;       // 3, 5, 7
  uint8_t firstServer;  // 0 = A, 1 = B
  int8_t offsetX;       // -4..+4 LED horizontal calibration (default +2)
  uint8_t clkPhase;     // 1 = ON (default), 0 = OFF
  int score[2];
  int set[2];
  bool swapped;
  bool decidingSwapped;
  uint32_t swapAlertUntil;
  char swapAlertReason[64];
  bool celebrating;
  int winnerIdx;
  bool matchStarted;
  bool canUndo;
  MatchSnap undoSnap;
};

static MatchState ms;
static volatile bool stateDirty = true;
static volatile bool wsBroadcastNeeded = false;
static uint32_t animTick = 0;
static uint32_t lastAnimMs = 0;

struct Spark { int8_t x, y, vx, vy; uint32_t col; };
static const Spark sparks[18] = {
  { 2, 3, 1, 1,0xFF3355},{11, 7,-1, 1,0xFFDD22},{19,12, 1,-1,0x22EE88},
  {27, 5,-1,-1,0x33BBFF},{36,14, 1, 1,0xFF66FF},{44, 6,-1, 1,0xFFFFFF},
  {52,19, 1,-1,0xFF3355},{59,10,-1,-1,0xFFDD22},{ 6,24, 1, 1,0x22EE88},
  {15,27,-1, 1,0x33BBFF},{23,21, 1,-1,0xFF66FF},{31,26,-1,-1,0xFFFFFF},
  {40,23, 1, 1,0xFF3355},{48,28,-1, 1,0xFFDD22},{56,22, 1,-1,0x22EE88},
  { 9,15,-1,-1,0x33BBFF},{33, 8, 1, 1,0xFF66FF},{50,14,-1, 1,0xFFFFFF}
};

// ===================== FONT BITMAPS =====================
// Skor 6x10
static const uint8_t SCORE_FONT[10][10] = {
  {30,63,51,51,51,51,51,51,63,30},
  {12,28,60,12,12,12,12,12,63,63},
  {30,63,51, 3, 6,12,24,48,63,63},
  {62,63, 3, 3,30,30, 3, 3,63,62},
  { 6,14,30,54,54,54,63,63, 6, 6},
  {63,63,48,48,62,63, 3, 3,63,62},
  {14,30,48,48,62,63,51,51,63,30},
  {63,63, 3, 6, 6,12,12,24,24,24},
  {30,63,51,51,30,30,51,51,63,30},
  {30,63,51,51,63,31, 3, 3,30,28}
};

// Set 5x7
static const uint8_t SET_FONT[10][7] = {
  {14,17,19,21,25,17,14},{ 4,12, 4, 4, 4, 4,14},{14,17, 1, 6, 8,16,31},
  {14,17, 1, 6, 1,17,14},{ 2, 6,10,18,31, 2, 2},{31,16,30, 1, 1,17,14},
  { 6, 8,16,30,17,17,14},{31, 1, 2, 4, 8, 8, 8},{14,17,17,14,17,17,14},
  {14,17,17,15, 1, 2,12}
};

// 3x5 font: indeks 0..25 = A..Z, 26..35 = 0..9, 36=' ', 37='!', 38='-', 39='.'
static const uint8_t FONT_3X5[40][5] = {
  {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},
  {7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},
  {5,5,6,5,5},{4,4,4,4,7},{5,7,7,5,5},{5,7,7,7,5},{2,5,5,5,2},
  {6,5,6,4,4},{2,5,5,7,3},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2},
  {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},{5,5,2,2,2},{7,1,2,4,7},
  {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
  {7,4,7,1,7},{7,4,7,5,7},{7,1,2,2,2},{7,5,7,5,7},{7,5,7,1,7},
  {0,0,0,0,0},{2,2,2,0,2},{0,0,7,0,0},{0,0,0,0,2}
};

// 4x6 font: indeks 0..25 = A..Z, 26..35 = 0..9, 36=' ', 37='!', 38='-', 39='.'
static const uint8_t FONT_4X6[40][6] = {
  {6,9,9,15,9,9},{14,9,14,9,9,14},{7,8,8,8,8,7},{14,9,9,9,9,14},{15,8,14,8,8,15},
  {15,8,14,8,8,8},{7,8,11,9,9,7},{9,9,15,9,9,9},{14,4,4,4,4,14},{3,1,1,9,9,6},
  {9,10,12,10,9,9},{8,8,8,8,8,15},{9,15,15,9,9,9},{9,13,15,11,9,9},{6,9,9,9,9,6},
  {14,9,9,14,8,8},{6,9,9,11,10,5},{14,9,14,10,9,9},{7,8,6,1,9,6},{15,4,4,4,4,4},
  {9,9,9,9,9,6},{9,9,9,9,6,6},{9,9,15,15,9,9},{9,9,6,6,9,9},{9,9,6,4,4,4},{15,1,2,4,8,15},
  {6,9,11,13,9,6},{4,12,4,4,4,14},{6,9,2,4,8,15},{14,1,6,1,9,6},{2,6,10,15,2,2},
  {15,8,14,1,9,6},{6,8,14,9,9,6},{15,1,2,4,4,4},{6,9,6,9,9,6},{6,9,7,1,1,6},
  {0,0,0,0,0,0},{4,4,4,4,0,4},{0,0,0,15,0,0},{0,0,0,0,0,4}
};

// ===================== HELPER WARNA & UTIL =====================
static inline uint16_t rgb24To565(uint32_t c) {
  uint8_t r = (c >> 16) & 0xFF;
  uint8_t g = (c >> 8) & 0xFF;
  uint8_t b = c & 0xFF;
  return ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
}

// Warna Set otomatis senada dengan warna Skor (geser hue +28°, sedikit lembut)
static uint32_t deriveSetColor24(uint32_t rgb) {
  float r = ((rgb >> 16) & 0xFF) / 255.0f;
  float g = ((rgb >> 8) & 0xFF) / 255.0f;
  float b = (rgb & 0xFF) / 255.0f;
  float mx = max(r, max(g, b));
  float mn = min(r, min(g, b));
  float d = mx - mn;
  float h = 0.0f;
  float s = (mx == 0.0f) ? 0.0f : (d / mx);
  float v = mx;
  if (d > 0.0001f) {
    if (mx == r)      h = fmodf((g - b) / d + (g < b ? 6.0f : 0.0f), 6.0f) * 60.0f;
    else if (mx == g) h = ((b - r) / d + 2.0f) * 60.0f;
    else              h = ((r - g) / d + 4.0f) * 60.0f;
  }
  if (s < 0.15f) {
    h = 200.0f; s = 0.35f; v = 0.85f;
  } else {
    h = fmodf(h + 28.0f, 360.0f);
    s = max(0.55f, s * 0.80f);
    v = max(0.70f, v * 0.90f);
  }
  float c = v * s;
  float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
  float m = v - c;
  float r1 = 0, g1 = 0, b1 = 0;
  if (h < 60)       { r1 = c; g1 = x; }
  else if (h < 120) { r1 = x; g1 = c; }
  else if (h < 180) { g1 = c; b1 = x; }
  else if (h < 240) { g1 = x; b1 = c; }
  else if (h < 300) { r1 = x; b1 = c; }
  else              { r1 = c; b1 = x; }
  uint8_t ro = (uint8_t)constrain((int)lroundf((r1 + m) * 255.0f), 0, 255);
  uint8_t go = (uint8_t)constrain((int)lroundf((g1 + m) * 255.0f), 0, 255);
  uint8_t bo = (uint8_t)constrain((int)lroundf((b1 + m) * 255.0f), 0, 255);
  return ((uint32_t)ro << 16) | ((uint32_t)go << 8) | bo;
}

static String colorToHex(uint32_t c) {
  char buf[8];
  snprintf(buf, sizeof(buf), "#%06lx", (unsigned long)(c & 0xFFFFFF));
  return String(buf);
}

static uint32_t parseHexColor(const String& s, uint32_t fallback) {
  String t = s;
  t.trim();
  if (t.startsWith("#")) t = t.substring(1);
  if (t.length() != 6) return fallback;
  char *endp = nullptr;
  unsigned long val = strtoul(t.c_str(), &endp, 16);
  if (endp && *endp == '\0') return (uint32_t)(val & 0xFFFFFF);
  return fallback;
}

static void sanitizeName(const String& in, char* dst, const char* fallback) {
  String s = in;
  s.trim();
  s.toUpperCase();
  int len = 0;
  for (size_t i = 0; i < s.length() && len < 8; ++i) {
    char c = s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '.') {
      dst[len++] = c;
    }
  }
  dst[len] = '\0';
  if (len == 0) {
    strncpy(dst, fallback, 8);
    dst[8] = '\0';
  }
}

static int glyphIndex(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= '0' && c <= '9') return 26 + (c - '0');
  if (c == '!') return 37;
  if (c == '-') return 38;
  if (c == '.') return 39;
  return 36;
}

// ===================== ATURAN PERTANDINGAN PINGPONG =====================
static inline int winSets() {
  return (ms.bestOf + 1) / 2; // Bo3->2, Bo5->3, Bo7->4
}

// Deterministik murni: selalu konsisten meski skor direvisi (-) atau Undo!
static int currentServerIdx() {
  int sA = ms.score[0], sB = ms.score[1];
  int setIdx = ms.set[0] + ms.set[1];
  int starter = (ms.firstServer + setIdx) & 1;
  int total = sA + sB;
  int turns = (sA >= 10 && sB >= 10) ? (total - 10) : (total / 2);
  return (starter + turns) & 1;
}

static void saveUndo() {
  ms.undoSnap.score[0] = ms.score[0];
  ms.undoSnap.score[1] = ms.score[1];
  ms.undoSnap.set[0] = ms.set[0];
  ms.undoSnap.set[1] = ms.set[1];
  ms.undoSnap.swapped = ms.swapped;
  ms.undoSnap.decidingSwapped = ms.decidingSwapped;
  ms.undoSnap.celebrating = ms.celebrating;
  ms.undoSnap.winnerIdx = ms.winnerIdx;
  ms.undoSnap.firstServer = ms.firstServer;
  ms.canUndo = true;
}

static void applyBrightness() {
  if (!display) return;
  uint8_t b = (uint8_t)constrain((int)ms.brightness * 255 / 100, 20, 255);
  display->setBrightness8(b);
}

static void loadConfigPrefs() {
  prefs.begin("cfg", true);
  sanitizeName(prefs.getString("nA", "PEMAIN A"), ms.name[0], "PEMAIN A");
  sanitizeName(prefs.getString("nB", "PEMAIN B"), ms.name[1], "PEMAIN B");
  ms.colScore[0] = prefs.getUInt("cA", 0xFF2222);
  ms.colScore[1] = prefs.getUInt("cB", 0x22DD66);
  ms.colName     = prefs.getUInt("cN", 0xFFFFFF);
  ms.colLine     = prefs.getUInt("cL", 0x1A66FF);
  ms.brightness  = (uint8_t)constrain((int)prefs.getUChar("br", 55), 15, 100);
  ms.fontMode    = prefs.getUChar("fm", 0) ? 1 : 0;
  uint8_t bo     = prefs.getUChar("bo", 5);
  ms.bestOf      = (bo == 3 || bo == 5 || bo == 7) ? bo : 5;
  ms.firstServer = prefs.getUChar("fs", 0) ? 1 : 0;
  int8_t ox      = prefs.getChar("ox", 2);
  ms.offsetX     = (int8_t)constrain((int)ox, -4, 4);
  ms.clkPhase    = prefs.getUChar("cp", 1) ? 1 : 0;
  prefs.end();
}

static void saveConfigPrefs() {
  prefs.begin("cfg", false);
  prefs.putString("nA", ms.name[0]);
  prefs.putString("nB", ms.name[1]);
  prefs.putUInt("cA", ms.colScore[0]);
  prefs.putUInt("cB", ms.colScore[1]);
  prefs.putUInt("cN", ms.colName);
  prefs.putUInt("cL", ms.colLine);
  prefs.putUChar("br", ms.brightness);
  prefs.putUChar("fm", ms.fontMode);
  prefs.putUChar("bo", ms.bestOf);
  prefs.putUChar("fs", ms.firstServer);
  prefs.putChar("ox", ms.offsetX);
  prefs.putUChar("cp", ms.clkPhase);
  prefs.end();
}

// ===================== RENDER PANEL LED 64x32 =====================
static inline void fbClear() {
  memset(fb, 0, sizeof(fb));
}

static inline void fbPx(int x, int y, uint16_t c) {
  if (x >= 0 && x < PANEL_WIDTH && y >= 0 && y < PANEL_HEIGHT) fb[y][x] = c;
}

static void fbRect(int x, int y, int w, int h, uint16_t c) {
  for (int dy = 0; dy < h; ++dy)
    for (int dx = 0; dx < w; ++dx)
      fbPx(x + dx, y + dy, c);
}

static void fbScoreDigit(int x, int y, int d, int sx, int sy, uint16_t c) {
  if (d < 0 || d > 9) return;
  for (int r = 0; r < 10; ++r)
    for (int col = 0; col < 6; ++col)
      if (SCORE_FONT[d][r] & (32 >> col))
        fbRect(x + col * sx, y + r * sy, sx, sy, c);
}

static void fbScore(int awal, int val, uint16_t c) {
  if (val < 100) {
    fbScoreDigit(awal + 3, 1, val / 10, 2, 2, c);
    fbScoreDigit(awal + 17, 1, val % 10, 2, 2, c);
  } else {
    fbScoreDigit(awal + 5, 1, val / 100, 1, 2, c);
    fbScoreDigit(awal + 13, 1, (val / 10) % 10, 1, 2, c);
    fbScoreDigit(awal + 21, 1, val % 10, 1, 2, c);
  }
}

static void fbSetDigit(int x, int y, int d, uint16_t c) {
  if (d < 0 || d > 9) return;
  for (int r = 0; r < 7; ++r)
    for (int col = 0; col < 5; ++col)
      if (SET_FONT[d][r] & (16 >> col))
        fbPx(x + col, y + r, c);
}

static void fbText(int x0, int y0, const char* txt, uint16_t c, uint8_t fMode, int scale, int clipX, int clipW) {
  int cw = (fMode == 0) ? 3 : 4;
  int ch = (fMode == 0) ? 5 : 6;
  int step = (cw + 1) * scale;
  int len = strlen(txt);
  for (int i = 0; i < len; ++i) {
    int gi = glyphIndex(txt[i]);
    int cx = x0 + i * step;
    for (int r = 0; r < ch; ++r) {
      uint8_t bits = (fMode == 0) ? FONT_3X5[gi][r] : FONT_4X6[gi][r];
      for (int col = 0; col < cw; ++col) {
        if (bits & (1 << (cw - 1 - col))) {
          for (int sy = 0; sy < scale; ++sy) {
            for (int sx = 0; sx < scale; ++sx) {
              int xx = cx + col * scale + sx;
              if (xx >= clipX && xx < clipX + clipW) fbPx(xx, y0 + r * scale + sy, c);
            }
          }
        }
      }
    }
  }
}

static void fbNameBox(int boxX, int boxW, const char* txt, uint16_t c, uint8_t fMode) {
  int len = strlen(txt);
  if (len == 0) return;
  int cw = (fMode == 0) ? 3 : 4;
  int step = cw + 1;
  int y0 = (fMode == 0) ? 25 : 24; // 3-4 px margin di bawah skor (y=1..20)
  int textW = len * step - 1;
  if (textW <= boxW) {
    int off = (boxW - textW) / 2;
    fbText(boxX + off, y0, txt, c, fMode, 1, boxX, boxW);
  } else {
    int cycle = textW + 10;
    int shift = (int)(animTick % (uint32_t)cycle);
    fbText(boxX - shift, y0, txt, c, fMode, 1, boxX, boxW);
    fbText(boxX - shift + cycle, y0, txt, c, fMode, 1, boxX, boxW);
  }
}

static void drawSwapBanner() {
  uint16_t bCol = ((animTick % 4) < 2) ? rgb24To565(0xFFCC00) : rgb24To565(0xFF5500);
  fbRect(0, 0, 64, 1, bCol);
  fbRect(0, 31, 64, 1, bCol);
  fbRect(0, 0, 1, 32, bCol);
  fbRect(63, 0, 1, 32, bCol);
  fbText(8, 3, "TUKAR", rgb24To565(0xFFEE33), 1, 2, 0, 64);
  fbText(3, 17, "POSISI", rgb24To565(0xFFFFFF), 1, 2, 0, 64);
}

static void perimeterPixel(int idx, int &px, int &py) {
  if (idx < 64) { px = idx; py = 0; }
  else if (idx < 95) { px = 63; py = idx - 63; }
  else if (idx < 158) { px = 63 - (idx - 94); py = 31; }
  else { px = 0; py = 31 - (idx - 157); }
}

static void drawCelebration() {
  static const uint32_t rainbow[6] = {0xFF3355, 0xFFBB00, 0x22EE88, 0x33BBFF, 0xAA66FF, 0xFF66CC};
  // Bingkai pelangi utuh 4 sisi (188 LED keliling, berputar searah jarum jam)
  for (int i = 0; i < 188; ++i) {
    if (((i + (int)animTick) & 1) == 0) {
      int px, py;
      perimeterPixel(i, px, py);
      uint16_t c = rgb24To565(rainbow[((i + (int)animTick) >> 1) % 6]);
      fbPx(px, py, c);
    }
  }
  // Kembang api strictly di dalam bingkai (x=2..61, y=2..29)
  for (int i = 0; i < 18; ++i) {
    int sx = ((int)sparks[i].x + (int)animTick * sparks[i].vx + 6000) % 60 + 2;
    int sy = ((int)sparks[i].y + (int)animTick * sparks[i].vy + 2800) % 28 + 2;
    fbPx(sx, sy, rgb24To565(sparks[i].col));
  }
  uint16_t hdrCol = ((animTick % 4) < 2) ? rgb24To565(0xFFD700) : rgb24To565(0xFFFFFF);
  fbText(15, 3, "MENANG!", hdrCol, 1, 1, 2, 60);

  int wi = (ms.winnerIdx == 1) ? 1 : 0;
  const char* nm = ms.name[wi];
  int nlen = strlen(nm);
  uint16_t wCol = rgb24To565(ms.colScore[wi]);
  if (nlen <= 5) {
    int wPx = nlen * 10 - 2;
    fbText((64 - wPx) / 2, 11, nm, wCol, 1, 2, 2, 60);
  } else {
    int wPx = nlen * 5 - 1;
    fbText((64 - wPx) / 2, 14, nm, wCol, 1, 1, 2, 60);
  }

  // Skor set akhir dengan warna masing-masing pemain (misal 3-2)
  char s0[3], s1[3];
  snprintf(s0, sizeof(s0), "%d", ms.set[0]);
  snprintf(s1, sizeof(s1), "%d", ms.set[1]);
  fbText(25, 24, s0, rgb24To565(ms.colScore[0]), 1, 1, 2, 60);
  fbText(30, 24, "-", rgb24To565(0xFFFFFF), 1, 1, 2, 60);
  fbText(35, 24, s1, rgb24To565(ms.colScore[1]), 1, 1, 2, 60);
}

static void renderPanel() {
  if (!display || otaInProgress) return;
  fbClear();

  uint32_t now = millis();
  bool alertActive = (ms.swapAlertUntil > 0 && (int32_t)(ms.swapAlertUntil - now) > 0);
  if (!alertActive && ms.swapAlertUntil != 0) {
    ms.swapAlertUntil = 0;
    ms.swapAlertReason[0] = '\0';
    wsBroadcastNeeded = true;
  }

  if (ms.celebrating && ms.winnerIdx >= 0) {
    drawCelebration();
  } else if (alertActive && (((now / 700) & 1) == 0)) {
    drawSwapBanner();
  } else {
    int li = ms.swapped ? 1 : 0;
    int ri = ms.swapped ? 0 : 1;

    fbRect(31, 0, 2, 32, rgb24To565(ms.colLine));
    fbScore(0, ms.score[li], rgb24To565(ms.colScore[li]));
    fbScore(32, ms.score[ri], rgb24To565(ms.colScore[ri]));
    fbSetDigit(25, 23, ms.set[li], rgb24To565(deriveSetColor24(ms.colScore[li])));
    fbSetDigit(34, 23, ms.set[ri], rgb24To565(deriveSetColor24(ms.colScore[ri])));
    fbNameBox(1, 22, ms.name[li], rgb24To565(ms.colName), ms.fontMode);
    fbNameBox(41, 22, ms.name[ri], rgb24To565(ms.colName), ms.fontMode);

    int ws = winSets();
    if (ms.set[0] < ws && ms.set[1] < ws) {
      int srv = currentServerIdx();
      bool srvLeft = (srv == li);
      uint16_t bCol = ((animTick % 6) < 4) ? rgb24To565(0xFFEE22) : rgb24To565(0xFFAA00);
      // Penanda servis 2x3 px di sudut luar atas (lebih jelas dari 5 m)
      if (srvLeft) fbRect(0, 1, 2, 3, bCol);
      else         fbRect(62, 1, 2, 3, bCol);
    }
  }

  // Diff-flush dengan circular horizontal calibration offsetX (+2 default)
  int ox = (int)ms.offsetX;
  for (int y = 0; y < PANEL_HEIGHT; ++y) {
    for (int x = 0; x < PANEL_WIDTH; ++x) {
      uint16_t c = fb[y][x];
      if (!prevFbValid || prevFb[y][x] != c) {
        int dx = (x + ox + PANEL_WIDTH) % PANEL_WIDTH;
        display->drawPixel(dx, y, c);
        prevFb[y][x] = c;
      }
    }
  }
  prevFbValid = true;
  stateDirty = false;
}

// ===================== AKSI SKOR & WEBSOCKET =====================
static String jsonEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if ((uint8_t)c >= 0x20) out += c;
  }
  return out;
}

static String buildStateJson(int senderId, uint32_t procUs) {
  int ws = winSets();
  bool finished = (ms.set[0] >= ws || ms.set[1] >= ws);
  int wIdx = (ms.set[0] >= ws) ? 0 : ((ms.set[1] >= ws) ? 1 : -1);
  bool alertActive = (ms.swapAlertUntil > 0 && (int32_t)(ms.swapAlertUntil - millis()) > 0);

  String j;
  j.reserve(420);
  j += "{";
  j += "\"id\":" + String(senderId) + ",";
  j += "\"us\":" + String(procUs) + ",";
  j += "\"v\":\"" FW_VERSION "\",";
  j += "\"nA\":\"" + jsonEscape(ms.name[0]) + "\",";
  j += "\"nB\":\"" + jsonEscape(ms.name[1]) + "\",";
  j += "\"cA\":\"" + colorToHex(ms.colScore[0]) + "\",";
  j += "\"cB\":\"" + colorToHex(ms.colScore[1]) + "\",";
  j += "\"csA\":\"" + colorToHex(deriveSetColor24(ms.colScore[0])) + "\",";
  j += "\"csB\":\"" + colorToHex(deriveSetColor24(ms.colScore[1])) + "\",";
  j += "\"cN\":\"" + colorToHex(ms.colName) + "\",";
  j += "\"cL\":\"" + colorToHex(ms.colLine) + "\",";
  j += "\"br\":" + String(ms.brightness) + ",";
  j += "\"fm\":" + String(ms.fontMode) + ",";
  j += "\"bo\":" + String(ms.bestOf) + ",";
  j += "\"ws\":" + String(ws) + ",";
  j += "\"fs\":" + String(ms.firstServer) + ",";
  j += "\"ox\":" + String((int)ms.offsetX) + ",";
  j += "\"cp\":" + String((int)ms.clkPhase) + ",";
  j += "\"sA\":" + String(ms.score[0]) + ",\"sB\":" + String(ms.score[1]) + ",";
  j += "\"setA\":" + String(ms.set[0]) + ",\"setB\":" + String(ms.set[1]) + ",";
  j += "\"sw\":" + String(ms.swapped ? "true" : "false") + ",";
  j += "\"srv\":" + String(currentServerIdx()) + ",";
  j += "\"fin\":" + String(finished ? "true" : "false") + ",";
  j += "\"win\":" + String(wIdx) + ",";
  j += "\"cel\":" + String(ms.celebrating ? "true" : "false") + ",";
  j += "\"ms\":" + String(ms.matchStarted ? "true" : "false") + ",";
  j += "\"undo\":" + String(ms.canUndo ? "true" : "false") + ",";
  j += "\"al\":" + String(alertActive ? "true" : "false") + ",";
  j += "\"alTxt\":\"" + jsonEscape(alertActive ? ms.swapAlertReason : "") + "\"";
  j += "}";
  return j;
}

static void terapkanAksi(char aksi) {
  if (aksi == 'U') {
    if (ms.canUndo) {
      ms.score[0] = ms.undoSnap.score[0];
      ms.score[1] = ms.undoSnap.score[1];
      ms.set[0] = ms.undoSnap.set[0];
      ms.set[1] = ms.undoSnap.set[1];
      ms.swapped = ms.undoSnap.swapped;
      ms.decidingSwapped = ms.undoSnap.decidingSwapped;
      ms.celebrating = ms.undoSnap.celebrating;
      ms.winnerIdx = ms.undoSnap.winnerIdx;
      ms.firstServer = ms.undoSnap.firstServer;
      ms.swapAlertUntil = 0;
      ms.swapAlertReason[0] = '\0';
      ms.canUndo = false;
      stateDirty = true;
    }
    return;
  }

  if (aksi == 'W') {
    int ws = winSets();
    if (ms.set[0] >= ws || ms.set[1] >= ws) {
      saveUndo();
      ms.winnerIdx = (ms.set[0] >= ws) ? 0 : 1;
      ms.celebrating = true;
      ms.swapAlertUntil = 0;
      ms.swapAlertReason[0] = '\0';
      stateDirty = true;
    }
    return;
  }

  if (ms.celebrating) return;

  if (aksi == 'S') {
    saveUndo();
    ms.swapped = !ms.swapped;
    ms.swapAlertUntil = 0;
    stateDirty = true;
    return;
  }

  if (aksi == 'B') {
    int ws = winSets();
    if (ms.set[0] >= ws || ms.set[1] >= ws) return;
    saveUndo();
    ms.firstServer ^= 1;
    saveConfigPrefs();
    stateDirty = true;
    return;
  }

  int ws = winSets();
  bool finished = (ms.set[0] >= ws || ms.set[1] >= ws);
  int li = ms.swapped ? 1 : 0;
  int ri = ms.swapped ? 0 : 1;

  if ((aksi == 'L' || aksi == 'R') && finished) return;
  if (aksi == 'l' && ms.score[li] <= 0) return;
  if (aksi == 'r' && ms.score[ri] <= 0) return;

  saveUndo();
  ms.matchStarted = true;
  // Hentikan kedip alert jika wasit mulai menambah poin lagi
  ms.swapAlertUntil = 0;
  ms.swapAlertReason[0] = '\0';

  if (aksi == 'L') ms.score[li]++;
  else if (aksi == 'R') ms.score[ri]++;
  else if (aksi == 'l') ms.score[li]--;
  else if (aksi == 'r') ms.score[ri]--;

  // Set penentu (deuce set: 1-1 Bo3, 2-2 Bo5, 3-3 Bo7) -> tukar & kedip di skor 5!
  if (ms.set[0] == ws - 1 && ms.set[1] == ws - 1) {
    bool hit5 = (ms.score[0] >= 5 || ms.score[1] >= 5);
    if (hit5 && !ms.decidingSwapped) {
      ms.decidingSwapped = true;
      ms.swapped = !ms.swapped;
      strncpy(ms.swapAlertReason, "SET PENENTU SKOR 5 - TUKAR POSISI!", sizeof(ms.swapAlertReason) - 1);
      ms.swapAlertUntil = millis() + 7000;
    } else if (!hit5 && ms.decidingSwapped) {
      ms.decidingSwapped = false;
      ms.swapped = !ms.swapped;
      ms.swapAlertUntil = 0;
      ms.swapAlertReason[0] = '\0';
    }
  }

  // Cek akhir set (skor >= 11, selisih >= 2)
  if (aksi == 'L' || aksi == 'R') {
    if (ms.score[0] >= 11 && ms.score[0] - ms.score[1] >= 2) {
      ms.set[0]++;
      ms.score[0] = ms.score[1] = 0;
      if (ms.set[0] < ws) {
        ms.swapped = !ms.swapped;
        strncpy(ms.swapAlertReason, "SET BERAKHIR - TUKAR POSISI!", sizeof(ms.swapAlertReason) - 1);
        ms.swapAlertUntil = millis() + 7000;
      }
    } else if (ms.score[1] >= 11 && ms.score[1] - ms.score[0] >= 2) {
      ms.set[1]++;
      ms.score[0] = ms.score[1] = 0;
      if (ms.set[1] < ws) {
        ms.swapped = !ms.swapped;
        strncpy(ms.swapAlertReason, "SET BERAKHIR - TUKAR POSISI!", sizeof(ms.swapAlertReason) - 1);
        ms.swapAlertUntil = millis() + 7000;
      }
    }
  }

  stateDirty = true;
}

void peristiwa(uint8_t id, WStype_t jenis, uint8_t *data, size_t n) {
  if (otaInProgress) return;
  if (jenis == WStype_CONNECTED) {
    String j = buildStateJson((int)id, 0);
    kanal.sendTXT(id, j);
  } else if (jenis == WStype_TEXT && n == 1) {
    char aksi = (char)data[0];
    if (aksi == '?') { kanal.sendTXT(id, "!"); return; }
    if (!aksi || !strchr("LlRrSUBW", aksi)) return;
    uint32_t awal = micros();
    terapkanAksi(aksi);
    renderPanel();
    String j = buildStateJson((int)id, (uint32_t)(micros() - awal));
    kanal.broadcastTXT(j);
  }
}

// ===================== URL / JSON HELPERS =====================
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

static String urlDecode(const String& s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    if (c == '+') out += ' ';
    else if (c == '%' && i + 2 < s.length()) {
      int hi = hexVal(s[i + 1]), lo = hexVal(s[i + 2]);
      if (hi >= 0 && lo >= 0) { out += (char)((hi << 4) | lo); i += 2; }
      else out += c;
    } else out += c;
  }
  return out;
}

static String getFormParam(const String& body, const char* key) {
  String prefix = String(key) + "=";
  int start = 0;
  while (start <= (int)body.length()) {
    int amp = body.indexOf('&', start);
    String pair = (amp < 0) ? body.substring(start) : body.substring(start, amp);
    if (pair.startsWith(prefix)) return urlDecode(pair.substring(prefix.length()));
    if (amp < 0) break;
    start = amp + 1;
  }
  return "";
}

static String extractJsonStr(const String& json, const char* key) {
  String pat = "\"" + String(key) + "\"";
  int k = json.indexOf(pat);
  if (k < 0) return "";
  int colon = json.indexOf(':', k + pat.length());
  if (colon < 0) return "";
  int q1 = json.indexOf('"', colon + 1);
  if (q1 < 0) return "";
  String out;
  for (int i = q1 + 1; i < (int)json.length(); ++i) {
    char c = json[i];
    if (c == '\\' && i + 1 < (int)json.length()) { out += json[++i]; continue; }
    if (c == '"') break;
    out += c;
  }
  return out;
}

static long extractJsonInt(const String& json, const char* key) {
  String pat = "\"" + String(key) + "\"";
  int k = json.indexOf(pat);
  if (k < 0) return 0;
  int colon = json.indexOf(':', k + pat.length());
  if (colon < 0) return 0;
  int p = colon + 1;
  while (p < (int)json.length() && (json[p] == ' ' || json[p] == '\t')) p++;
  return json.substring(p).toInt();
}

static bool isNewerVersion(const String& remote, const String& local) {
  if (!remote.length() || remote == local) return false;
  int r1 = 0, r2 = 0, r3 = 0, l1 = 0, l2 = 0, l3 = 0;
  int rn = sscanf(remote.c_str(), "%d.%d.%d", &r1, &r2, &r3);
  int ln = sscanf(local.c_str(), "%d.%d.%d", &l1, &l2, &l3);
  if (rn >= 2 && ln >= 2) {
    if (r1 != l1) return r1 > l1;
    if (r2 != l2) return r2 > l2;
    return r3 > l3;
  }
  return remote != local;
}

static esp_err_t sendJson(httpd_req_t *req, const char* status, const String& body) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, body.c_str(), body.length());
}

static String readReqBody(httpd_req_t *req, size_t maxLen) {
  if (req->content_len <= 0 || (size_t)req->content_len > maxLen) return "";
  char *buf = (char*)malloc(req->content_len + 1);
  if (!buf) return "";
  int total = 0;
  while (total < req->content_len) {
    int r = httpd_req_recv(req, buf + total, req->content_len - total);
    if (r <= 0) {
      if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
      free(buf);
      return "";
    }
    total += r;
  }
  buf[total] = '\0';
  String res(buf);
  free(buf);
  return res;
}

// ===================== GITHUB CLOUD OTA TASK =====================
static void ghOtaTask(void *param) {
  (void)param;
  otaInProgress = true;
  ghOtaState = "downloading";
  ghOtaProgress = 0;
  ghOtaMsg = "Menghubungi GitHub...";

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(25000);
  http.setUserAgent("SkorPingpong-ESP32/" FW_VERSION);

  String url = ghDownloadUrl.length() ? ghDownloadUrl : String(GH_DEFAULT_BIN_URL);
  if (!http.begin(client, url)) {
    ghOtaState = "error";
    ghOtaMsg = "Gagal inisialisasi koneksi HTTPS";
    otaInProgress = false;
    vTaskDelete(nullptr);
    return;
  }

  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    ghOtaState = "error";
    ghOtaMsg = "GitHub HTTP " + String(code);
    http.end();
    otaInProgress = false;
    vTaskDelete(nullptr);
    return;
  }

  int totalLen = http.getSize();
  if (totalLen <= 0 || (size_t)totalLen > ESP.getFreeSketchSpace()) {
    ghOtaState = "error";
    ghOtaMsg = "Ukuran firmware tidak valid / melebihi slot OTA";
    http.end();
    otaInProgress = false;
    vTaskDelete(nullptr);
    return;
  }

  uint8_t *buf = (uint8_t*)malloc(4096);
  if (!buf) {
    ghOtaState = "error";
    ghOtaMsg = "Memori tidak cukup";
    http.end();
    otaInProgress = false;
    vTaskDelete(nullptr);
    return;
  }

  WiFiClient *stream = http.getStreamPtr();
  size_t written = 0;
  bool started = false;
  uint32_t lastDataMs = millis();

  while (written < (size_t)totalLen) {
    size_t avail = stream->available();
    if (avail > 0) {
      size_t toRead = avail > 4096 ? 4096 : avail;
      int r = stream->readBytes(buf, toRead);
      if (r > 0) {
        lastDataMs = millis();
        if (!started) {
          if (buf[0] != 0xE9) {
            ghOtaState = "error";
            ghOtaMsg = "File dari GitHub bukan binary ESP32 valid";
            free(buf);
            http.end();
            otaInProgress = false;
            vTaskDelete(nullptr);
            return;
          }
          if (!Update.begin((size_t)totalLen, U_FLASH)) {
            ghOtaState = "error";
            ghOtaMsg = String("Update.begin gagal: ") + Update.errorString();
            free(buf);
            http.end();
            otaInProgress = false;
            vTaskDelete(nullptr);
            return;
          }
          started = true;
        }
        if (Update.write(buf, r) != (size_t)r) {
          ghOtaState = "error";
          ghOtaMsg = String("Update.write gagal: ") + Update.errorString();
          Update.abort();
          free(buf);
          http.end();
          otaInProgress = false;
          vTaskDelete(nullptr);
          return;
        }
        written += r;
        ghOtaProgress = (int)((written * 100ULL) / (uint64_t)totalLen);
        ghOtaMsg = "Mengunduh firmware: " + String(ghOtaProgress) + "%";
      }
    } else {
      if (!http.connected() || millis() - lastDataMs > 20000) {
        ghOtaState = "error";
        ghOtaMsg = "Koneksi terputus / timeout saat unduh";
        if (started) Update.abort();
        free(buf);
        http.end();
        otaInProgress = false;
        vTaskDelete(nullptr);
        return;
      }
      vTaskDelay(pdMS_TO_TICKS(10));
    }
  }

  free(buf);
  http.end();

  if (!Update.end(true)) {
    ghOtaState = "error";
    ghOtaMsg = String("Update.end gagal: ") + Update.errorString();
    otaInProgress = false;
    vTaskDelete(nullptr);
    return;
  }

  ghOtaProgress = 100;
  ghOtaState = "done";
  ghOtaMsg = "Update berhasil! ESP32 akan restart...";
  pendingRestart = true;
  restartAt = millis() + 1800;
  vTaskDelete(nullptr);
}

// Web UI GZIP dimuat dari webui_gz.h (sumber: webui.html)

// ===================== SMART CAPTIVE DNS =====================
// Hanya jawab 192.168.4.1 untuk domain captive portal & lokal;
// domain aplikasi background (WA/Play/YouTube) langsung dibalas NXDOMAIN
// supaya tidak membanjiri socket TCP port 80/443 ESP32!
static bool isCaptiveOrLocalHost(const char* host) {
  return strstr(host, "connectivitycheck") != nullptr ||
         strstr(host, "clients3.google") != nullptr ||
         strstr(host, "clients.l.google") != nullptr ||
         strstr(host, "captive.apple") != nullptr ||
         strstr(host, "msftconnecttest") != nullptr ||
         strstr(host, "msftncsi") != nullptr ||
         strstr(host, "detectportal.firefox") != nullptr ||
         strstr(host, "skor-pingpong") != nullptr ||
         strstr(host, "pingpong.local") != nullptr;
}

static bool processSmartDns() {
  int pktLen = dnsUdp.parsePacket();
  if (pktLen < 12) {
    if (pktLen > 0) dnsUdp.flush();
    return false;
  }
  uint8_t buf[256];
  int len = dnsUdp.read(buf, sizeof(buf) - 16);
  if (len < 12) return true;
  if (buf[2] & 0x80) return true; // Abaikan packet response

  // Parse QNAME
  char host[128];
  int hLen = 0, pos = 12;
  while (pos < len && buf[pos] != 0) {
    uint8_t lab = buf[pos++];
    if (lab > 63 || pos + lab > len) return true;
    if (hLen > 0 && hLen < (int)sizeof(host) - 1) host[hLen++] = '.';
    for (uint8_t i = 0; i < lab; ++i) {
      char c = (char)buf[pos++];
      if (c >= 'A' && c <= 'Z') c += 32;
      if (hLen < (int)sizeof(host) - 1) host[hLen++] = c;
    }
  }
  host[hLen] = '\0';
  if (pos >= len) return true;
  pos++; // skip 0x00 terminator
  if (pos + 4 > len) return true;

  uint16_t qType = ((uint16_t)buf[pos] << 8) | buf[pos + 1];
  int qEnd = pos + 4;

  // Reset NSCOUNT & ARCOUNT
  buf[8] = buf[9] = buf[10] = buf[11] = 0;

  int respLen = qEnd;
  if (qType == 1 && isCaptiveOrLocalHost(host) && (qEnd + 16 <= (int)sizeof(buf))) {
    // Reply A record -> AP IP (192.168.4.1)
    buf[2] = 0x81; buf[3] = 0x80; // QR=1, RD=1, RA=1, NoError
    buf[6] = 0x00; buf[7] = 0x01; // ANCOUNT = 1
    IPAddress ip = WiFi.softAPIP();
    uint8_t ans[16] = {
      0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01,
      0x00, 0x00, 0x00, 0x3C, 0x00, 0x04,
      ip[0], ip[1], ip[2], ip[3]
    };
    memcpy(buf + qEnd, ans, 16);
    respLen = qEnd + 16;
  } else {
    // Reply NXDOMAIN langsung agar app background HP berhenti spam koneksi
    buf[2] = 0x81; buf[3] = 0x83; // QR=1, RD=1, RA=1, NXDOMAIN
    buf[6] = 0x00; buf[7] = 0x00; // ANCOUNT = 0
  }

  dnsUdp.beginPacket(dnsUdp.remoteIP(), dnsUdp.remotePort());
  dnsUdp.write(buf, respLen);
  dnsUdp.endPacket();
  return true;
}

// ===================== HTTP HANDLERS =====================
static esp_err_t buka(httpd_req_t *req) {
  static const char etag[] = "\"v" FW_VERSION "\"";
  char inm[32] = {0};
  if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK &&
      strcmp(inm, etag) == 0) {
    httpd_resp_set_status(req, "304 Not Modified");
    httpd_resp_set_hdr(req, "ETag", etag);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, nullptr, 0);
  }
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(req, "ETag", etag);
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, (const char*)HALAMAN_GZ, HALAMAN_GZ_LEN);
}

static esp_err_t faviconEmpty(httpd_req_t *req) {
  httpd_resp_set_status(req, "204 No Content");
  httpd_resp_set_hdr(req, "Cache-Control", "public, max-age=86400");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t captiveProbe(httpd_req_t *req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t captiveRedirect(httpd_req_t *req, httpd_err_code_t err) {
  (void)err;
  return captiveProbe(req);
}

static esp_err_t apiMatchSetup(httpd_req_t *req) {
  String body = readReqBody(req, 1024);
  if (!body.length()) return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"Data kosong\"}");

  sanitizeName(getFormParam(body, "nameA"), ms.name[0], "PEMAIN A");
  sanitizeName(getFormParam(body, "nameB"), ms.name[1], "PEMAIN B");
  ms.colScore[0] = parseHexColor(getFormParam(body, "colA"), ms.colScore[0]);
  ms.colScore[1] = parseHexColor(getFormParam(body, "colB"), ms.colScore[1]);
  ms.colName     = parseHexColor(getFormParam(body, "colName"), ms.colName);
  ms.colLine     = parseHexColor(getFormParam(body, "colLine"), ms.colLine);

  int bo = getFormParam(body, "bestOf").toInt();
  if (bo == 3 || bo == 5 || bo == 7) ms.bestOf = (uint8_t)bo;

  int fs = getFormParam(body, "firstSrv").toInt();
  ms.firstServer = (fs == 1) ? 1 : 0;

  int br = getFormParam(body, "bright").toInt();
  if (br >= 15 && br <= 100) ms.brightness = (uint8_t)br;

  int fm = getFormParam(body, "font").toInt();
  ms.fontMode = (fm == 1) ? 1 : 0;

  bool doReset = (getFormParam(body, "reset") == "1");
  if (doReset) {
    ms.score[0] = ms.score[1] = 0;
    ms.set[0] = ms.set[1] = 0;
    ms.swapped = false;
    ms.decidingSwapped = false;
    ms.swapAlertUntil = 0;
    ms.swapAlertReason[0] = '\0';
    ms.celebrating = false;
    ms.winnerIdx = -1;
    ms.canUndo = false;
    ms.matchStarted = true;
  }

  saveConfigPrefs();
  applyBrightness();
  stateDirty = true;
  wsBroadcastNeeded = true;
  return sendJson(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t apiWifiStatus(httpd_req_t *req) {
  bool conn = (WiFi.status() == WL_CONNECTED);
  if (conn) staConnecting = false;
  else if (staConnecting && (millis() - staConnectStart > 15000)) staConnecting = false;

  String json = "{";
  json += "\"apSsid\":\"" + jsonEscape(apSsid) + "\",";
  json += "\"apIp\":\"" + WiFi.softAPIP().toString() + "\",";
  json += "\"staConnected\":" + String(conn ? "true" : "false") + ",";
  json += "\"staConnecting\":" + String(staConnecting ? "true" : "false") + ",";
  json += "\"staSsid\":\"" + jsonEscape(conn ? WiFi.SSID() : "") + "\",";
  json += "\"savedSsid\":\"" + jsonEscape(staSsid) + "\",";
  json += "\"staIp\":\"" + (conn ? WiFi.localIP().toString() : String("")) + "\",";
  json += "\"rssi\":" + String(conn ? WiFi.RSSI() : 0) + ",";
  json += "\"fwVersion\":\"" FW_VERSION "\",";
  json += "\"freeSketchSpace\":" + String(ESP.getFreeSketchSpace());
  json += "}";
  return sendJson(req, "200 OK", json);
}

static esp_err_t apiWifiScan(httpd_req_t *req) {
  char query[64] = {0};
  bool forceStart = false;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    char val[8] = {0};
    if (httpd_query_key_value(query, "start", val, sizeof(val)) == ESP_OK && val[0] == '1') forceStart = true;
  }
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) return sendJson(req, "200 OK", "{\"scanning\":true,\"networks\":[]}");
  if (forceStart || n == WIFI_SCAN_FAILED) {
    if (n >= 0) WiFi.scanDelete();
    WiFi.scanNetworks(true, false, false, 80);
    return sendJson(req, "200 OK", "{\"scanning\":true,\"networks\":[]}");
  }

  struct NetInfo { String ssid; int32_t rssi; bool open; };
  NetInfo list[25];
  int count = 0;
  for (int i = 0; i < n; ++i) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;
    int32_t r = WiFi.RSSI(i);
    bool isOpen = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    int dup = -1;
    for (int j = 0; j < count; ++j) if (list[j].ssid == s) { dup = j; break; }
    if (dup >= 0) {
      if (r > list[dup].rssi) { list[dup].rssi = r; list[dup].open = isOpen; }
    } else if (count < 25) {
      list[count++] = {s, r, isOpen};
    }
  }
  WiFi.scanDelete();

  for (int i = 0; i < count - 1; ++i)
    for (int j = i + 1; j < count; ++j)
      if (list[j].rssi > list[i].rssi) { NetInfo tmp = list[i]; list[i] = list[j]; list[j] = tmp; }

  String json = "{\"scanning\":false,\"networks\":[";
  for (int i = 0; i < count; ++i) {
    if (i > 0) json += ",";
    json += "{\"ssid\":\"" + jsonEscape(list[i].ssid) + "\",\"rssi\":" + String(list[i].rssi) +
            ",\"open\":" + String(list[i].open ? "true" : "false") + "}";
  }
  json += "]}";
  return sendJson(req, "200 OK", json);
}

static esp_err_t apiWifiConnect(httpd_req_t *req) {
  String body = readReqBody(req, 512);
  if (!body.length()) return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"Data tidak valid\"}");
  String newSsid = getFormParam(body, "ssid");
  String newPass = getFormParam(body, "pass");
  newSsid.trim();
  if (!newSsid.length() || newSsid.length() > 32 || newPass.length() > 64) {
    return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"SSID/Password tidak valid\"}");
  }
  staSsid = newSsid;
  staPass = newPass;
  prefs.begin("wifi", false);
  prefs.putString("ssid", staSsid);
  prefs.putString("pass", staPass);
  prefs.end();

  WiFi.disconnect(false, false);
  WiFi.begin(staSsid.c_str(), staPass.c_str());
  staConnecting = true;
  staConnectStart = millis();
  return sendJson(req, "200 OK", "{\"ok\":true,\"msg\":\"Menghubungkan ke " + jsonEscape(staSsid) + "...\"}");
}

static esp_err_t apiWifiDisconnect(httpd_req_t *req) {
  staSsid = "";
  staPass = "";
  staConnecting = false;
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  WiFi.disconnect(false, false);
  return sendJson(req, "200 OK", "{\"ok\":true,\"msg\":\"Koneksi WiFi diputuskan & kredensial dihapus.\"}");
}

static esp_err_t apiOtaCheck(httpd_req_t *req) {
  if (WiFi.status() != WL_CONNECTED) {
    return sendJson(req, "200 OK", "{\"ok\":false,\"msg\":\"ESP32 belum terhubung ke WiFi internet.\"}");
  }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(12000);
  http.setUserAgent("SkorPingpong-ESP32/" FW_VERSION);

  if (!http.begin(client, GH_MANIFEST_URL)) {
    return sendJson(req, "200 OK", "{\"ok\":false,\"msg\":\"Gagal membuka koneksi HTTPS.\"}");
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    return sendJson(req, "200 OK", "{\"ok\":false,\"msg\":\"Gagal cek GitHub (HTTP " + String(code) + "). Pastikan sudah ada Release.\"}");
  }
  String payload = http.getString();
  http.end();

  String latest = extractJsonStr(payload, "version");
  String notes = extractJsonStr(payload, "notes");
  String url = extractJsonStr(payload, "url");
  long sz = extractJsonInt(payload, "size");
  if (!latest.length()) {
    return sendJson(req, "200 OK", "{\"ok\":false,\"msg\":\"Format version.json tidak valid.\"}");
  }
  ghDownloadUrl = url.length() ? url : String(GH_DEFAULT_BIN_URL);
  bool avail = isNewerVersion(latest, FW_VERSION);

  String json = "{\"ok\":true,\"current\":\"" FW_VERSION "\",\"latest\":\"" + jsonEscape(latest) +
                "\",\"updateAvailable\":" + String(avail ? "true" : "false") +
                ",\"notes\":\"" + jsonEscape(notes) + "\",\"size\":" + String(sz) + "}";
  return sendJson(req, "200 OK", json);
}

static esp_err_t apiOtaGithub(httpd_req_t *req) {
  if (WiFi.status() != WL_CONNECTED) {
    return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"ESP32 belum terhubung ke WiFi internet\"}");
  }
  if (otaInProgress) {
    return sendJson(req, "409 Conflict", "{\"ok\":false,\"msg\":\"Proses OTA sedang berjalan\"}");
  }
  ghOtaState = "downloading";
  ghOtaProgress = 0;
  ghOtaMsg = "Memulai unduhan dari GitHub...";
  BaseType_t ok = xTaskCreatePinnedToCore(ghOtaTask, "gh_ota", 12288, nullptr, 1, nullptr, 1);
  if (ok != pdPASS) {
    ghOtaState = "error";
    ghOtaMsg = "Gagal membuat task OTA";
    return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Gagal membuat task OTA\"}");
  }
  return sendJson(req, "200 OK", "{\"ok\":true,\"msg\":\"Unduhan dimulai\"}");
}

static esp_err_t apiOtaProgress(httpd_req_t *req) {
  String json = "{\"state\":\"" + jsonEscape(ghOtaState) + "\",\"progress\":" + String(ghOtaProgress) +
                ",\"msg\":\"" + jsonEscape(ghOtaMsg) + "\"}";
  return sendJson(req, "200 OK", json);
}

static esp_err_t apiOtaUpload(httpd_req_t *req) {
  size_t totalLen = req->content_len;
  if (totalLen == 0) return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"File firmware kosong\"}");
  if (totalLen > ESP.getFreeSketchSpace()) return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"Ukuran file melebihi ruang OTA\"}");

  uint8_t *buf = (uint8_t*)malloc(4096);
  if (!buf) return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Memori tidak cukup\"}");

  otaInProgress = true;
  bool started = false;
  size_t remaining = totalLen;
  int timeouts = 0;

  while (remaining > 0) {
    size_t toRead = remaining > 4096 ? 4096 : remaining;
    int r = httpd_req_recv(req, (char*)buf, toRead);
    if (r == HTTPD_SOCK_ERR_TIMEOUT) {
      if (++timeouts > 10) {
        if (started) Update.abort();
        otaInProgress = false; free(buf);
        return sendJson(req, "408 Request Timeout", "{\"ok\":false,\"msg\":\"Timeout saat menerima firmware\"}");
      }
      continue;
    }
    if (r <= 0) {
      if (started) Update.abort();
      otaInProgress = false; free(buf);
      return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Koneksi terputus saat upload\"}");
    }
    timeouts = 0;

    if (!started) {
      if (buf[0] != 0xE9) {
        otaInProgress = false; free(buf);
        return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"File bukan binary aplikasi ESP32 (.bin) yang valid\"}");
      }
      if (!Update.begin(totalLen, U_FLASH)) {
        String err = Update.errorString();
        otaInProgress = false; free(buf);
        return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Update.begin gagal: " + jsonEscape(err) + "\"}");
      }
      started = true;
    }

    if (Update.write(buf, r) != (size_t)r) {
      String err = Update.errorString();
      Update.abort(); otaInProgress = false; free(buf);
      return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Update.write gagal: " + jsonEscape(err) + "\"}");
    }
    remaining -= r;
  }

  free(buf);
  if (!Update.end(true)) {
    String err = Update.errorString();
    otaInProgress = false;
    return sendJson(req, "500 Internal Server Error", "{\"ok\":false,\"msg\":\"Update.end gagal: " + jsonEscape(err) + "\"}");
  }

  pendingRestart = true;
  restartAt = millis() + 1200;
  return sendJson(req, "200 OK", "{\"ok\":true,\"msg\":\"Firmware berhasil diunggah! ESP32 akan restart...\"}");
}

static esp_err_t apiPanelCalib(httpd_req_t *req) {
  String body = readReqBody(req, 256);
  if (!body.length()) return sendJson(req, "400 Bad Request", "{\"ok\":false,\"msg\":\"Data kosong\"}");
  bool needRestart = false;

  String oxStr = getFormParam(body, "ox");
  if (oxStr.length() > 0) {
    int ox = constrain(oxStr.toInt(), -4, 4);
    ms.offsetX = (int8_t)ox;
    if (display) display->clearScreen();
    prevFbValid = false;
    stateDirty = true;
    wsBroadcastNeeded = true;
  }

  String cpStr = getFormParam(body, "cp");
  if (cpStr.length() > 0) {
    uint8_t newCp = cpStr.toInt() ? 1 : 0;
    if (newCp != ms.clkPhase) {
      ms.clkPhase = newCp;
      needRestart = true;
    }
  }

  saveConfigPrefs();
  if (needRestart) {
    pendingRestart = true;
    restartAt = millis() + 900;
    return sendJson(req, "200 OK", "{\"ok\":true,\"restarting\":true,\"msg\":\"Clock Phase diubah, ESP32 restart...\"}");
  }
  String sign = (ms.offsetX > 0) ? "+" : "";
  return sendJson(req, "200 OK", "{\"ok\":true,\"restarting\":false,\"msg\":\"Geser X diatur ke " + sign + String((int)ms.offsetX) + " LED.\"}");
}

// ===================== SETUP & LOOP =====================
void setup() {
  Serial.begin(115200);
  memset(&ms, 0, sizeof(ms));
  ms.winnerIdx = -1;
  loadConfigPrefs();

  HUB75_I2S_CFG config(PANEL_WIDTH, PANEL_HEIGHT, PANEL_CHAIN);
  config.gpio = pins;
  config.clkphase = (ms.clkPhase != 0);
  display = new MatrixPanel_I2S_DMA(config);
  if (!display->begin()) { Serial.println("Panel gagal"); return; }
  applyBrightness();
  display->clearScreen();
  prevFbValid = false;
  renderPanel();

  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);
  if (!WiFi.softAP(apSsid, apPass, 6, 0, 4)) { Serial.println("WiFi AP gagal"); return; }
  WiFi.setSleep(false);

  dnsUdp.begin(53);

  prefs.begin("wifi", true);
  staSsid = prefs.getString("ssid", "");
  staPass = prefs.getString("pass", "");
  prefs.end();
  if (staSsid.length() > 0) {
    Serial.printf("Menghubungkan ke WiFi tersimpan: %s\n", staSsid.c_str());
    WiFi.begin(staSsid.c_str(), staPass.c_str());
    staConnecting = true;
    staConnectStart = millis();
  }

  ArduinoOTA.setHostname("skor-pingpong");
  ArduinoOTA.onStart([]() { otaInProgress = true; });
  ArduinoOTA.onEnd([]() { otaInProgress = false; });
  ArduinoOTA.onError([](ota_error_t error) { (void)error; otaInProgress = false; });
  ArduinoOTA.begin();

  kanal.begin();
  kanal.onEvent(peristiwa);

  httpd_handle_t server = nullptr;
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.lru_purge_enable = true;
  cfg.max_open_sockets = 10;
  cfg.max_uri_handlers = 20;
  cfg.stack_size = 10240;
  cfg.recv_wait_timeout = 3;
  cfg.send_wait_timeout = 5;

  httpd_uri_t uris[] = {
    { "/",                     HTTP_GET,  buka,              nullptr },
    { "/favicon.ico",          HTTP_GET,  faviconEmpty,      nullptr },
    { "/generate_204",         HTTP_GET,  captiveProbe,      nullptr },
    { "/gen_204",              HTTP_GET,  captiveProbe,      nullptr },
    { "/hotspot-detect.html",  HTTP_GET,  captiveProbe,      nullptr },
    { "/connecttest.txt",      HTTP_GET,  captiveProbe,      nullptr },
    { "/ncsi.txt",             HTTP_GET,  captiveProbe,      nullptr },
    { "/api/match/setup",      HTTP_POST, apiMatchSetup,     nullptr },
    { "/api/panel/calib",      HTTP_POST, apiPanelCalib,     nullptr },
    { "/api/wifi/status",      HTTP_GET,  apiWifiStatus,     nullptr },
    { "/api/wifi/scan",        HTTP_GET,  apiWifiScan,       nullptr },
    { "/api/wifi/connect",     HTTP_POST, apiWifiConnect,    nullptr },
    { "/api/wifi/disconnect",  HTTP_POST, apiWifiDisconnect, nullptr },
    { "/api/ota",              HTTP_POST, apiOtaUpload,      nullptr },
    { "/api/ota/check",        HTTP_GET,  apiOtaCheck,       nullptr },
    { "/api/ota/github",       HTTP_POST, apiOtaGithub,      nullptr },
    { "/api/ota/progress",     HTTP_GET,  apiOtaProgress,    nullptr }
  };

  if (httpd_start(&server, &cfg) != ESP_OK) { Serial.println("HTTP gagal"); return; }
  for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
    if (httpd_register_uri_handler(server, &uris[i]) != ESP_OK) {
      Serial.println("URI gagal");
      return;
    }
  }
  httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, captiveRedirect);

  Serial.print("FW v" FW_VERSION " | AP IP: ");
  Serial.println(WiFi.softAPIP());
  aktif = true;
}

void loop() {
  if (pendingRestart && (int32_t)(millis() - restartAt) >= 0) {
    ESP.restart();
  }
  if (staConnecting) {
    if (WiFi.status() == WL_CONNECTED) {
      staConnecting = false;
      WiFi.setSleep(false);
      Serial.print("STA IP: ");
      Serial.println(WiFi.localIP());
    } else if (millis() - staConnectStart > 15000) {
      staConnecting = false;
      WiFi.disconnect(false, false);
      Serial.println("STA timeout, AP tetap stabil");
    }
  }
  if (aktif && !otaInProgress) {
    for (int k = 0; k < 8 && processSmartDns(); ++k) {}
    kanal.loop();
    if (WiFi.status() == WL_CONNECTED) ArduinoOTA.handle();

    if (wsBroadcastNeeded) {
      wsBroadcastNeeded = false;
      String j = buildStateJson(-1, 0);
      kanal.broadcastTXT(j);
    }

    uint32_t now = millis();
    if (now - lastAnimMs >= 140) {
      lastAnimMs = now;
      animTick++;
      stateDirty = true;
    }
    if (stateDirty) {
      renderPanel();
    }
  }
  delay(1);
}
