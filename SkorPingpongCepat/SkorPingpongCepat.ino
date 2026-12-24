#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <ArduinoOTA.h>
#include <esp_http_server.h>
#include <WebSocketsServer.h> // WebSockets oleh Markus Sattler
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

// ===================== VERSI & GITHUB OTA =====================
#define FW_VERSION "2.0.0"
#define GH_MANIFEST_URL "https://github.com/zufar1228/scorboard-pingpong/releases/latest/download/version.json"
#define GH_DEFAULT_BIN_URL "https://github.com/zufar1228/scorboard-pingpong/releases/latest/download/firmware.bin"

// ===================== AP & JARINGAN =====================
const char* apSsid = "SKOR_PINGPONG";
const char* apPass = "pingpong123";
WebSocketsServer kanal(81);
DNSServer dnsServer;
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

static void drawCelebration() {
  static const uint32_t rainbow[5] = {0xFF3355, 0xFFBB00, 0x22EE88, 0x33BBFF, 0xEE55FF};
  for (int x = 0; x < 64; x += 2) {
    uint16_t c = rgb24To565(rainbow[(x + animTick) % 5]);
    fbPx(x, 0, c);
    fbPx(63 - x, 31, c);
  }
  for (int y = 0; y < 32; y += 2) {
    uint16_t c = rgb24To565(rainbow[(y + animTick) % 5]);
    fbPx(0, y, c);
    fbPx(63, 31 - y, c);
  }
  for (int i = 0; i < 18; ++i) {
    int sx = ((int)sparks[i].x + (int)animTick * sparks[i].vx + 6400) % 62 + 1;
    int sy = ((int)sparks[i].y + (int)animTick * sparks[i].vy + 3200) % 30 + 1;
    fbPx(sx, sy, rgb24To565(sparks[i].col));
  }
  uint16_t hdrCol = ((animTick % 4) < 2) ? rgb24To565(0xFFD700) : rgb24To565(0xFFFFFF);
  fbText(17, 3, "JUARA!", hdrCol, 1, 1, 1, 62);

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
  char stxt[12];
  snprintf(stxt, sizeof(stxt), "%d-%d", ms.set[0], ms.set[1]);
  int sPx = strlen(stxt) * 5 - 1;
  fbText((64 - sPx) / 2, 24, stxt, rgb24To565(0x93DFDC), 1, 1, 2, 60);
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
      if (srvLeft) fbRect(0, 1, 2, 2, bCol);
      else         fbRect(62, 1, 2, 2, bCol);
    }
  }

  // Diff-flush: hanya pixel yang berubah -> nol flicker!
  for (int y = 0; y < PANEL_HEIGHT; ++y) {
    for (int x = 0; x < PANEL_WIDTH; ++x) {
      uint16_t c = fb[y][x];
      if (!prevFbValid || prevFb[y][x] != c) {
        display->drawPixel(x, y, c);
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
    if (!aksi || !strchr("LlRrSUW", aksi)) return;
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

// ===================== HALAMAN WEB UI =====================
static const char halaman[] PROGMEM = R"HTML(
<!doctype html><html lang="id"><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Skor Pingpong</title>
<style>
*{box-sizing:border-box}body{background:#141920;color:#fff;font:15px Arial,sans-serif;text-align:center;max-width:560px;margin:auto;padding:12px}
h1{font-size:19px;margin:4px 0 4px}main{display:grid;grid-template-columns:1fr 1fr;gap:10px}
section{background:#222b36;border-radius:16px;padding:10px 8px}
.srv{height:16px;font-size:11px;font-weight:bold;color:#ffdd44;letter-spacing:.4px}
.nm{font-size:13px;font-weight:bold;letter-spacing:.6px;color:#e6eef7;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
b.sc{display:block;font-size:clamp(48px,17vw,86px);font-variant-numeric:tabular-nums;line-height:1.05;margin:4px 0}
button{touch-action:manipulation;user-select:none;border:0;border-radius:12px;width:100%;font:bold 32px Arial;padding:11px;margin-top:8px;background:#087950;color:#fff;cursor:pointer}
button:active{filter:brightness(1.3)}button:disabled{opacity:.4;cursor:not-allowed}
.minus{background:#aa3341}
#status{color:#93dfdc;font-size:13px;margin:4px 0 8px}small{color:#9cb0c5;font-size:12px}
h2{margin:12px 0 6px;font-size:20px}
.alert{display:none;background:#f59e0b;color:#111;font-weight:bold;font-size:13px;padding:9px 10px;border-radius:12px;margin-bottom:10px;animation:bl 1s infinite}
@keyframes bl{50%{opacity:.55}}
.boxWin,.boxCel{display:none;background:#222b36;border:1.5px solid #fbbf24;border-radius:16px;padding:12px;margin-bottom:10px}
.boxCel{background:#1b2c23;border-color:#34d399}
.btnWin{background:#fbbf24;color:#141920;font-size:15px;padding:12px}
.btnNew{background:#087950;color:#fff;font-size:14px;padding:11px}
.ctrlRow{display:grid;grid-template-columns:1fr 1fr 1fr;gap:8px;margin-top:8px}
.ctrlRow button{font:bold 13px Arial;padding:10px 6px;margin:0}
.btnBlue{background:#1d6fa5}.btnAmber{background:#d97706}.btnGray{background:#334155}
#btnMenu{margin-top:14px;background:#1c242e;color:#8fa3b8;font:600 13px Arial;padding:9px 12px;border:1px solid #2e3b4b}
#panelOta{display:none;text-align:left;background:#1b232d;border:1px solid #2e3b4b;border-radius:16px;padding:13px;margin-top:10px}
#panelOta.open{display:block}
.hd{display:flex;justify-content:space-between;align-items:center;margin-bottom:8px}
.hd h3{margin:0;font-size:15px;color:#93dfdc}
.btnSm{width:auto;font:600 12px Arial;padding:7px 10px;margin:0;border-radius:8px;background:#2c3949;color:#e6eef7}
.card{background:#222b36;border-radius:12px;padding:11px;margin-top:9px}
.card h4{margin:0 0 7px;font-size:13px;color:#ffd272}
.kv{font-size:12px;color:#cfd9e6;line-height:1.55}
.kv span{color:#93dfdc;font-weight:bold}
.row2{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:8px}
.row2 button{font:600 13px Arial;padding:9px;margin:0}
.row3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:6px;margin-top:4px}
.btnRed{background:#9e3340}.btnGreen{background:#0b7d53}
label{display:block;font-size:12px;color:#a8b8ca;margin:7px 0 3px}
input[type=text],input[type=password],input[type=file],select{width:100%;padding:8px 9px;border-radius:8px;border:1px solid #39485b;background:#141920;color:#fff;font-size:13px}
.pwWrap{display:flex;gap:6px}.pwWrap input{flex:1}
#wifiList{max-height:150px;overflow-y:auto;margin-top:6px;display:flex;flex-direction:column;gap:5px}
.net{display:flex;justify-content:space-between;align-items:center;background:#171e26;border:1px solid #2c3847;border-radius:8px;padding:7px 9px;font-size:12px;cursor:pointer}
.net .meta{color:#8fa3b8;font-size:11px;white-space:nowrap;margin-left:8px}
.msg{font-size:12px;margin-top:7px;color:#93dfdc;min-height:16px}.msg.err{color:#ff8a93}
.bar{width:100%;height:11px;background:#141920;border-radius:6px;overflow:hidden;margin-top:7px;border:1px solid #324153;display:none}
.bar>div{height:100%;width:0%;background:#18a974;transition:width .15s}
.hint{font-size:12px;color:#9cb0c5;line-height:1.4;margin:0 0 7px}
/* Modal Setup Pertandingan */
.modal{display:none;position:fixed;inset:0;background:rgba(0,0,0,.78);z-index:50;padding:14px;overflow-y:auto;text-align:left}
.modal.open{display:flex;align-items:center;justify-content:center}
.mbox{background:#1b232d;border:1px solid #3a4a5e;border-radius:16px;padding:14px;width:100%;max-width:460px}
.cPick{display:flex;align-items:center;justify-content:space-between;background:#222b36;padding:6px 9px;border-radius:8px;font-size:12px;margin:0}
.cPick input[type=color]{width:30px;height:24px;border:0;background:transparent;padding:0;cursor:pointer}
.rad{display:flex;align-items:center;justify-content:center;gap:5px;background:#222b36;padding:7px 6px;border-radius:8px;font-size:12px;margin:0;cursor:pointer}
.sw{display:inline-block;width:12px;height:12px;border-radius:3px;vertical-align:middle;margin-left:3px;border:1px solid #556}
</style>

<h1>PAPAN SKOR PINGPONG</h1>
<p id="status" role="status">Menghubungkan…</p>
<div id="swapAlert" class="alert">⇄ TUKAR POSISI PEMAIN!</div>

<div id="boxWin" class="boxWin">
  <div style="font-size:12px;color:#fcd34d;font-weight:bold">PERTANDINGAN SELESAI</div>
  <button id="btnConfirmWin" class="btnWin" type="button">🏆 KONFIRMASI KEMENANGAN</button>
  <div style="font-size:11px;color:#9cb0c5;margin-top:6px">Tekan Undo / (−) jika perlu revisi sebelum konfirmasi.</div>
</div>

<div id="boxCel" class="boxCel">
  <div style="font-size:14px;color:#6ee7b7;font-weight:bold">🎉 PERAYAAN KEMENANGAN AKTIF</div>
  <div id="celInfo" style="font-size:12px;color:#d1fae5;margin:6px 0"></div>
  <button id="btnCelNew" class="btnNew" type="button">▶ MULAI PERTANDINGAN BARU</button>
</div>

<div id="scoreArea">
  <main>
    <section>
      <div id="srvL" class="srv"></div>
      <div id="nmL" class="nm">KIRI</div>
      <b id="scL" class="sc">–</b>
      <button disabled data-a="L">+</button>
      <button disabled class="minus" data-a="l">−</button>
    </section>
    <section>
      <div id="srvR" class="srv"></div>
      <div id="nmR" class="nm">KANAN</div>
      <b id="scR" class="sc">–</b>
      <button disabled data-a="R">+</button>
      <button disabled class="minus" data-a="r">−</button>
    </section>
  </main>
  <h2>SET <span id="setL">–</span> – <span id="setR">–</span></h2>
  <small id="waktu"></small>
  <div class="ctrlRow">
    <button id="btnNewMatch" class="btnGreen" type="button">▶ Match Baru</button>
    <button id="btnSwap" class="btnBlue" disabled data-a="S">⇄ Tukar Sisi</button>
    <button id="btnUndo" class="btnAmber" disabled data-a="U">↩ Undo</button>
  </div>
</div>

<button id="btnMenu" type="button">⚙ Menu WiFi &amp; Update Firmware (OTA)</button>

<div id="panelOta" aria-hidden="true">
  <div class="hd">
    <h3>WiFi &amp; Update Firmware (v<span id="fwVer">–</span>)</h3>
    <button id="btnTutup" class="btnSm" type="button">Tutup ✕</button>
  </div>

  <div class="card">
    <h4>Status Jaringan</h4>
    <div class="kv">
      AP ESP32: <span id="stAp">SKOR_PINGPONG (192.168.4.1)</span><br>
      WiFi Internet (STA): <span id="stSta">Memuat…</span><br>
      IP WiFi Router: <span id="stIp">–</span>
    </div>
  </div>

  <div class="card">
    <div class="hd" style="margin-bottom:4px">
      <h4 style="margin:0">WiFi Tersedia</h4>
      <button id="btnScan" class="btnSm" type="button">Pindai WiFi</button>
    </div>
    <div id="wifiList"><small>Tekan "Pindai WiFi" untuk melihat jaringan tersedia.</small></div>
    <label for="inSsid">SSID WiFi</label>
    <input id="inSsid" type="text" placeholder="Pilih dari daftar atau ketik SSID" autocomplete="off">
    <label for="inPass">Password WiFi</label>
    <div class="pwWrap">
      <input id="inPass" type="password" placeholder="Kosongkan jika WiFi terbuka" autocomplete="off">
      <button id="btnEye" class="btnSm" type="button">Lihat</button>
    </div>
    <div class="row2">
      <button id="btnConn" class="btnBlue" type="button">Hubungkan</button>
      <button id="btnDisc" class="btnRed" type="button">Putuskan</button>
    </div>
    <div id="wifiMsg" class="msg"></div>
  </div>

  <div class="card">
    <h4>Update Online dari GitHub</h4>
    <p class="hint">Pastikan ESP32 terhubung ke WiFi internet di atas, lalu tekan <b>Periksa Pembaruan</b> untuk cek rilis terbaru di repo <code>zufar1228/scorboard-pingpong</code>.</p>
    <div class="row2">
      <button id="btnGhCheck" class="btnBlue" type="button">Periksa Pembaruan</button>
      <button id="btnGhUpdate" class="btnGreen" type="button" disabled>Update Sekarang</button>
    </div>
    <div class="bar" id="ghBar"><div id="ghFill"></div></div>
    <div id="ghMsg" class="msg"></div>
  </div>

  <div class="card">
    <h4>Upload Firmware Manual (.bin via AP ESP32)</h4>
    <p class="hint">Cadangan offline: pilih file <b>.bin</b> aplikasi ESP32 langsung dari HP yang terhubung ke AP <b>SKOR_PINGPONG</b>.</p>
    <input id="binFile" type="file" accept=".bin,application/octet-stream">
    <div style="margin-top:8px">
      <button id="btnOta" class="btnGreen" style="font:600 13px Arial;padding:9px;margin:0" type="button">Upload File .bin</button>
    </div>
    <div class="bar" id="otaBar"><div id="barFill"></div></div>
    <div id="otaMsg" class="msg"></div>
  </div>
</div>

<!-- MODAL POPUP SETUP MATCH BARU -->
<div id="setupModal" class="modal">
  <div class="mbox">
    <div class="hd" style="border-bottom:1px solid #2e3b4b;padding-bottom:7px">
      <h3>Setup Pertandingan Baru</h3>
      <button id="btnCloseModal" class="btnSm" type="button">✕</button>
    </div>

    <div class="row2" style="margin-top:0">
      <div>
        <label for="mNameA">Pemain A (max 8)</label>
        <input id="mNameA" type="text" maxlength="8" placeholder="PEMAIN A">
      </div>
      <div>
        <label for="mNameB">Pemain B (max 8)</label>
        <input id="mNameB" type="text" maxlength="8" placeholder="PEMAIN B">
      </div>
    </div>

    <div class="row2">
      <label class="cPick"><span>Skor A</span><input id="mColA" type="color" value="#ff2222"></label>
      <label class="cPick"><span>Skor B</span><input id="mColB" type="color" value="#22dd66"></label>
      <label class="cPick"><span>Warna Nama</span><input id="mColName" type="color" value="#ffffff"></label>
      <label class="cPick"><span>Garis Tengah</span><input id="mColLine" type="color" value="#1a66ff"></label>
    </div>
    <div style="font-size:11px;color:#9cb0c5;margin-top:6px;display:flex;justify-content:space-between;background:#141920;padding:6px 8px;border-radius:8px">
      <span>Warna Set otomatis senada skor:</span>
      <span>A<i id="swA" class="sw"></i> &nbsp; B<i id="swB" class="sw"></i></span>
    </div>

    <label>Format Pertandingan</label>
    <div class="row3">
      <label class="rad"><input type="radio" name="mBo" value="3"> Best of 3</label>
      <label class="rad"><input type="radio" name="mBo" value="5" checked> Best of 5</label>
      <label class="rad"><input type="radio" name="mBo" value="7"> Best of 7</label>
    </div>

    <label>Servis Pertama (Bola Awal)</label>
    <div class="row2" style="margin-top:4px">
      <label class="rad"><input type="radio" name="mSrv" value="0" checked> Pemain A (Kiri)</label>
      <label class="rad"><input type="radio" name="mSrv" value="1"> Pemain B (Kanan)</label>
    </div>

    <div class="row2">
      <div>
        <label for="mFont">Font Nama Panel</label>
        <select id="mFont">
          <option value="0">3×5 (≤5 diam, 6–8 jalan)</option>
          <option value="1">4×6 (≤4 diam, 5–8 jalan)</option>
        </select>
      </div>
      <div>
        <label>Kecerahan: <span id="mBrVal" style="color:#93dfdc">55%</span></label>
        <input id="mBright" type="range" min="15" max="100" value="55" style="width:100%;margin-top:8px">
      </div>
    </div>

    <div class="row2" style="margin-top:12px">
      <button id="btnApplyVisual" class="btnBlue" type="button">Simpan Warna/Nama</button>
      <button id="btnStartMatch" class="btnGreen" type="button">▶ MULAI MATCH</button>
    </div>
    <div id="setupMsg" class="msg"></div>
  </div>
</div>

<script>
const el=id=>document.getElementById(id);
const actBtns=[...document.querySelectorAll('button[data-a]')];
let ws=null, siap=false, st=null, terakhir=0, statusTimer=null, ghPollTimer=null, firstPopupShown=false;

function deriveSetHex(hex){
  const r=parseInt(hex.slice(1,3),16)/255, g=parseInt(hex.slice(3,5),16)/255, b=parseInt(hex.slice(5,7),16)/255;
  const mx=Math.max(r,g,b), mn=Math.min(r,g,b), d=mx-mn;
  let h=0, s=mx===0?0:d/mx, v=mx;
  if(d!==0){
    if(mx===r) h=((g-b)/d+(g<b?6:0))*60;
    else if(mx===g) h=((b-r)/d+2)*60;
    else h=((r-g)/d+4)*60;
  }
  if(s<0.15){h=200;s=0.35;v=0.85;}else{h=(h+28)%360;s=Math.max(0.55,s*0.80);v=Math.max(0.70,v*0.90);}
  const c=v*s, x=c*(1-Math.abs((h/60)%2-1)), m=v-c;
  let r1=0,g1=0,b1=0;
  if(h<60){r1=c;g1=x;}else if(h<120){r1=x;g1=c;}else if(h<180){g1=c;b1=x;}
  else if(h<240){g1=x;b1=c;}else if(h<300){r1=x;b1=c;}else{r1=c;b1=x;}
  const th=n=>Math.round((n+m)*255).toString(16).padStart(2,'0');
  return '#'+th(r1)+th(g1)+th(b1);
}
function updateSwatches(){
  el('swA').style.background=deriveSetHex(el('mColA').value);
  el('swB').style.background=deriveSetHex(el('mColB').value);
}

function renderUI(){
  if(!st) return;
  el('fwVer').textContent=st.v||'2.0.0';
  const sw=st.sw;
  const nL=sw?st.nB:st.nA, nR=sw?st.nA:st.nB;
  const sL=sw?st.sB:st.sA, sR=sw?st.sA:st.sB;
  const setL=sw?st.setB:st.setA, setR=sw?st.setA:st.setB;
  const cL=sw?st.cB:st.cA, cR=sw?st.cA:st.cB;
  const csL=sw?st.csB:st.csA, csR=sw?st.csA:st.csB;
  const srvL=sw?(st.srv===1):(st.srv===0);

  el('nmL').textContent=nL; el('nmR').textContent=nR;
  el('scL').textContent=sL; el('scR').textContent=sR;
  el('scL').style.color=cL; el('scR').style.color=cR;
  el('setL').textContent=setL; el('setR').textContent=setR;
  el('setL').style.color=csL; el('setR').style.color=csR;
  el('srvL').textContent=(!st.fin && srvL)?'● SERVIS':'';
  el('srvR').textContent=(!st.fin && !srvL)?'● SERVIS':'';

  el('swapAlert').style.display=st.al?'block':'none';
  if(st.al) el('swapAlert').textContent='⇄ '+(st.alTxt||'TUKAR POSISI PEMAIN!');

  const wName=st.win===0?st.nA:(st.win===1?st.nB:'');
  el('boxWin').style.display=(st.fin && !st.cel)?'block':'none';
  if(wName) el('btnConfirmWin').textContent='🏆 KONFIRMASI KEMENANGAN "'+wName+'"';

  el('boxCel').style.display=st.cel?'block':'none';
  el('scoreArea').style.display=st.cel?'none':'block';
  if(st.cel && wName) el('celInfo').textContent='Panel LED menampilkan animasi juara untuk '+wName+' ('+st.setA+'–'+st.setB+').';

  el('status').textContent=st.cel?'Perayaan Kemenangan':
    st.fin?'Menunggu konfirmasi kemenangan wasit':
    'Terhubung · Best of '+st.bo+' (Menang '+st.ws+' set)';

  for(const b of actBtns){
    const a=b.dataset.a;
    if(a==='U') b.disabled=!siap||!st.undo;
    else if(a==='S') b.disabled=!siap||st.cel;
    else if(a==='L'||a==='R') b.disabled=!siap||st.fin||st.cel;
    else b.disabled=!siap||st.cel;
  }

  // Pop-up setup otomatis saat pertama terhubung bila pertandingan belum dimulai
  if(!firstPopupShown && !st.ms && !st.cel){
    firstPopupShown=true;
    openSetupModal();
  }
}

function sendWs(ch){
  if(!siap||!ws||ws.readyState!==1)return;
  try{ws.send(ch);}catch(e){putus(ws);}
}
for(const b of actBtns) b.onclick=()=>{if(!b.disabled)sendWs(b.dataset.a);};
el('btnConfirmWin').onclick=()=>sendWs('W');

function putus(k){
  if(k!==ws)return;
  ws=null;siap=false;
  for(const b of actBtns)b.disabled=true;
  el('status').textContent='Koneksi terputus. Menyambung kembali…';
  el('waktu').textContent='';
  try{k.close();}catch(e){}
  setTimeout(sambung,700);
}
function sambung(){
  const k=ws=new WebSocket('ws://'+location.hostname+':81/','arduino');
  terakhir=performance.now();
  k.onclose=k.onerror=()=>putus(k);
  k.onmessage=e=>{
    if(k!==ws)return;
    terakhir=performance.now();
    if(e.data==='!')return;
    try{
      st=JSON.parse(e.data);
      siap=true;
      if(st.us>0) el('waktu').textContent='Proses ESP32 '+(st.us/1000).toFixed(2)+' ms';
      renderUI();
    }catch(err){}
  };
}
setInterval(()=>{
  if(!ws)return;
  const now=performance.now();
  if(now-terakhir>7000)return putus(ws);
  if(siap&&ws.readyState===1&&now-terakhir>1800)ws.send('?');
},500);
sambung();

// === MODAL SETUP MATCH BARU ===
function openSetupModal(){
  if(st){
    el('mNameA').value=st.nA||'PEMAIN A';
    el('mNameB').value=st.nB||'PEMAIN B';
    el('mColA').value=st.cA||'#ff2222';
    el('mColB').value=st.cB||'#22dd66';
    el('mColName').value=st.cN||'#ffffff';
    el('mColLine').value=st.cL||'#1a66ff';
    el('mBright').value=st.br||55;
    el('mBrVal').textContent=(st.br||55)+'%';
    el('mFont').value=String(st.fm||0);
    const rb=document.querySelector('input[name="mBo"][value="'+(st.bo||5)+'"]');
    if(rb)rb.checked=true;
    const rs=document.querySelector('input[name="mSrv"][value="'+(st.fs||0)+'"]');
    if(rs)rs.checked=true;
  }
  updateSwatches();
  setMsg('setupMsg','',false);
  el('setupModal').classList.add('open');
}
el('btnNewMatch').onclick=openSetupModal;
el('btnCelNew').onclick=openSetupModal;
el('btnCloseModal').onclick=()=>el('setupModal').classList.remove('open');
el('mColA').oninput=updateSwatches;
el('mColB').oninput=updateSwatches;
el('mBright').oninput=()=>el('mBrVal').textContent=el('mBright').value+'%';

async function submitMatchSetup(resetMatch){
  const bo=document.querySelector('input[name="mBo"]:checked').value;
  const fs=document.querySelector('input[name="mSrv"]:checked').value;
  const body='nameA='+encodeURIComponent(el('mNameA').value.trim())+
    '&nameB='+encodeURIComponent(el('mNameB').value.trim())+
    '&colA='+encodeURIComponent(el('mColA').value)+
    '&colB='+encodeURIComponent(el('mColB').value)+
    '&colName='+encodeURIComponent(el('mColName').value)+
    '&colLine='+encodeURIComponent(el('mColLine').value)+
    '&bestOf='+bo+'&firstSrv='+fs+
    '&bright='+el('mBright').value+'&font='+el('mFont').value+
    '&reset='+(resetMatch?'1':'0');
  try{
    const r=await fetch('/api/match/setup',{
      method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body
    });
    const d=await r.json();
    if(d.ok){
      firstPopupShown=true;
      el('setupModal').classList.remove('open');
    }else{
      setMsg('setupMsg',d.msg||'Gagal menyimpan',true);
    }
  }catch(e){
    setMsg('setupMsg','Gagal terhubung ke ESP32',true);
  }
}
el('btnStartMatch').onclick=()=>submitMatchSetup(true);
el('btnApplyVisual').onclick=()=>submitMatchSetup(false);

// === MENU TERSEMBUNYI WIFI & OTA ===
function setMsg(id,txt,isErr){
  const m=el(id);
  m.textContent=txt||'';
  m.className='msg'+(isErr?' err':'');
}
async function muatStatus(){
  try{
    const r=await fetch('/api/wifi/status',{cache:'no-store'});
    const d=await r.json();
    el('stAp').textContent=d.apSsid+' ('+d.apIp+')';
    if(d.staConnected){
      el('stSta').textContent='Terhubung ke '+d.staSsid+' ('+d.rssi+' dBm)';
      el('stIp').textContent=d.staIp;
    }else if(d.staConnecting){
      el('stSta').textContent='Menghubungkan ke '+(d.savedSsid||'WiFi')+'…';
      el('stIp').textContent='–';
    }else{
      el('stSta').textContent=d.savedSsid?('Belum terhubung ('+d.savedSsid+')'):'Tidak terhubung';
      el('stIp').textContent='–';
    }
    if(!el('inSsid').value && d.savedSsid) el('inSsid').value=d.savedSsid;
  }catch(e){}
}
function bukaPanel(buka){
  const p=el('panelOta');
  p.classList.toggle('open',buka);
  p.setAttribute('aria-hidden',buka?'false':'true');
  if(buka){
    muatStatus();pindaiWifi();
    if(!statusTimer)statusTimer=setInterval(muatStatus,3000);
    p.scrollIntoView({behavior:'smooth',block:'start'});
  }else if(statusTimer){
    clearInterval(statusTimer);statusTimer=null;
  }
}
el('btnMenu').onclick=()=>bukaPanel(!el('panelOta').classList.contains('open'));
el('btnTutup').onclick=()=>bukaPanel(false);
el('btnEye').onclick=()=>{
  const inp=el('inPass'), show=inp.type==='password';
  inp.type=show?'text':'password';
  el('btnEye').textContent=show?'Sembunyi':'Lihat';
};

async function pindaiWifi(){
  const btn=el('btnScan'), list=el('wifiList');
  btn.disabled=true;
  list.innerHTML='<small>Memindai jaringan WiFi…</small>';
  try{
    let r=await fetch('/api/wifi/scan?start=1',{cache:'no-store'});
    let d=await r.json(), tries=0;
    while(d.scanning && tries<20){
      await new Promise(res=>setTimeout(res,500));
      r=await fetch('/api/wifi/scan',{cache:'no-store'});
      d=await r.json();tries++;
    }
    if(!d.networks||!d.networks.length){
      list.innerHTML='<small>Tidak ada WiFi ditemukan.</small>';
    }else{
      list.innerHTML='';
      for(const n of d.networks){
        const it=document.createElement('div');it.className='net';
        const nm=document.createElement('span');nm.textContent=n.ssid;
        const mt=document.createElement('span');mt.className='meta';
        mt.textContent=(n.open?'Terbuka':'Terkunci')+' · '+n.rssi+' dBm';
        it.appendChild(nm);it.appendChild(mt);
        it.onclick=()=>{el('inSsid').value=n.ssid;el('inPass').focus();setMsg('wifiMsg','SSID "'+n.ssid+'" dipilih.',false);};
        list.appendChild(it);
      }
    }
  }catch(e){list.innerHTML='<small>Gagal memindai WiFi.</small>';}
  btn.disabled=false;
}
el('btnScan').onclick=pindaiWifi;

el('btnConn').onclick=async()=>{
  const s=el('inSsid').value.trim(), p=el('inPass').value;
  if(!s){setMsg('wifiMsg','Isi SSID WiFi dahulu.',true);return;}
  el('btnConn').disabled=true;
  setMsg('wifiMsg','Menyimpan & menghubungkan ke '+s+'…',false);
  try{
    const r=await fetch('/api/wifi/connect',{
      method:'POST',
      headers:{'Content-Type':'application/x-www-form-urlencoded'},
      body:'ssid='+encodeURIComponent(s)+'&pass='+encodeURIComponent(p)
    });
    const d=await r.json();
    setMsg('wifiMsg',d.msg||'Diproses.',!d.ok);
    setTimeout(muatStatus,1800);
  }catch(e){setMsg('wifiMsg','Gagal mengirim pengaturan WiFi.',true);}
  el('btnConn').disabled=false;
};
el('btnDisc').onclick=async()=>{
  el('btnDisc').disabled=true;
  try{
    const r=await fetch('/api/wifi/disconnect',{method:'POST'});
    const d=await r.json();
    setMsg('wifiMsg',d.msg||'WiFi diputuskan.',!d.ok);
    el('inSsid').value='';el('inPass').value='';muatStatus();
  }catch(e){setMsg('wifiMsg','Gagal memutuskan WiFi.',true);}
  el('btnDisc').disabled=false;
};

// === GITHUB CLOUD OTA ===
el('btnGhCheck').onclick=async()=>{
  el('btnGhCheck').disabled=true;
  el('btnGhUpdate').disabled=true;
  setMsg('ghMsg','Memeriksa pembaruan di GitHub…',false);
  try{
    const r=await fetch('/api/ota/check',{cache:'no-store'});
    const d=await r.json();
    if(!d.ok){
      setMsg('ghMsg',d.msg||'Gagal memeriksa pembaruan.',true);
    }else if(d.updateAvailable){
      setMsg('ghMsg','Tersedia versi v'+d.latest+' (saat ini v'+d.current+')'+(d.notes?' — '+d.notes:''),false);
      el('btnGhUpdate').disabled=false;
    }else{
      setMsg('ghMsg','Firmware sudah versi terbaru (v'+d.current+').',false);
    }
  }catch(e){
    setMsg('ghMsg','Gagal menghubungi ESP32.',true);
  }
  el('btnGhCheck').disabled=false;
};

el('btnGhUpdate').onclick=async()=>{
  el('btnGhUpdate').disabled=true;
  el('btnGhCheck').disabled=true;
  el('ghBar').style.display='block';
  el('ghFill').style.width='0%';
  setMsg('ghMsg','Memulai unduhan firmware dari GitHub…',false);
  try{
    const r=await fetch('/api/ota/github',{method:'POST'});
    const d=await r.json();
    if(!d.ok){
      setMsg('ghMsg','Gagal: '+(d.msg||'Error'),true);
      el('btnGhCheck').disabled=false;
      return;
    }
    if(ghPollTimer)clearInterval(ghPollTimer);
    ghPollTimer=setInterval(async()=>{
      try{
        const pr=await fetch('/api/ota/progress',{cache:'no-store'});
        const pd=await pr.json();
        el('ghFill').style.width=(pd.progress||0)+'%';
        setMsg('ghMsg',pd.msg||'',pd.state==='error');
        if(pd.state==='done'){
          clearInterval(ghPollTimer);ghPollTimer=null;
          setTimeout(()=>location.reload(),6000);
        }else if(pd.state==='error'){
          clearInterval(ghPollTimer);ghPollTimer=null;
          el('btnGhCheck').disabled=false;
          el('btnGhUpdate').disabled=false;
        }
      }catch(e){}
    },450);
  }catch(e){
    setMsg('ghMsg','Gagal memulai OTA GitHub.',true);
    el('btnGhCheck').disabled=false;
  }
};

// === MANUAL .BIN OTA ===
el('btnOta').onclick=()=>{
  const f=el('binFile').files[0];
  if(!f){setMsg('otaMsg','Pilih file firmware .bin terlebih dahulu.',true);return;}
  if(!f.name.toLowerCase().endsWith('.bin')){setMsg('otaMsg','File harus berekstensi .bin.',true);return;}
  const btn=el('btnOta'), bar=el('otaBar'), fill=el('barFill');
  btn.disabled=true;bar.style.display='block';fill.style.width='0%';
  setMsg('otaMsg','Mengunggah '+f.name+' ('+Math.round(f.size/1024)+' KB)…',false);
  const xhr=new XMLHttpRequest();
  xhr.open('POST','/api/ota',true);
  xhr.setRequestHeader('Content-Type','application/octet-stream');
  xhr.upload.onprogress=e=>{
    if(e.lengthComputable){
      const pct=Math.round((e.loaded/e.total)*100);
      fill.style.width=pct+'%';
      setMsg('otaMsg','Mengunggah firmware: '+pct+'%',false);
    }
  };
  xhr.onload=()=>{
    let d={ok:false,msg:'Respon tidak valid'};
    try{d=JSON.parse(xhr.responseText);}catch(e){}
    if(xhr.status===200&&d.ok){
      fill.style.width='100%';
      setMsg('otaMsg',d.msg||'Berhasil! ESP32 restart…',false);
      setTimeout(()=>location.reload(),5500);
    }else{
      setMsg('otaMsg','Gagal: '+(d.msg||('HTTP '+xhr.status)),true);
      btn.disabled=false;
    }
  };
  xhr.onerror=()=>{setMsg('otaMsg','Koneksi terputus saat upload.',true);btn.disabled=false;};
  xhr.send(f);
};
</script></html>
)HTML";

// ===================== HTTP HANDLERS =====================
static esp_err_t buka(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, halaman, sizeof(halaman) - 1);
}

static esp_err_t faviconEmpty(httpd_req_t *req) {
  httpd_resp_set_status(req, "204 No Content");
  return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t captiveRedirect(httpd_req_t *req, httpd_err_code_t err) {
  (void)err;
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, "Redirecting...", HTTPD_RESP_USE_STRLEN);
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

// ===================== SETUP & LOOP =====================
void setup() {
  Serial.begin(115200);
  memset(&ms, 0, sizeof(ms));
  ms.winnerIdx = -1;
  loadConfigPrefs();

  HUB75_I2S_CFG config(PANEL_WIDTH, PANEL_HEIGHT, PANEL_CHAIN);
  config.gpio = pins;
  display = new MatrixPanel_I2S_DMA(config);
  if (!display->begin()) { Serial.println("Panel gagal"); return; }
  applyBrightness();
  display->clearScreen();
  prevFbValid = false;
  renderPanel();

  WiFi.mode(WIFI_AP_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(false);
  if (!WiFi.softAP(apSsid, apPass, 6, 0, 4)) { Serial.println("WiFi AP gagal"); return; }

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", WiFi.softAPIP());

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
  cfg.max_uri_handlers = 16;
  cfg.stack_size = 10240;
  cfg.recv_wait_timeout = 30;
  cfg.send_wait_timeout = 30;

  httpd_uri_t uris[] = {
    { "/",                    HTTP_GET,  buka,              nullptr },
    { "/favicon.ico",         HTTP_GET,  faviconEmpty,      nullptr },
    { "/api/match/setup",     HTTP_POST, apiMatchSetup,     nullptr },
    { "/api/wifi/status",     HTTP_GET,  apiWifiStatus,     nullptr },
    { "/api/wifi/scan",       HTTP_GET,  apiWifiScan,       nullptr },
    { "/api/wifi/connect",    HTTP_POST, apiWifiConnect,    nullptr },
    { "/api/wifi/disconnect", HTTP_POST, apiWifiDisconnect, nullptr },
    { "/api/ota",             HTTP_POST, apiOtaUpload,      nullptr },
    { "/api/ota/check",       HTTP_GET,  apiOtaCheck,       nullptr },
    { "/api/ota/github",      HTTP_POST, apiOtaGithub,      nullptr },
    { "/api/ota/progress",    HTTP_GET,  apiOtaProgress,    nullptr }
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
      Serial.print("STA IP: ");
      Serial.println(WiFi.localIP());
    } else if (millis() - staConnectStart > 15000) {
      staConnecting = false;
      WiFi.disconnect(false, false);
      Serial.println("STA timeout, AP tetap stabil");
    }
  }
  if (aktif && !otaInProgress) {
    dnsServer.processNextRequest();
    kanal.loop();
    ArduinoOTA.handle();

    if (wsBroadcastNeeded) {
      wsBroadcastNeeded = false;
      String j = buildStateJson(-1, 0);
      kanal.broadcastTXT(j);
    }

    uint32_t now = millis();
    bool needTick = (now - lastAnimMs >= 140);
    if (needTick) {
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
