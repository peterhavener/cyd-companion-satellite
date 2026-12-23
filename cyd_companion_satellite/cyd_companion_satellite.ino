// ESP32-CYD as a Bitfocus Companion Satellite surface (6 keys, 3x2, like a Stream Deck Mini).
// Link options (chosen in settings):
//   Network: WiFi, via the Companion Microsatellite library (companion-satellite.hpp).
//            Bitmaps are requested as PNG and drawn as they arrive.
//   USB:     the same line protocol over serial at SERIAL_BAUD, via tools/companion_serial_bridge.py.
//            Used when no network exists: plug the CYD straight into the host running Companion.
// Hold the screen during the boot splash to open settings (calibrate, WiFi, Companion IP, link, rotation).
//
// Requires: TFT_eSPI (CYD ILI9341_2 User_Setup), XPT2046_Touchscreen 1.4, PNGdec 1.1,
//           Companion Microsatellite 1.0 (and its ESP Async WebServer / Async TCP / ArduinoJson deps).
// In USB mode the serial line IS the protocol, so do not use Serial.print for debugging.

#include <SPI.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <Preferences.h>
#include <PNGdec.h>
#include <HTTPClient.h>
#include <NetworkClientSecure.h>
#include <Update.h>
#include <mbedtls/sha256.h>
#include "companion-satellite.hpp"
#include "github_roots.h"

#define FW_VERSION             "1.0.1"  // semantic version, bump on each release (tag as v<FW_VERSION>)
#define DEFAULT_ROTATION       1      // used until a rotation is saved in settings
#define SERIAL_BAUD            921600
#define SETUP_AP_SSID          "CYD-Companion-Setup"
#define SETUP_AP_PASS          "cyd-setup"
#define BITMAP_SIZE            96
#define BITMAP_RAW_LEN         (BITMAP_SIZE * BITMAP_SIZE * 3)
#define KEY_LINE_MAX           40960  // room for one base64 raw rgb key plus the rest of KEY-STATE
#define KEYS_TOTAL             6
#define KEYS_PER_ROW           3
#define CAL_TAPS               3
#define CAL_MIN_SAMPLES        8
#define SPLASH_MS              3000
#define HOLD_MS                1500
#define BITMAP_FAIL_LIMIT      3
#define LONG_PRESS_MS          800
#define LONG_PRESS_VAR         "long_press_key"
#define KEYPAD_Y0              44
#define UPDATE_BASE_URL        "https://github.com/peterhavener/cyd-companion-satellite/releases/latest/download/"
#define UPDATE_APP_NAME        "cyd_companion_satellite.bin"
#define KEY_CORNER_RADIUS      10
#define BUTTON_RADIUS          8

#define BACKLIGHT_PIN          21
#define TOUCH_CLK_PIN          25
#define TOUCH_MISO_PIN         39
#define TOUCH_MOSI_PIN         32
#define TOUCH_CS_PIN           33
#define TOUCH_IRQ_PIN          36

#define CAL_MAGIC              0xCD5CA11CUL
#define LINK_USB               0
#define LINK_NET               1
#define LINK_UNSET             255

TFT_eSPI tft;

uint8_t screenRotation = DEFAULT_ROTATION;
int screenW = 320, screenH = 240, keyGap = 8, gridX0 = 8, gridY0 = 20, statusY = 222;
int keypadCW = 80, keypadCH = 49, buttonW = 145, buttonH = 52;

SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(TOUCH_CS_PIN, TOUCH_IRQ_PIN);
Preferences prefs;
WebServer web(80);
DNSServer dns;

// Network mode: created once WiFi is up (see startNetwork).
Satellite *satellite = nullptr;
SatelliteSurface *surface = nullptr;
SatelliteSurfaceConfig surfaceConfig;
std::vector<SatelliteSurfaceVariable> surfaceVariables = {
    {LONG_PRESS_VAR, SatelliteSurfaceVariableType::VARIABLE_INPUT, "Long press key",
     "Key number (1-6) held past the long-press time, 0 when released"}};
bool netStarted = false;

// Bitmap buffers for network mode. Raw rgb is decoded a row at a time straight from the
// base64 text, so only PNG files need a buffer (16KB covers a button image with room to spare).
// Static RAM is tight on the ESP32, so there is no full-key frame buffer.
#define PNG_FILE_MAX           16384
static uint8_t pngFile[PNG_FILE_MAX];
static uint16_t pngRow[BITMAP_SIZE];
static int pngKeyX = 0, pngKeyY = 0;
PNG png;

struct Calibration {
  uint32_t magic;
  uint32_t rotation;  // screen rotation the calibration was taken in
  float a[6];  // sx = a0*rx + a1*ry + a2 ; sy = a3*rx + a4*ry + a5
};
Calibration cal;
bool calValid = false;

uint8_t linkMode = LINK_UNSET;
uint8_t bootLinkMode = LINK_UNSET;
char companionIp[16] = "";
char wifiSsid[33] = "";
char wifiPass[64] = "";
char statusText[48] = "";

char deviceId[16];
bool registered = false;
bool bitmapsRequested = true;
bool textOnly = false;
int bitmapFailures = 0;
int heldKey = -1;
unsigned long heldSince = 0;
bool longPressSent = false;

char lineBuf[1024];
uint16_t lineLen = 0;
bool lineOverflow = false;

struct BitmapStream {
  bool inPayload;
  bool active;
  bool failed;
  bool attempted;
  int key;
  int px;
  int row;
  int qn;
  uint8_t q[4];
  uint16_t rowPix[BITMAP_SIZE];
};
BitmapStream stream;
bool bitmapSeen;
int bitmapKey;
bool bitmapOk;

struct Button {
  int x, y, w, h;
  const char* label;
  uint16_t bg;
};

enum EntryResult { ENTRY_CANCEL, ENTRY_SAVED, ENTRY_USB };
enum PortalResult { PORTAL_USB, PORTAL_BACK };

void applyRotation() {
  tft.setRotation(screenRotation);
  bool portrait = screenRotation % 2 == 0;
  screenW = portrait ? 240 : 320;
  screenH = portrait ? 320 : 240;
  keyGap = portrait ? 4 : 8;
  gridX0 = portrait ? 22 : 8;
  gridY0 = portrait ? 3 : 20;
  statusY = portrait ? 302 : 222;
  keypadCW = screenW / 4;
  keypadCH = (screenH - KEYPAD_Y0) / 4;
  buttonW = (screenW - 30) / 2;
  buttonH = portrait ? 64 : 52;
}

// Companion lays keys out 3 per row. In portrait the same 3x2 grid is drawn rotated 90 degrees clockwise.
int keyCol(int k) { return screenH > screenW ? 1 - k / KEYS_PER_ROW : k % KEYS_PER_ROW; }
int keyRow(int k) { return screenH > screenW ? k % KEYS_PER_ROW : k / KEYS_PER_ROW; }
int keyX(int k) { return gridX0 + keyCol(k) * (BITMAP_SIZE + keyGap); }
int keyY(int k) { return gridY0 + keyRow(k) * (BITMAP_SIZE + keyGap); }

int keyAt(int x, int y) {
  for (int k = 0; k < KEYS_TOTAL; k++) {
    int kx = keyX(k), ky = keyY(k);
    if (x >= kx && x < kx + BITMAP_SIZE && y >= ky && y < ky + BITMAP_SIZE) return k;
  }
  return -1;
}

// Round a key's corners by painting the pixels outside each corner arc in the background colour.
void roundKeyCorners(int key) {
  const int x = keyX(key), y = keyY(key), r = KEY_CORNER_RADIUS, far = BITMAP_SIZE - 1;
  for (int dy = 0; dy < r; dy++) {
    for (int dx = 0; dx < r; dx++) {
      int ex = 2 * (r - dx) - 1, ey = 2 * (r - dy) - 1;
      if (ex * ex + ey * ey <= 4 * r * r) continue;
      tft.drawPixel(x + dx, y + dy, TFT_BLACK);
      tft.drawPixel(x + far - dx, y + dy, TFT_BLACK);
      tft.drawPixel(x + dx, y + far - dy, TFT_BLACK);
      tft.drawPixel(x + far - dx, y + far - dy, TFT_BLACK);
    }
  }
}

int b64val(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

int b64encode(const char* in, int len, char* out, int maxOut) {
  static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int n = 0;
  for (int i = 0; i < len; i += 3) {
    uint32_t v = (uint8_t)in[i] << 16;
    if (i + 1 < len) v |= (uint8_t)in[i + 1] << 8;
    if (i + 2 < len) v |= (uint8_t)in[i + 2];
    if (n + 4 >= maxOut) break;
    out[n++] = tbl[(v >> 18) & 63];
    out[n++] = tbl[(v >> 12) & 63];
    out[n++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
    out[n++] = (i + 2 < len) ? tbl[v & 63] : '=';
  }
  out[n] = 0;
  return n;
}

int b64decode(const char* in, char* out, int maxOut) {
  int n = 0;
  uint32_t acc = 0;
  int bits = 0;
  for (; *in && *in != '='; in++) {
    int v = b64val(*in);
    if (v < 0) break;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (n < maxOut) out[n++] = (acc >> bits) & 0xFF;
    }
  }
  return n;
}

bool isCmd(const char* cmd) {
  size_t n = strlen(cmd);
  return strncmp(lineBuf, cmd, n) == 0 && (lineBuf[n] == ' ' || lineBuf[n] == 0);
}

const char* findField(const char* name) {
  size_t n = strlen(name);
  const char* p = lineBuf;
  while (*p) {
    while (*p == ' ') p++;
    if (!*p) break;
    if (strncmp(p, name, n) == 0 && p[n] == '=') return p + n + 1;
    while (*p && *p != ' ') p++;
  }
  return nullptr;
}

int intField(const char* name) {
  const char* v = findField(name);
  return v ? atoi(v) : -1;
}

void copyField(const char* name, char* out, size_t outSize) {
  out[0] = 0;
  const char* v = findField(name);
  if (!v) return;
  if (*v == '"') v++;
  size_t i = 0;
  while (v[i] && v[i] != ' ' && v[i] != '"' && i < outSize - 1) {
    out[i] = v[i];
    i++;
  }
  out[i] = 0;
}

uint16_t parseColor(const char* s, uint16_t def) {
  if (!s || !*s) return def;
  if (s[0] == '#') {
    unsigned long v = strtoul(s + 1, nullptr, 16);
    return tft.color565((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
  }
  int r, g, b;
  if (sscanf(s, "rgb(%d,%d,%d)", &r, &g, &b) == 3) return tft.color565(r, g, b);
  return def;
}

bool parseIp(const char* s) {
  int parts = 0, val = 0, digits = 0;
  for (const char* p = s;; p++) {
    if (*p >= '0' && *p <= '9') {
      val = val * 10 + (*p - '0');
      digits++;
      if (digits > 3 || val > 255) return false;
    } else if (*p == '.' || *p == 0) {
      if (digits == 0) return false;
      parts++;
      if (parts > 4) return false;
      if (*p == 0) break;
      val = 0;
      digits = 0;
    } else {
      return false;
    }
  }
  return parts == 4;
}

bool linkReady() {
  if (linkMode == LINK_NET) return surface && surface->isRegistered();
  return registered;
}

void sendKeyAction(int key, bool pressed) {
  if (linkMode == LINK_NET) {
    if (surface) surface->buttonAction(key, pressed ? SatelliteAction::PRESSED : SatelliteAction::RELEASED);
    return;
  }
  char msg[96];
  snprintf(msg, sizeof msg, "KEY-PRESS DEVICEID=%s KEY=%d PRESSED=%s", deviceId, key, pressed ? "true" : "false");
  Serial.print(msg);
  Serial.print('\n');
}

void sendAddDevice() {
  const char varJson[] =
      "[{\"id\":\"" LONG_PRESS_VAR "\",\"type\":\"input\",\"name\":\"Long press key\","
      "\"description\":\"Key number (1-6) held past the long-press time, 0 when released\"}]";
  char varB64[256];
  b64encode(varJson, strlen(varJson), varB64, sizeof varB64);

  char msg[512];
  snprintf(msg, sizeof msg,
           "ADD-DEVICE DEVICEID=%s PRODUCT_NAME=\"ESP32 CYD 6-Key\" SERIAL=esp32cyd:%s "
           "KEYS_TOTAL=%d KEYS_PER_ROW=%d BITMAPS=%d COLORS=hex TEXT=true TEXT_STYLE=true BRIGHTNESS=true "
           "VARIABLES=%s",
           deviceId, deviceId, KEYS_TOTAL, KEYS_PER_ROW, bitmapsRequested ? BITMAP_SIZE : 0, varB64);
  Serial.print(msg);
  Serial.print('\n');
}

void sendLongPressValue(int value) {
  if (linkMode == LINK_NET) {
    if (surface) surface->setVariable(LONG_PRESS_VAR, String(value));
    return;
  }
  char val[4];
  snprintf(val, sizeof val, "%d", value);
  char valB64[8];
  b64encode(val, strlen(val), valB64, sizeof valB64);
  char msg[128];
  snprintf(msg, sizeof msg, "SET-VARIABLE-VALUE DEVICEID=%s VARIABLE=\"%s\" VALUE=\"%s\"",
           deviceId, LONG_PRESS_VAR, valB64);
  Serial.print(msg);
  Serial.print('\n');
}

void setBacklight(int percent) {
  if (percent < 0) percent = 0;
  if (percent > 100) percent = 100;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(BACKLIGHT_PIN, percent * 255 / 100);
#else
  ledcWrite(0, percent * 255 / 100);
#endif
}

void drawStatus() {
  tft.fillRect(0, statusY, tft.width(), tft.height() - statusY, TFT_BLACK);
  tft.setTextFont(2);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(statusText, tft.width() / 2, statusY + 1);
}

void setStatus(const char* s) {
  if (strcmp(statusText, s) == 0) return;
  strncpy(statusText, s, sizeof statusText - 1);
  statusText[sizeof statusText - 1] = 0;
  drawStatus();
}

void setLinkStatus(const char* host, const char* state) {
  char msg[48];
  snprintf(msg, sizeof msg, "%s | %s", host, state);
  setStatus(msg);
}

// Fill a key with a background colour and wrap a plain text label inside it.
void drawKeyLabel(int key, uint16_t bg, uint16_t fg, const char* text) {
  int x = keyX(key), y = keyY(key);
  tft.fillRect(x, y, BITMAP_SIZE, BITMAP_SIZE, bg);
  if (!text || !*text) {
    roundKeyCorners(key);
    return;
  }

  char buf[160];
  strncpy(buf, text, sizeof buf - 1);
  buf[sizeof buf - 1] = 0;

  tft.setTextFont(2);
  tft.setTextColor(fg, bg);
  tft.setTextDatum(TC_DATUM);
  int maxW = BITMAP_SIZE - 8;
  char lines[4][40];
  int nl = 0;
  char cur[40] = "";
  char* tok = strtok(buf, " ");
  while (tok && nl < 4) {
    char trial[80];
    if (cur[0]) snprintf(trial, sizeof trial, "%s %s", cur, tok);
    else snprintf(trial, sizeof trial, "%s", tok);
    if (!cur[0] || tft.textWidth(trial) <= maxW) {
      strncpy(cur, trial, sizeof cur - 1);
      cur[sizeof cur - 1] = 0;
    } else {
      strncpy(lines[nl], cur, 39);
      lines[nl][39] = 0;
      nl++;
      strncpy(cur, tok, sizeof cur - 1);
      cur[sizeof cur - 1] = 0;
    }
    tok = strtok(nullptr, " ");
  }
  if (cur[0] && nl < 4) {
    strncpy(lines[nl], cur, 39);
    lines[nl][39] = 0;
    nl++;
  }

  int lh = tft.fontHeight(2);
  int startY = y + (BITMAP_SIZE - nl * lh) / 2;
  for (int i = 0; i < nl; i++) tft.drawString(lines[i], x + BITMAP_SIZE / 2, startY + i * lh);
  roundKeyCorners(key);
}

void drawWaitingScreen() {
  tft.fillScreen(TFT_BLACK);
  for (int k = 0; k < KEYS_TOTAL; k++) {
    tft.fillRoundRect(keyX(k), keyY(k), BITMAP_SIZE, BITMAP_SIZE, KEY_CORNER_RADIUS, 0x2104);
  }
  drawStatus();
}

void clearKeys() {
  for (int k = 0; k < KEYS_TOTAL; k++) drawKeyLabel(k, TFT_BLACK, TFT_WHITE, nullptr);
}

// --- Network mode: the Companion Microsatellite library ---

// Raw rgb: 4 base64 characters per 3 bytes, 3 bytes per pixel, so decode one row of pixels at a time.
bool drawRawBitmap(int key, const SatelliteEncodedData &bitmap) {
  if (bitmap.decodedLength() != BITMAP_RAW_LEN) return false;
  int x = keyX(key), y = keyY(key);
  uint16_t row[BITMAP_SIZE];
  uint8_t pixel[3];
  int pixelBytes = 0, col = 0, line = 0;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : bitmap.base64()) {
    if (c == '=') break;
    int v = b64val(c);
    if (v < 0) return false;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      pixel[pixelBytes++] = (acc >> bits) & 0xFF;
      if (pixelBytes == 3) {
        row[col++] = tft.color565(pixel[0], pixel[1], pixel[2]);
        pixelBytes = 0;
        if (col == BITMAP_SIZE) {
          tft.pushImage(x, y + line, BITMAP_SIZE, 1, row);
          col = 0;
          line++;
        }
      }
    }
  }
  return line == BITMAP_SIZE;
}

// PNG: PNGdec hands over one row at a time, which goes straight to the screen.
int drawPngRow(PNGDRAW *draw) {
  png.getLineAsRGB565(draw, pngRow, PNG_RGB565_LITTLE_ENDIAN, 0xffffffff);
  tft.pushImage(pngKeyX, pngKeyY + draw->y, BITMAP_SIZE, 1, pngRow);
  return 1;
}

// Draw a bitmap from Companion into the key. Returns false if it can't be drawn, so the caller falls back to text.
bool drawEncodedBitmap(int key, const SatelliteEncodedData &bitmap) {
  if (!bitmap.isDataUrl()) return drawRawBitmap(key, bitmap);
  if (bitmap.mimeType() != "image/png") return false;
  size_t length = bitmap.decode(pngFile, sizeof pngFile);
  if (length == 0) return false;
  pngKeyX = keyX(key);
  pngKeyY = keyY(key);
  if (png.openRAM(pngFile, length, drawPngRow) != PNG_SUCCESS) return false;
  bool sized = png.getWidth() == BITMAP_SIZE && png.getHeight() == BITMAP_SIZE;
  int result = sized ? png.decode(nullptr, 0) : PNG_DECODE_ERROR;
  png.close();
  return result == PNG_SUCCESS;
}

// Called as each key update arrives (inside satellite.loop()).
void drawLibKey(const SatelliteControlState &state) {
  if (state.index >= KEYS_TOTAL) return;
  if (state.bitmap && drawEncodedBitmap(state.index, *state.bitmap)) {
    roundKeyCorners(state.index);
    return;
  }
  uint16_t bg = state.keyColor ? tft.color565(state.keyColor->r, state.keyColor->g, state.keyColor->b) : TFT_BLACK;
  uint16_t fg = state.textColor ? tft.color565(state.textColor->r, state.textColor->g, state.textColor->b) : TFT_WHITE;
  drawKeyLabel(state.index, bg, fg, state.text ? state.text->c_str() : "");
}

void onLibConnectionState(SatelliteConnectionState state) {
  if (state == SatelliteConnectionState::REJECTED) {
    setStatus("Companion too old (needs 4.3+)");
    return;
  }
  const char *text = "Disconnected";
  if (state == SatelliteConnectionState::READY) text = "Connected";
  else if (state == SatelliteConnectionState::CONNECTING || state == SatelliteConnectionState::NEGOTIATING) text = "Connecting";
  String host = satellite->getTargetHostname();
  setLinkStatus(host.length() ? host.c_str() : "No IP", text);
}

// Create and start the library once WiFi is up. Discovery (mDNS) stays on, so Companion can find the device too.
void startNetwork() {
  surfaceConfig.totalKeys = KEYS_TOTAL;
  surfaceConfig.keysPerRow = KEYS_PER_ROW;
  surfaceConfig.sendColors = true;
  surfaceConfig.sendText = true;
  surfaceConfig.supportsBrightness = true;
  surfaceConfig.bitmapSize = BITMAP_SIZE;
  surfaceConfig.bitmapFormat = String("png");

  satellite = new Satellite("ESP32 CYD 6-Key");
  surface = new SatelliteSurface(*satellite, "CYD 6-Key", surfaceConfig, surfaceVariables);
  surface->setOnKeyStateChange(drawLibKey);
  surface->setOnKeysClear(clearKeys);
  surface->setOnBrightnessSet([](uint8_t value) { setBacklight(value); });
  surface->setOnRegistered([]() { drawWaitingScreen(); });
  satellite->setOnConnectionStateChange(onLibConnectionState);

  if (companionIp[0]) satellite->setTarget(companionIp, Satellite::kCompanionPort);

  SatelliteOptions options;
  options.webConfig = false;
  options.maxLineLength = KEY_LINE_MAX;
  satellite->begin(options);
  netStarted = true;
}

// --- USB mode: the serial line protocol ---

void startBitmapPayload() {
  stream.inPayload = true;
  stream.key = intField("KEY");
  stream.px = 0;
  stream.row = 0;
  stream.qn = 0;
  stream.failed = false;
  stream.active = !textOnly && stream.key >= 0 && stream.key < KEYS_TOTAL;
  stream.attempted = stream.active;
  bitmapSeen = true;
}

void feedBitmapChar(char c) {
  if (!stream.active || stream.failed) return;
  int v = b64val(c);
  if (v < 0 || stream.row >= BITMAP_SIZE) {
    stream.failed = true;
    return;
  }
  stream.q[stream.qn++] = v;
  if (stream.qn < 4) return;
  stream.qn = 0;
  uint8_t r = (stream.q[0] << 2) | (stream.q[1] >> 4);
  uint8_t g = ((stream.q[1] & 0x0F) << 4) | (stream.q[2] >> 2);
  uint8_t b = ((stream.q[2] & 0x03) << 6) | stream.q[3];
  stream.rowPix[stream.px++] = tft.color565(r, g, b);
  if (stream.px == BITMAP_SIZE) {
    tft.pushImage(keyX(stream.key), keyY(stream.key) + stream.row, BITMAP_SIZE, 1, stream.rowPix);
    stream.row++;
    stream.px = 0;
  }
}

void endBitmapPayload() {
  stream.inPayload = false;
  bitmapOk = stream.active && !stream.failed && stream.row == BITMAP_SIZE && stream.qn == 0 && stream.px == 0;
  bitmapKey = stream.key;
  if (bitmapOk) roundKeyCorners(stream.key);
  stream.active = false;
}

void onKeyState() {
  int key = intField("KEY");
  if (key < 0 || key >= KEYS_TOTAL) return;

  if (bitmapSeen && bitmapKey == key && bitmapOk) {
    bitmapFailures = 0;
    return;
  }

  if (bitmapSeen && bitmapKey == key && stream.attempted && !bitmapOk) {
    bitmapFailures++;
    if (bitmapFailures >= BITMAP_FAIL_LIMIT) textOnly = true;
  }

  char colorStr[32], textColorStr[32], b64text[256], text[160];
  copyField("COLOR", colorStr, sizeof colorStr);
  copyField("TEXTCOLOR", textColorStr, sizeof textColorStr);
  copyField("TEXT", b64text, sizeof b64text);
  int n = b64decode(b64text, text, sizeof(text) - 1);
  text[n] = 0;
  drawKeyLabel(key, parseColor(colorStr, TFT_BLACK), parseColor(textColorStr, TFT_WHITE), text);
}

void onAddDevice() {
  if (strncmp(lineBuf, "ADD-DEVICE OK", 13) == 0) {
    registered = true;
    setLinkStatus("USB serial", "Connected");
    return;
  }
  if (strncmp(lineBuf, "ADD-DEVICE ERROR", 16) == 0) {
    if (bitmapsRequested) {
      bitmapsRequested = false;
      textOnly = true;
      sendAddDevice();
    } else {
      drawKeyLabel(0, TFT_RED, TFT_WHITE, nullptr);
    }
  }
}

void resetLineState() {
  lineLen = 0;
  lineBuf[0] = 0;
  lineOverflow = false;
  stream.inPayload = false;
  bitmapSeen = false;
  bitmapKey = -1;
  bitmapOk = false;
}

void endLine() {
  if (stream.inPayload) endBitmapPayload();
  lineBuf[lineLen] = 0;

  if (!lineOverflow) {
    if (isCmd("BEGIN")) {
      textOnly = false;
      bitmapFailures = 0;
      bitmapsRequested = true;
      registered = false;
      drawWaitingScreen();
      sendAddDevice();
    } else if (strncmp(lineBuf, "PING", 4) == 0) {
      char pong[sizeof lineBuf + 8];
      snprintf(pong, sizeof pong, "PONG%s", lineBuf + 4);
      Serial.print(pong);
      Serial.print('\n');
    } else if (strncmp(lineBuf, "ADD-DEVICE", 10) == 0) {
      onAddDevice();
    } else if (isCmd("KEY-STATE")) {
      onKeyState();
    } else if (isCmd("BRIGHTNESS")) {
      setBacklight(intField("VALUE"));
    } else if (isCmd("KEYS-CLEAR")) {
      clearKeys();
    }
  }

  lineLen = 0;
  lineOverflow = false;
  bitmapSeen = false;
  bitmapKey = -1;
  bitmapOk = false;
}

void onLinkByte(char c) {
  if (c == '\r') return;
  if (stream.inPayload) {
    if (c == '"') return;
    if (c != ' ' && c != '\n') {
      feedBitmapChar(c);
      return;
    }
    endBitmapPayload();
  }
  if (c == '\n') {
    endLine();
    return;
  }
  if (lineLen < sizeof(lineBuf) - 1) {
    lineBuf[lineLen++] = c;
    lineBuf[lineLen] = 0;
  } else {
    lineOverflow = true;
  }
  if (lineLen >= 7 && strncmp(lineBuf + lineLen - 7, "BITMAP=", 7) == 0 &&
      (lineLen == 7 || lineBuf[lineLen - 8] == ' ') && strncmp(lineBuf, "KEY-STATE ", 10) == 0) {
    startBitmapPayload();
  }
}

// --- Shared: configuration, link start-up, touch ---

void applyLink() {
  registered = false;
  heldKey = -1;
  resetLineState();
  if (linkMode == LINK_NET) {
    if (wifiSsid[0] == 0) {
      setStatus("Hold screen: WiFi setup");
      return;
    }
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.mode(WIFI_STA);
      WiFi.setSleep(false);
      WiFi.begin(wifiSsid, wifiPass);
    }
    setLinkStatus(companionIp[0] ? companionIp : "No IP", "Connecting");
  } else {
    WiFi.disconnect(true);
    setLinkStatus("USB serial", "Disconnected");
  }
}

void loadConfig() {
  prefs.begin("cyd", true);
  linkMode = prefs.getUChar("link", LINK_UNSET);
  screenRotation = prefs.getUChar("rot", DEFAULT_ROTATION) & 3;
  String ip = prefs.getString("ip", "");
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  strncpy(companionIp, ip.c_str(), sizeof companionIp - 1);
  companionIp[sizeof companionIp - 1] = 0;
  strncpy(wifiSsid, ssid.c_str(), sizeof wifiSsid - 1);
  wifiSsid[sizeof wifiSsid - 1] = 0;
  strncpy(wifiPass, pass.c_str(), sizeof wifiPass - 1);
  wifiPass[sizeof wifiPass - 1] = 0;
  prefs.end();
}

void saveConfig() {
  prefs.begin("cyd", false);
  prefs.putUChar("link", linkMode);
  prefs.putUChar("rot", screenRotation);
  prefs.putString("ip", companionIp);
  prefs.putString("ssid", wifiSsid);
  prefs.putString("pass", wifiPass);
  prefs.end();
}

void loadCalibration() {
  calValid = false;
  prefs.begin("cal", true);
  if (prefs.getBytesLength("cal") == sizeof(Calibration)) {
    prefs.getBytes("cal", &cal, sizeof(Calibration));
    calValid = (cal.magic == CAL_MAGIC && cal.rotation == screenRotation);
  }
  prefs.end();
}

void saveCalibration() {
  prefs.begin("cal", false);
  prefs.putBytes("cal", &cal, sizeof(Calibration));
  prefs.end();
}

bool solve3(double M[3][3], const double v[3], double x[3]) {
  auto det = [](double m[3][3]) {
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
           m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
  };
  double d = det(M);
  if (fabs(d) < 1e-9) return false;
  for (int c = 0; c < 3; c++) {
    double T[3][3];
    for (int r = 0; r < 3; r++)
      for (int k = 0; k < 3; k++) T[r][k] = (k == c) ? v[r] : M[r][k];
    x[c] = det(T) / d;
  }
  return true;
}

bool fitCalibration(const float* rx, const float* ry, const float* sx, const float* sy, int n) {
  double M[3][3] = {{0}};
  double vx[3] = {0}, vy[3] = {0};
  for (int i = 0; i < n; i++) {
    double row[3] = {rx[i], ry[i], 1.0};
    for (int a = 0; a < 3; a++) {
      for (int b = 0; b < 3; b++) M[a][b] += row[a] * row[b];
      vx[a] += row[a] * sx[i];
      vy[a] += row[a] * sy[i];
    }
  }
  double ax[3], ay[3];
  if (!solve3(M, vx, ax) || !solve3(M, vy, ay)) return false;
  for (int i = 0; i < 3; i++) {
    cal.a[i] = ax[i];
    cal.a[i + 3] = ay[i];
  }
  cal.magic = CAL_MAGIC;
  cal.rotation = screenRotation;
  return true;
}

bool readScreenTouch(int& x, int& y) {
  if (!ts.touched()) return false;
  TS_Point p = ts.getPoint();
  float fx = cal.a[0] * p.x + cal.a[1] * p.y + cal.a[2];
  float fy = cal.a[3] * p.x + cal.a[4] * p.y + cal.a[5];
  x = constrain((int)fx, 0, tft.width() - 1);
  y = constrain((int)fy, 0, tft.height() - 1);
  return true;
}

void drawCalibrationFrame(int current, const int* tapsDone) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextFont(2);
  tft.setTextDatum(TC_DATUM);
  for (int k = 0; k < KEYS_TOTAL; k++) {
    int x = keyX(k), y = keyY(k);
    int cx = x + BITMAP_SIZE / 2, cy = y + BITMAP_SIZE / 2;
    bool done = tapsDone[k] >= CAL_TAPS;
    uint16_t border = (k == current) ? TFT_GREEN : (done ? TFT_DARKGREEN : TFT_DARKGREY);
    tft.fillRect(x, y, BITMAP_SIZE, BITMAP_SIZE, (k == current) ? 0x0841 : 0x2104);
    tft.drawRect(x, y, BITMAP_SIZE, BITMAP_SIZE, border);
    tft.drawFastHLine(cx - 12, cy, 25, TFT_WHITE);
    tft.drawFastVLine(cx, cy - 12, 25, TFT_WHITE);
    tft.drawCircle(cx, cy, 10, done ? TFT_GREEN : TFT_WHITE);
    if (done) tft.fillCircle(cx, cy, 4, TFT_GREEN);
    char label[16];
    if (done) snprintf(label, sizeof label, "done");
    else if (k == current) snprintf(label, sizeof label, "tap %d/%d", tapsDone[k] + 1, CAL_TAPS);
    else snprintf(label, sizeof label, "%d/%d", tapsDone[k], CAL_TAPS);
    tft.setTextColor(TFT_WHITE, (k == current) ? 0x0841 : 0x2104);
    char num[4];
    snprintf(num, sizeof num, "%d", k + 1);
    tft.setTextDatum(TL_DATUM);
    tft.drawString(num, x + 4, y + 4);
    tft.setTextDatum(TC_DATUM);
    tft.drawString(label, cx, y + BITMAP_SIZE - 20);
  }
}

bool waitForTap(float& rx, float& ry) {
  while (ts.touched()) delay(10);
  while (!ts.touched()) delay(5);
  delay(40);
  double sx = 0, sy = 0;
  int n = 0;
  while (ts.touched() && n < 60) {
    TS_Point p = ts.getPoint();
    sx += p.x;
    sy += p.y;
    n++;
    delay(5);
  }
  if (n < CAL_MIN_SAMPLES) return false;
  rx = sx / n;
  ry = sy / n;
  return true;
}

void runCalibration() {
  const int total = KEYS_TOTAL * CAL_TAPS;
  static float rawX[KEYS_TOTAL * CAL_TAPS], rawY[KEYS_TOTAL * CAL_TAPS];
  static float scrX[KEYS_TOTAL * CAL_TAPS], scrY[KEYS_TOTAL * CAL_TAPS];

  do {
    int tapsDone[KEYS_TOTAL] = {0};
    int n = 0;
    for (int k = 0; k < KEYS_TOTAL; k++) {
      while (tapsDone[k] < CAL_TAPS) {
        drawCalibrationFrame(k, tapsDone);
        float rx, ry;
        if (!waitForTap(rx, ry)) continue;
        rawX[n] = rx;
        rawY[n] = ry;
        scrX[n] = keyX(k) + BITMAP_SIZE / 2;
        scrY[n] = keyY(k) + BITMAP_SIZE / 2;
        n++;
        tapsDone[k]++;
      }
    }
    drawCalibrationFrame(-1, tapsDone);
    if (fitCalibration(rawX, rawY, scrX, scrY, total)) break;
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.drawString("Calibration failed, retrying", screenW / 2, 4);
    delay(1500);
  } while (true);

  calValid = true;
  saveCalibration();
  delay(600);
}

void drawButton(const Button& b) {
  if (b.w == 0) return;
  tft.fillRoundRect(b.x, b.y, b.w, b.h, BUTTON_RADIUS, b.bg);
  tft.drawRoundRect(b.x, b.y, b.w, b.h, BUTTON_RADIUS, TFT_DARKGREY);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, b.bg);
  tft.setTextFont(strlen(b.label) > 1 ? 2 : 4);
  if (strlen(b.label) > 1 && tft.textWidth(b.label) > b.w - 6) tft.setTextFont(1);
  tft.drawString(b.label, b.x + b.w / 2, b.y + b.h / 2);
}

int waitForButton(const Button* b, int n) {
  while (ts.touched()) delay(10);
  while (true) {
    int x, y;
    if (readScreenTouch(x, y)) {
      int hit = -1;
      for (int i = 0; i < n; i++) {
        if (b[i].w > 0 && x >= b[i].x && x < b[i].x + b[i].w && y >= b[i].y && y < b[i].y + b[i].h) {
          hit = i;
          break;
        }
      }
      while (ts.touched()) delay(10);
      if (hit >= 0) return hit;
    }
    delay(10);
  }
}

void drawKeypadHeader(const char* value, const char* msg, uint16_t msgColor) {
  tft.fillRect(0, 0, tft.width(), KEYPAD_Y0, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(2);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString("Companion IP", 8, 2);
  if (msg) {
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(msgColor, TFT_BLACK);
    tft.drawString(msg, tft.width() - 8, 2);
  }
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(value, 8, 16);
}

EntryResult ipEntry(bool allowUsb) {
  static const char* labels[16] = {"1", "2", "3", "DEL", "4", "5", "6", ".", "7", "8", "9", "CLR",
                                   "", "0", "", "OK"};
  Button pad[16];
  for (int i = 0; i < 16; i++) {
    pad[i] = {(i % 4) * keypadCW, KEYPAD_Y0 + (i / 4) * keypadCH, keypadCW, keypadCH, labels[i], 0x2104};
  }
  pad[12].label = allowUsb ? "USB" : "CANCEL";
  pad[12].bg = TFT_MAROON;
  pad[14].w = 0;
  pad[15].bg = TFT_DARKGREEN;

  char buf[16];
  strncpy(buf, companionIp, sizeof buf - 1);
  buf[sizeof buf - 1] = 0;
  int len = strlen(buf);

  tft.fillScreen(TFT_BLACK);
  drawKeypadHeader(buf, nullptr, TFT_WHITE);
  for (int i = 0; i < 16; i++) drawButton(pad[i]);

  while (true) {
    int i = waitForButton(pad, 16);
    if (i == 12) return allowUsb ? ENTRY_USB : ENTRY_CANCEL;
    if (i == 3) {
      if (len > 0) buf[--len] = 0;
    } else if (i == 11) {
      len = 0;
      buf[0] = 0;
    } else if (i == 15) {
      if (parseIp(buf)) {
        strncpy(companionIp, buf, sizeof companionIp - 1);
        companionIp[sizeof companionIp - 1] = 0;
        return ENTRY_SAVED;
      }
      drawKeypadHeader(buf, "Invalid IP", TFT_RED);
      delay(1000);
    } else if (len < 15) {
      buf[len++] = labels[i][0];
      buf[len] = 0;
    }
    drawKeypadHeader(buf, nullptr, TFT_WHITE);
  }
}

const char SETUP_PAGE[] = R"HTML(<!DOCTYPE html><html><head><meta name="viewport" content="width=device-width,initial-scale=1">
<title>CYD Companion Setup</title></head>
<body style="font-family:sans-serif;max-width:420px;margin:24px auto;padding:0 12px">
<h2>CYD Companion Satellite</h2>
<form method="POST" action="/save">
<label>WiFi network name<br><input name="ssid" maxlength="32" required style="width:100%"></label><br><br>
<label>WiFi password<br><input name="pass" type="password" maxlength="63" style="width:100%"></label><br><br>
<label>Companion IP address<br><input name="ip" placeholder="192.168.1.50" maxlength="15" required style="width:100%"></label><br><br>
<button type="submit" style="padding:10px 18px;font-size:16px">Save and connect</button>
</form></body></html>)HTML";

void handleSetupRoot() {
  web.send(200, "text/html", SETUP_PAGE);
}

void handleSetupRedirect() {
  web.sendHeader("Location", "http://192.168.4.1/", true);
  web.send(302, "text/plain", "");
}

void handleSetupSave() {
  String ssid = web.arg("ssid");
  String pass = web.arg("pass");
  String ip = web.arg("ip");
  if (ssid.length() == 0 || ssid.length() > 32 || pass.length() > 63 || !parseIp(ip.c_str())) {
    web.send(400, "text/plain", "Check the network name, password (max 63 characters) and Companion IP.");
    return;
  }
  strncpy(wifiSsid, ssid.c_str(), sizeof wifiSsid - 1);
  wifiSsid[sizeof wifiSsid - 1] = 0;
  strncpy(wifiPass, pass.c_str(), sizeof wifiPass - 1);
  wifiPass[sizeof wifiPass - 1] = 0;
  strncpy(companionIp, ip.c_str(), sizeof companionIp - 1);
  companionIp[sizeof companionIp - 1] = 0;
  linkMode = LINK_NET;
  saveConfig();
  web.send(200, "text/plain", "Saved. The CYD is restarting and will join your WiFi network.");
  delay(1500);
  ESP.restart();
}

int pollButton(const Button* b, int n) {
  static bool wasDown = false;
  int x, y;
  bool down = readScreenTouch(x, y);
  int hit = -1;
  if (down && !wasDown) {
    for (int i = 0; i < n; i++) {
      if (b[i].w > 0 && x >= b[i].x && x < b[i].x + b[i].w && y >= b[i].y && y < b[i].y + b[i].h) {
        hit = i;
        break;
      }
    }
  }
  wasDown = down;
  return hit;
}

void drawSetupScreen(const Button* b, int n) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextFont(4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("WiFi setup", tft.width() / 2, 6);
  tft.setTextFont(2);
  tft.setTextDatum(TL_DATUM);
  tft.drawString("1. Join WiFi:", 12, 44);
  tft.drawString("   " SETUP_AP_SSID, 12, 62);
  tft.drawString("   Password: " SETUP_AP_PASS, 12, 80);
  tft.drawString("2. Browser: 192.168.4.1", 12, 98);
  tft.drawString("3. Enter WiFi + Companion IP", 12, 116);
  for (int i = 0; i < n; i++) drawButton(b[i]);
}

PortalResult setupPortal(bool allowBack) {
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(SETUP_AP_SSID, SETUP_AP_PASS);
  dns.start(53, "*", WiFi.softAPIP());
  web.on("/", HTTP_GET, handleSetupRoot);
  web.on("/save", HTTP_POST, handleSetupSave);
  web.onNotFound(handleSetupRedirect);
  web.begin();

  Button b[2] = {
      {allowBack ? 10 : (screenW - buttonW) / 2, screenH - 80, buttonW, 60, "Use USB", TFT_DARKGREY},
      {screenW - 10 - buttonW, screenH - 80, allowBack ? buttonW : 0, 60, "Back", TFT_DARKGREY},
  };
  drawSetupScreen(b, 2);

  PortalResult result = PORTAL_BACK;
  while (true) {
    dns.processNextRequest();
    web.handleClient();
    int hit = pollButton(b, 2);
    if (hit == 0) {
      result = PORTAL_USB;
      break;
    }
    if (hit == 1) break;
    delay(2);
  }

  web.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  return result;
}

void runSetupPortal(bool allowBack) {
  if (setupPortal(allowBack) == PORTAL_USB) {
    linkMode = LINK_USB;
    saveConfig();
  }
}

void drawSettings(const Button* b, int n) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextFont(4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Settings", tft.width() / 2, 6);
  tft.setTextFont(2);
  char info[48];
  if (linkMode != LINK_NET) {
    snprintf(info, sizeof info, "USB   v%s", FW_VERSION);
  } else if (WiFi.status() == WL_CONNECTED) {
    snprintf(info, sizeof info, "ESP IP %s   v%s", WiFi.localIP().toString().c_str(), FW_VERSION);
  } else {
    snprintf(info, sizeof info, "ESP not on WiFi   v%s", FW_VERSION);
  }
  tft.drawString(info, tft.width() / 2, 34);
  for (int i = 0; i < n; i++) drawButton(b[i]);
}

// --- Firmware update: checked and installed by hand from settings, over HTTPS from GitHub Releases ---

String updateError;

void drawUpdateScreen(const char* title, const char* line1, const char* line2) {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextFont(2);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(title, tft.width() / 2, 30);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString(line1, tft.width() / 2, 80);
  tft.drawString(line2, tft.width() / 2, 104);
}

void waitForOk() {
  Button ok = {(screenW - buttonW) / 2, screenH - 70, buttonW, 52, "OK", TFT_DARKGREY};
  drawButton(ok);
  waitForButton(&ok, 1);
}

// Two-button question. Returns true if the left (yes) button is tapped.
bool confirmChoice(const char* title, const char* line1, const char* line2, const char* yes, const char* no) {
  drawUpdateScreen(title, line1, line2);
  Button choice[2] = {
      {10, screenH - 70, buttonW, 52, yes, TFT_DARKGREEN},
      {screenW - 10 - buttonW, screenH - 70, buttonW, 52, no, TFT_DARKGREY},
  };
  drawButton(choice[0]);
  drawButton(choice[1]);
  return waitForButton(choice, 2) == 0;
}

void showUpdateError(const char* what) {
  drawUpdateScreen("Update failed", what, updateError.c_str());
  waitForOk();
}

void drawUpdateProgress(int percent) {
  int barW = screenW - 40;
  tft.fillRect(20, 140, barW, 20, 0x2104);
  tft.fillRect(20, 140, barW * percent / 100, 20, TFT_GREEN);
  char label[8];
  snprintf(label, sizeof label, "%d%%", percent);
  tft.fillRect(0, 170, screenW, 20, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(label, screenW / 2, 172);
}

bool ensureWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (!wifiSsid[0]) return false;
  drawUpdateScreen("Update", "Connecting to WiFi...", wifiSsid);
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSsid, wifiPass);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(100);
  return WiFi.status() == WL_CONNECTED;
}

// GET a small text file from GitHub, such as version.txt or SHA256SUMS.
bool httpGetText(const char* url, String& body, size_t maxBytes) {
  NetworkClientSecure client;
  client.setCACert(GITHUB_ROOT_CA);
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(client, url)) {
    updateError = "Bad update address";
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    updateError = "GitHub replied " + String(code);
    http.end();
    return false;
  }
  body = http.getString();
  http.end();
  if (body.length() == 0 || body.length() > maxBytes) {
    updateError = "Unexpected reply from GitHub";
    return false;
  }
  return true;
}

// Digits and dots only, such as "1.0.1".
bool validVersion(const String& v) {
  if (v.length() == 0 || v.length() > 16) return false;
  for (size_t i = 0; i < v.length(); i++) {
    char c = v[i];
    if (!((c >= '0' && c <= '9') || c == '.')) return false;
  }
  return true;
}

void parseVersion(const String& s, int out[3]) {
  out[0] = out[1] = out[2] = 0;
  int part = 0;
  for (size_t i = 0; i < s.length() && part < 3; i++) {
    char c = s[i];
    if (c >= '0' && c <= '9') out[part] = out[part] * 10 + (c - '0');
    else if (c == '.') part++;
    else break;
  }
}

bool isNewerVersion(const String& remote, const char* installed) {
  int r[3], cur[3];
  parseVersion(remote, r);
  parseVersion(String(installed), cur);
  for (int i = 0; i < 3; i++) {
    if (r[i] != cur[i]) return r[i] > cur[i];
  }
  return false;
}

char lowerHex(char c) {
  return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

bool digestMatches(const uint8_t* digest, const String& expectedHex) {
  if (expectedHex.length() != 64) return false;
  for (int i = 0; i < 32; i++) {
    char pair[3];
    snprintf(pair, sizeof pair, "%02x", digest[i]);
    if (lowerHex(expectedHex[2 * i]) != pair[0] || lowerHex(expectedHex[2 * i + 1]) != pair[1]) return false;
  }
  return true;
}

// Download the app image into the inactive OTA slot. The checksum is checked before the slot is
// activated, so a corrupt or tampered download leaves the running firmware untouched.
bool downloadAndFlash(const char* url, const String& expectedHex) {
  NetworkClientSecure client;
  client.setCACert(GITHUB_ROOT_CA);
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(30000);
  if (!http.begin(client, url)) {
    updateError = "Bad update address";
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    updateError = "GitHub replied " + String(code);
    http.end();
    return false;
  }
  int total = http.getSize();
  if (total <= 0) {
    updateError = "No file size from GitHub";
    http.end();
    return false;
  }
  if (!Update.begin(total)) {
    updateError = Update.errorString();
    http.end();
    return false;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);

  NetworkClient *stream = http.getStreamPtr();
  uint8_t buf[1024];
  int done = 0, lastPercent = -1;
  unsigned long lastData = millis();
  bool ok = true;
  while (done < total) {
    if (!http.connected() && stream->available() == 0) {
      updateError = "Download stopped early";
      ok = false;
      break;
    }
    int avail = stream->available();
    if (avail == 0) {
      if (millis() - lastData > 15000) {
        updateError = "Download timed out";
        ok = false;
        break;
      }
      delay(1);
      continue;
    }
    int n = stream->readBytes(buf, min((int)sizeof buf, min(avail, total - done)));
    if (n <= 0) continue;
    lastData = millis();
    if (Update.write(buf, n) != (size_t)n) {
      updateError = Update.errorString();
      ok = false;
      break;
    }
    mbedtls_sha256_update(&sha, buf, n);
    done += n;
    int percent = done * 100 / total;
    if (percent != lastPercent) {
      drawUpdateProgress(percent);
      lastPercent = percent;
    }
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);
  http.end();

  if (ok && !digestMatches(digest, expectedHex)) {
    updateError = "Checksum does not match";
    ok = false;
  }
  if (!ok) {
    Update.abort();
    return false;
  }
  if (!Update.end(true)) {
    updateError = Update.errorString();
    return false;
  }
  return true;
}

void checkForUpdate() {
  if (!ensureWifi()) {
    drawUpdateScreen("Update", "WiFi is not connected.", "Set WiFi in WiFi setup first.");
    waitForOk();
    return;
  }

  drawUpdateScreen("Update", "Checking GitHub...", "Current version " FW_VERSION);
  String latest;
  if (!httpGetText(UPDATE_BASE_URL "version.txt", latest, 16)) {
    showUpdateError("Could not read version");
    return;
  }
  latest.trim();
  if (!validVersion(latest)) {
    updateError = "Version was: " + latest;
    showUpdateError("Unexpected version");
    return;
  }
  if (!isNewerVersion(latest, FW_VERSION)) {
    drawUpdateScreen("Update", "Already up to date.", "Version " FW_VERSION);
    waitForOk();
    return;
  }

  if (!confirmChoice("Update available", ("Version " + latest).c_str(), "You have " FW_VERSION, "Install", "Cancel")) return;

  drawUpdateScreen("Update", "Reading checksum...", latest.c_str());
  String sums;
  if (!httpGetText(UPDATE_BASE_URL "SHA256SUMS", sums, 512)) {
    showUpdateError("Could not read checksum");
    return;
  }
  String expected;
  int lineStart = 0;
  while (lineStart < (int)sums.length()) {
    int lineEnd = sums.indexOf('\n', lineStart);
    if (lineEnd < 0) lineEnd = sums.length();
    String line = sums.substring(lineStart, lineEnd);
    line.trim();
    if (line.endsWith(UPDATE_APP_NAME) && line.length() >= 64) expected = line.substring(0, 64);
    lineStart = lineEnd + 1;
  }
  if (expected.length() != 64) {
    updateError = "No checksum for the app";
    showUpdateError("Bad checksum file");
    return;
  }

  drawUpdateScreen("Update", "Downloading...", ("Version " + latest).c_str());
  drawUpdateProgress(0);
  if (downloadAndFlash(UPDATE_BASE_URL UPDATE_APP_NAME, expected)) {
    drawUpdateScreen("Update installed", "Restarting...", ("Version " + latest).c_str());
    delay(1500);
    ESP.restart();
  }
  showUpdateError("Update not installed");
}

void settingsMenu() {
  char linkLabel[16];
  char rotLabel[16];
  if (linkMode == LINK_NET) ensureWifi();
  while (true) {
    snprintf(linkLabel, sizeof linkLabel, "Link: %s", linkMode == LINK_NET ? "Network" : "USB");
    snprintf(rotLabel, sizeof rotLabel, "Rotate: %d", screenRotation);
    const int top = 56, gap = 6;
    const int rowH = (screenH - top - 6 - 3 * gap) / 4;
    const int row1 = top, row2 = row1 + rowH + gap, row3 = row2 + rowH + gap, row4 = row3 + rowH + gap;
    const int col1 = 10, col2 = screenW - 10 - buttonW;
    Button b[7] = {
        {col1, row1, buttonW, rowH, "Calibrate", 0x2104},
        {col2, row1, buttonW, rowH, "WiFi setup", 0x2104},
        {col1, row2, buttonW, rowH, "Companion IP", 0x2104},
        {col2, row2, buttonW, rowH, linkLabel, 0x2104},
        {col1, row3, buttonW, rowH, rotLabel, 0x2104},
        {col2, row3, buttonW, rowH, "Check for Update", 0x2104},
        {col1, row4, screenW - 20, rowH, "Start", TFT_DARKGREEN},
    };
    drawSettings(b, 7);
    switch (waitForButton(b, 7)) {
      case 0:
        runCalibration();
        break;
      case 1:
        runSetupPortal(true);
        break;
      case 2:
        if (ipEntry(false) == ENTRY_SAVED) saveConfig();
        break;
      case 3:
        linkMode = (linkMode == LINK_NET) ? LINK_USB : LINK_NET;
        saveConfig();
        break;
      case 4: {
        uint8_t next = (screenRotation + 1) & 3;
        String question = "Rotation " + String(next);
        if (confirmChoice("Rotate display?", question.c_str(), "Touch calibration runs again.", "Rotate", "Cancel")) {
          screenRotation = next;
          applyRotation();
          saveConfig();
          runCalibration();
        }
        break;
      }
      case 5:
        checkForUpdate();
        break;
      case 6:
        return;
    }
  }
}

bool holdForSettings() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextFont(2);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  // The display fonts have no bold, so draw the title twice, one pixel apart
  tft.drawString("CYD COMPANION SATELLITE", tft.width() / 2, 90);
  tft.drawString("CYD COMPANION SATELLITE", tft.width() / 2 + 1, 90);
  tft.setTextFont(2);
  tft.drawString("Hold screen for settings", tft.width() / 2, 120);
  unsigned long start = millis();
  unsigned long touchStart = 0;
  while (millis() - start < SPLASH_MS) {
    if (ts.touched()) {
      if (!touchStart) touchStart = millis();
      if (millis() - touchStart >= HOLD_MS) return true;
    } else {
      touchStart = 0;
    }
    delay(10);
  }
  return false;
}

void setup() {
  Serial.setRxBufferSize(4096);
  Serial.begin(SERIAL_BAUD);

  pinMode(BACKLIGHT_PIN, OUTPUT);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(BACKLIGHT_PIN, 5000, 8);
#else
  ledcSetup(0, 5000, 8);
  ledcAttachPin(BACKLIGHT_PIN, 0);
#endif
  setBacklight(100);

  loadConfig();
  tft.init();
  applyRotation();
  tft.invertDisplay(true);
  tft.setSwapBytes(true);
  tft.fillScreen(TFT_BLACK);

  touchSPI.begin(TOUCH_CLK_PIN, TOUCH_MISO_PIN, TOUCH_MOSI_PIN, TOUCH_CS_PIN);
  ts.begin(touchSPI);

  uint64_t mac = ESP.getEfuseMac();
  snprintf(deviceId, sizeof deviceId, "CYD-%04X", (uint16_t)(mac & 0xFFFF));

  loadCalibration();
  if (!calValid) runCalibration();

  if (linkMode == LINK_UNSET) runSetupPortal(false);
  bootLinkMode = linkMode;

  if (holdForSettings()) settingsMenu();

  if (linkMode != bootLinkMode) {
    tft.fillScreen(TFT_BLACK);
    tft.setTextDatum(MC_DATUM);
    tft.setTextFont(2);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("Switching link, restarting...", tft.width() / 2, tft.height() / 2);
    delay(800);
    ESP.restart();
  }

  drawWaitingScreen();
  applyLink();
}

void handleTouch() {
  int x, y;
  bool touched = readScreenTouch(x, y);
  if (touched && heldKey < 0) {
    int k = keyAt(x, y);
    if (k >= 0 && linkReady()) {
      heldKey = k;
      heldSince = millis();
      longPressSent = false;
      sendKeyAction(k, true);
    }
  } else if (touched && heldKey >= 0 && !longPressSent && millis() - heldSince >= LONG_PRESS_MS) {
    longPressSent = true;
    sendLongPressValue(heldKey + 1);
  } else if (!touched && heldKey >= 0) {
    sendKeyAction(heldKey, false);
    if (longPressSent) sendLongPressValue(0);
    heldKey = -1;
    longPressSent = false;
  }
}

void loop() {
  if (linkMode == LINK_NET) {
    if (!netStarted) {
      if (WiFi.status() == WL_CONNECTED && wifiSsid[0]) {
        startNetwork();
      } else if (wifiSsid[0]) {
        setLinkStatus(companionIp[0] ? companionIp : "No IP", "Disconnected");
      }
    } else {
      satellite->loop();
    }
  } else {
    while (Serial.available()) onLinkByte((char)Serial.read());
  }

  handleTouch();
}
