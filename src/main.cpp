// Aiixi-clip: standalone multi-mode display firmware for M5StickC Plus2.
//
// Mode 1 (media): fullscreen GIF/photo playback from LittleFS /media/.
// Mode 2 (music): now-playing display polled from a media_control
//                 server, with synced lyrics (Paxsenix/Apple Music
//                 TTML first, then LRCLIB, NetEase, Kugou).
// Mode 3 (BLE):   offline BLE HID media remote (play/pause/next/
//                 previous/volume), no WiFi needed.
// Mode 4 (clock): large HH:MM:SS + date from the BM8563 RTC,
//                 NTP-corrected when WiFi is up.
// BtnA short press cycles the mode (persisted in NVS);
// BtnA long press opens the WiFi profile menu.
// BtnB short press advances to the next media file (media mode)
// or opens the media control menu (music mode).
// BtnB long press flips the screen 180 degrees (persisted);
// BtnB held at boot forces the configuration access point.
//
// The display is used in landscape orientation: 240x135.

#include <Arduino.h>
#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <AnimatedGIF.h>
#include <mbedtls/base64.h>  // Kugou lyric download is base64 LRC
#include <mbedtls/md.h>      // HMAC-SHA1 for TOTP
#include <vector>
#include <algorithm>
#include <time.h>
#include <sys/time.h>
#include <esp_sntp.h>

// TLS handshake (LRCLIB) plus the poll call chain overflowed the
// default 8KB loop stack (Guru Meditation in mbedtls ecp_mul_comb).
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

static const int SCREEN_W = 240;
static const int SCREEN_H = 135;
static const char* MEDIA_DIR = "/media";
static const char* AP_SSID = "Aiixi-clip";
static const char* AP_PASSWORD = "aiixi-clip";
static const uint32_t MUSIC_POLL_MS = 1000;
static const uint32_t PHOTO_ADVANCE_MS = 10000;

// ---------------------------------------------------------------- config

static const int MAX_WIFI_PROFILES = 5;

struct WifiProfile {
  String ssid;
  String pass;
  bool hotspot = false;  // true: media_control is the gateway (phone)
};

struct Config {
  WifiProfile wifi[MAX_WIFI_PROFILES];
  String mediaUrl = "http://192.168.0.119:8080";
  String mediaKey;
  String webPassword;  // empty = WebUI has no auth (avoid lockout)
  uint8_t brightness = 180;
  uint16_t screenTimeoutSec = 0;  // 0 = never (default)
  uint8_t rotation = 1;  // 1 = normal landscape, 3 = flipped 180
  uint8_t mode = 0;  // 0 = media, 1 = music, 2 = BLE remote, 3 = clock
  bool wifiOff = false;     // radio fully off (menu toggle, persisted)
  uint8_t weatherCounty = 13;  // index into kCounties (13 = 臺南市)
};

// TOTP accounts (label + base32 secret), stored in NVS, managed in
// the WebUI. Secrets are never echoed back to the browser.
static const int MAX_TOTP = 5;
struct TotpEntry {
  String label;
  String secret;  // base32, as entered (normalised on save)
};
static TotpEntry totpEntries[MAX_TOTP];
static int totpCount = 0;

static Config cfg;
static Preferences prefs;
static WebServer server(80);
static bool apMode = false;
static bool uploadActive = false;  // pause polling/GIF while uploading
static bool serverStarted = false;
static int connectedProfile = -1;  // index into cfg.wifi, -1 = none

static void saveConfig() {
  prefs.begin("aiixi-clip", false);
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    prefs.putString(("ssid" + String(i)).c_str(), cfg.wifi[i].ssid);
    prefs.putString(("pass" + String(i)).c_str(), cfg.wifi[i].pass);
    prefs.putUChar(("type" + String(i)).c_str(), cfg.wifi[i].hotspot ? 1 : 0);
  }
  prefs.putString("media_url", cfg.mediaUrl);
  prefs.putString("media_key", cfg.mediaKey);
  prefs.putString("web_pass", cfg.webPassword);
  prefs.putUChar("brightness", cfg.brightness);
  prefs.putUShort("scr_timeout", cfg.screenTimeoutSec);
  prefs.putUChar("rotation", cfg.rotation);
  prefs.putBool("wifi_off", cfg.wifiOff);
  prefs.putUChar("wx_county", cfg.weatherCounty);
  prefs.end();
}

static void saveTotpEntries() {
  prefs.begin("aiixi-clip", false);
  prefs.putUChar("totp_n", (uint8_t)totpCount);
  for (int i = 0; i < MAX_TOTP; i++) {
    prefs.putString(("totp_l" + String(i)).c_str(),
                    i < totpCount ? totpEntries[i].label : String(""));
    prefs.putString(("totp_s" + String(i)).c_str(),
                    i < totpCount ? totpEntries[i].secret : String(""));
  }
  prefs.end();
}

static void loadConfig() {
  prefs.begin("aiixi-clip", true);
  bool migrated = false;
  if (prefs.isKey("ssid0")) {
    for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
      cfg.wifi[i].ssid = prefs.getString(("ssid" + String(i)).c_str(), "");
      cfg.wifi[i].pass = prefs.getString(("pass" + String(i)).c_str(), "");
      cfg.wifi[i].hotspot =
          prefs.getUChar(("type" + String(i)).c_str(), 0) != 0;
    }
  } else if (prefs.isKey("ssid") || prefs.isKey("ssid2")) {
    // Migrate the old two-profile layout: home first, hotspot second.
    cfg.wifi[0].ssid = prefs.getString("ssid", "");
    cfg.wifi[0].pass = prefs.getString("pass", "");
    cfg.wifi[0].hotspot = false;
    cfg.wifi[1].ssid = prefs.getString("ssid2", "");
    cfg.wifi[1].pass = prefs.getString("pass2", "");
    cfg.wifi[1].hotspot = true;
    migrated = true;
  }
  cfg.mediaUrl = prefs.getString("media_url", cfg.mediaUrl);
  cfg.mediaKey = prefs.getString("media_key", "");
  cfg.webPassword = prefs.getString("web_pass", "");
  cfg.brightness = prefs.getUChar("brightness", cfg.brightness);
  cfg.screenTimeoutSec = prefs.getUShort("scr_timeout", 0);
  cfg.rotation = prefs.getUChar("rotation", cfg.rotation);
  if (cfg.rotation != 1 && cfg.rotation != 3) cfg.rotation = 1;
  cfg.mode = prefs.getUChar("mode", 0);
  if (cfg.mode > 3) cfg.mode = 0;
  cfg.wifiOff = prefs.getBool("wifi_off", false);
  cfg.weatherCounty = prefs.getUChar("wx_county", cfg.weatherCounty);
  totpCount = prefs.getUChar("totp_n", 0);
  if (totpCount > MAX_TOTP) totpCount = MAX_TOTP;
  for (int i = 0; i < totpCount; i++) {
    totpEntries[i].label =
        prefs.getString(("totp_l" + String(i)).c_str(), "");
    totpEntries[i].secret =
        prefs.getString(("totp_s" + String(i)).c_str(), "");
  }
  prefs.end();
  while (cfg.mediaUrl.endsWith("/")) cfg.mediaUrl.remove(cfg.mediaUrl.length() - 1);
  if (migrated) {
    Serial.println("config: migrated old WiFi profiles");
    saveConfig();
  }
}

static void saveMode() {
  prefs.begin("aiixi-clip", false);
  prefs.putUChar("mode", cfg.mode);
  prefs.end();
}

static void saveRotation() {
  prefs.begin("aiixi-clip", false);
  prefs.putUChar("rotation", cfg.rotation);
  prefs.end();
}

// ------------------------------------------------- screen timeout/brightness
// Adjustable from the music/BLE menus and the WebUI; persisted in NVS.
static bool screenOff = false;
static uint32_t lastActivityAt = 0;  // last button press (screen timeout)
static bool suppressButtons = false;  // swallow the wake-up press

static void saveDisplaySettings() {
  prefs.begin("aiixi-clip", false);
  prefs.putUChar("brightness", cfg.brightness);
  prefs.putUShort("scr_timeout", cfg.screenTimeoutSec);
  prefs.end();
}

static String screenTimeoutLabel() {
  switch (cfg.screenTimeoutSec) {
    case 30: return "熄屏：30秒";
    case 60: return "熄屏：1分鐘";
    case 180: return "熄屏：3分鐘";
    case 300: return "熄屏：5分鐘";
    default: return "熄屏：關";
  }
}

static void cycleScreenTimeout() {
  static const uint16_t kOptions[] = {0, 30, 60, 180, 300};
  int next = 0;
  for (int i = 0; i < 5; i++) {
    if (kOptions[i] == cfg.screenTimeoutSec) next = (i + 1) % 5;
  }
  cfg.screenTimeoutSec = kOptions[next];
  saveDisplaySettings();
  Serial.printf("display: screen timeout %u s\n", cfg.screenTimeoutSec);
}

// Brightness steps are 10%, 20%, ..., 100% everywhere (menus and
// WebUI); cfg.brightness itself stays the raw 0-255 panel value.
static int brightnessPct() {
  return (cfg.brightness * 100 + 127) / 255;
}

static void setBrightnessPct(int pct) {
  if (pct < 10) pct = 10;
  if (pct > 100) pct = 100;
  cfg.brightness = (uint8_t)((pct * 255 + 50) / 100);
}

static String brightnessLabel() {
  return "亮度：" + String(brightnessPct()) + "%";
}

static void cycleBrightness() {
  // Snap a stored off-step value to the nearest 10% step, then move
  // one step up, wrapping 100% back to 10%.
  int cur = ((brightnessPct() + 5) / 10) * 10;
  if (cur < 10) cur = 10;
  if (cur > 100) cur = 100;
  setBrightnessPct(cur >= 100 ? 10 : cur + 10);
  M5.Display.setBrightness(cfg.brightness);
  saveDisplaySettings();
  Serial.printf("display: brightness %u (%d%%)\n", cfg.brightness,
                brightnessPct());
}

// WiFi on/off toggle (all menus). Turning off kills the radio
// entirely: no reconnect attempts, no config AP, no mDNS/SSE.
// Turning on resumes the normal profile-connect flow. Menu only:
// a WebUI switch would lock the user out of the WebUI itself.
static void setWifiOff(bool off);  // defined in the network section
static String wifiToggleLabel() {
  return cfg.wifiOff ? "WiFi：關" : "WiFi：開";
}
static void cycleWifiToggle() { setWifiOff(!cfg.wifiOff); }

// media_control base URL for the current connection. On a hotspot-type
// profile the phone itself is the gateway, so the LAN address in
// cfg.mediaUrl is unreachable; use the gateway IP with the same port.
static String effectiveMediaUrl() {
  if (connectedProfile < 0 || connectedProfile >= MAX_WIFI_PROFILES ||
      !cfg.wifi[connectedProfile].hotspot) {
    return cfg.mediaUrl;
  }
  int port = 8080;
  int scheme = cfg.mediaUrl.indexOf("://");
  int colon = cfg.mediaUrl.indexOf(':', scheme >= 0 ? scheme + 3 : 0);
  if (colon >= 0) {
    int parsed = cfg.mediaUrl.substring(colon + 1).toInt();
    if (parsed > 0) port = parsed;
  }
  return "http://" + WiFi.gatewayIP().toString() + ":" + String(port);
}

// ---------------------------------------------------------------- clock
// Taiwan time (UTC+8, no DST). The Plus2's BM8563 hardware RTC
// (AXP192 LDO1 rail) keeps time while the battery has charge, even
// powered off: boot loads system time from it, NTP sync and manual
// WebUI set write back to it. Stored as local Taiwan time.
static bool ntpSyncPending = false;

// Write current system time to the BM8563. Called only on sync
// events (NTP completion, manual set), never periodically.
static void writeRtc() {
  if (!M5.Rtc.isEnabled()) return;
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);
  M5.Rtc.setDateTime(&tmv);
  Serial.printf("rtc: written %04d-%02d-%02d %02d:%02d:%02d\n",
                tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

// Boot: seed system time from the BM8563 so the clock works
// immediately, offline included. VL flag = RTC lost power at some
// point (battery fully drained), contents untrustworthy.
static void loadRtc() {
  m5::rtc_datetime_t dt;
  bool ok = M5.Rtc.isEnabled() && M5.Rtc.getDateTime(&dt) &&
            !M5.Rtc.getVoltLow() && dt.date.year >= 2024 &&
            dt.date.year <= 2099 && dt.date.month >= 1 &&
            dt.date.month <= 12 && dt.date.date >= 1 &&
            dt.date.date <= 31 && dt.time.hours <= 23 &&
            dt.time.minutes <= 59 && dt.time.seconds <= 59;
  if (!ok) {
    Serial.println("rtc: invalid/empty");
    return;
  }
  struct tm tmv = {};
  tmv.tm_year = dt.date.year - 1900;
  tmv.tm_mon = dt.date.month - 1;
  tmv.tm_mday = dt.date.date;
  tmv.tm_hour = dt.time.hours;
  tmv.tm_min = dt.time.minutes;
  tmv.tm_sec = dt.time.seconds;
  tmv.tm_isdst = -1;
  struct timeval tv = {mktime(&tmv), 0};
  settimeofday(&tv, nullptr);
  Serial.printf("rtc: loaded %04d-%02d-%02d %02d:%02d:%02d\n",
                dt.date.year, dt.date.month, dt.date.date,
                dt.time.hours, dt.time.minutes, dt.time.seconds);
}

static void startNtp() {
  configTzTime("CST-8", "pool.ntp.org", "time.google.com");
  ntpSyncPending = true;
  Serial.println("ntp: sync requested (pool.ntp.org, time.google.com)");
}

// Log once when SNTP reports a completed sync.
static void clockService() {
  if (!ntpSyncPending) return;
  static uint32_t lastCheckAt = 0;
  if (millis() - lastCheckAt < 1000) return;
  lastCheckAt = millis();
  if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
    ntpSyncPending = false;
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    Serial.printf("ntp: synced %04d-%02d-%02d %02d:%02d:%02d\n",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    writeRtc();
  }
}

static bool clockValid() { return time(nullptr) > 1700000000; }

// "HH:MM" for the menu header, "--:--" while unset.
static String clockLabel() {
  if (!clockValid()) return "--:--";
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", tmv.tm_hour, tmv.tm_min);
  return String(buf);
}

// ---------------------------------------------------------------- text

// True when the UTF-8 string contains hiragana or katakana, in which
// case the Japanese efont is a better match than the Chinese one.
static bool containsKana(const String& s) {
  for (size_t i = 0; i + 2 < s.length(); i++) {
    uint8_t a = (uint8_t)s[i], b = (uint8_t)s[i + 1];
    // U+3040..U+30FF encodes as E3 81/82/83 xx in UTF-8.
    if (a == 0xE3 && (b == 0x81 || b == 0x82 || b == 0x83)) return true;
  }
  return false;
}

// Spanish/Latin-1 accents (á é í ó ú ü ñ ¡ ¿, U+00A1..U+00FF):
// efontTW has almost no Latin-1 glyphs (verified by parsing its
// U8g2 glyph table: only § ¯ ° ± · × ÷ above ASCII), while the
// already-linked efontJA fonts carry the full Latin-1 range, so
// accented Latin text renders with the JA font at zero flash cost.
// Mixed CJK+accent text keeps TW (JA may lack Traditional glyphs);
// accents then show as dummy boxes, the rarer case.
static bool containsLatin1Accent(const String& s) {
  for (size_t i = 0; i + 1 < s.length(); i++) {
    uint8_t a = (uint8_t)s[i], b = (uint8_t)s[i + 1];
    // U+00A0..U+00BF = C2 A0..BF (¡ ¿), U+00C0..U+00FF = C3 80..BF
    if ((a == 0xC2 && b >= 0xA1) || a == 0xC3) return true;
  }
  return false;
}
static bool containsCjk(const String& s) {
  for (size_t i = 0; i + 2 < s.length(); i++) {
    uint8_t a = (uint8_t)s[i];
    if (a >= 0xE4 && a <= 0xE9) return true;  // U+4000..U+9FFF lead
  }
  return false;
}

static const lgfx::IFont* pickFont(const String& s, int size) {
  bool ja = containsKana(s) ||
            (containsLatin1Accent(s) && !containsCjk(s));
  if (size >= 16) return ja ? (const lgfx::IFont*)&lgfx::fonts::efontJA_16
                            : (const lgfx::IFont*)&lgfx::fonts::efontTW_16;
  if (size >= 14) return ja ? (const lgfx::IFont*)&lgfx::fonts::efontJA_14
                            : (const lgfx::IFont*)&lgfx::fonts::efontTW_14;
  return ja ? (const lgfx::IFont*)&lgfx::fonts::efontJA_12
            : (const lgfx::IFont*)&lgfx::fonts::efontTW_12;
}

static size_t utf8Len(const String& s, size_t i) {
  uint8_t c = (uint8_t)s[i];
  if (c < 0x80) return 1;
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

// Draw text wrapped to maxWidth, at most maxLines lines.
static void drawWrapped(const String& text, int x, int y, int maxWidth,
                        int fontSize, uint16_t color, int maxLines,
                        bool centered = false) {
  auto& d = M5.Display;
  d.setFont(pickFont(text, fontSize));
  d.setTextColor(color, TFT_BLACK);
  d.setTextDatum(top_left);
  int lineH = fontSize + 3;
  size_t start = 0;
  for (int line = 0; line < maxLines && start < text.length(); line++) {
    size_t end = start;
    size_t lastFit = start;
    while (end < text.length()) {
      if (text[end] == '\n') break;
      size_t next = end + utf8Len(text, end);
      if (d.textWidth(text.substring(start, next)) > maxWidth) break;
      end = next;
      lastFit = end;
    }
    if (lastFit == start && end < text.length()) {
      lastFit = start + utf8Len(text, start);
    }
    String part = text.substring(start, lastFit);
    part.trim();
    int drawX = centered ? x + (maxWidth - d.textWidth(part)) / 2 : x;
    d.drawString(part, drawX, y + line * lineH);
    start = lastFit;
    if (start < text.length() && text[start] == '\n') start++;
    while (start < text.length() && text[start] == ' ') start++;
  }
}

// How many wrapped lines drawWrapped would produce (capped).
static int countWrappedLines(const String& text, int maxWidth, int fontSize,
                             int maxLines) {
  auto& d = M5.Display;
  d.setFont(pickFont(text, fontSize));
  int lines = 0;
  size_t start = 0;
  while (start < text.length() && lines < maxLines) {
    size_t end = start;
    size_t lastFit = start;
    while (end < text.length()) {
      if (text[end] == '\n') break;
      size_t next = end + utf8Len(text, end);
      if (d.textWidth(text.substring(start, next)) > maxWidth) break;
      end = next;
      lastFit = end;
    }
    if (lastFit == start && end < text.length())
      lastFit = start + utf8Len(text, start);
    lines++;
    start = lastFit;
    if (start < text.length() && text[start] == '\n') start++;
    while (start < text.length() && text[start] == ' ') start++;
  }
  return lines > 0 ? lines : 1;
}

// Truncate with an ellipsis to fit maxWidth at the current font.
static String truncateToWidth(const String& text, int maxWidth) {
  auto& d = M5.Display;
  if (d.textWidth(text) <= maxWidth) return text;
  String out = text;
  while (out.length() && d.textWidth(out + "…") > maxWidth) {
    size_t i = out.length() - 1;
    while (i > 0 && ((uint8_t)out[i] & 0xC0) == 0x80) i--;
    out.remove(i);
  }
  return out + "…";
}

static void drawBattery() {
  int level = M5.Power.getBatteryLevel();
  if (level < 0) return;
  auto& d = M5.Display;
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0x8C71, TFT_BLACK);
  d.setTextDatum(top_right);
  d.drawString(String(level) + "%", SCREEN_W - 3, 2);
  d.setTextDatum(top_left);
}

static void drawStatus(const String& title, const String& detail) {
  M5.Display.fillScreen(TFT_BLACK);
  drawWrapped(title, 10, 30, SCREEN_W - 20, 16, TFT_WHITE, 2);
  if (detail.length()) drawWrapped(detail, 10, 75, SCREEN_W - 20, 14, 0xBDF7, 3);
  drawBattery();
}

// ---------------------------------------------------------------- media mode

static std::vector<String> mediaFiles;
static int mediaIndex = 0;
static uint32_t mediaShownAt = 0;
static bool mediaDirty = true;

static AnimatedGIF gif;
static File gifFile;
static bool gifOpen = false;
static uint32_t gifNextFrameAt = 0;
static bool gifEnded = false;  // last frame shown, reopen when due
static int gifDstX = 0, gifDstY = 0, gifDstW = SCREEN_W, gifDstH = SCREEN_H;
static int gifSrcW = 1, gifSrcH = 1;
// Persistent composite canvas: partial frames and transparency must
// composite over the previous frame, so lines cannot go straight to
// the display. Allocated in PSRAM on first use (240*135*2 = 65KB).
static uint16_t* gifCanvas = nullptr;
static uint16_t* gifCanvasBackup = nullptr;  // disposal method 3
static bool gifFrameStart = true;  // next draw callback begins a frame
static bool gifPrevValid = false;
static int gifPrevX = 0, gifPrevY = 0, gifPrevW = 0, gifPrevH = 0;
static uint8_t gifPrevDisposal = 0;
static uint16_t gifPrevBg = 0;
// Cached dst-column -> src-index map for the current frame rect.
// Recomputing it per pixel with 64-bit division was a major decode
// cost on large GIFs and dragged the frame rate below nominal.
static int16_t gifColMap[SCREEN_W];
static int gifColMapX = -1, gifColMapW = -1;
static uint32_t gifStatFrames = 0, gifStatDelayMs = 0;
static uint32_t gifStatFirstAt = 0, gifStatLastAt = 0;

static bool hasExt(const String& name, const char* ext) {
  String n = name;
  n.toLowerCase();
  return n.endsWith(ext);
}

static void refreshMediaList() {
  mediaFiles.clear();
  File dir = LittleFS.open(MEDIA_DIR);
  if (!dir) return;
  File f = dir.openNextFile();
  while (f) {
    String name = f.name();
    if (!f.isDirectory() &&
        (hasExt(name, ".gif") || hasExt(name, ".jpg") || hasExt(name, ".jpeg"))) {
      mediaFiles.push_back(name);
    }
    f = dir.openNextFile();
  }
  std::sort(mediaFiles.begin(), mediaFiles.end());
  if (mediaIndex >= (int)mediaFiles.size()) mediaIndex = 0;
}

// AnimatedGIF file callbacks backed by LittleFS.
static void* gifOpenCb(const char* filename, int32_t* pFileSize) {
  gifFile = LittleFS.open(filename, "r");
  if (!gifFile) return nullptr;
  *pFileSize = gifFile.size();
  return &gifFile;
}
static void gifCloseCb(void*) { if (gifFile) gifFile.close(); }
static int32_t gifReadCb(GIFFILE* pFile, uint8_t* pBuf, int32_t iLen) {
  File* f = (File*)pFile->fHandle;
  if (!f) return 0;
  if (pFile->iSize - pFile->iPos < iLen) iLen = pFile->iSize - pFile->iPos;
  if (iLen <= 0) return 0;
  int32_t got = (int32_t)f->read(pBuf, iLen);
  pFile->iPos += got;
  return got;
}
static int32_t gifSeekCb(GIFFILE* pFile, int32_t iPosition) {
  File* f = (File*)pFile->fHandle;
  if (!f) return 0;
  if (iPosition < 0) iPosition = 0;
  else if (iPosition >= pFile->iSize) iPosition = pFile->iSize - 1;
  pFile->iPos = iPosition;
  f->seek(iPosition);
  return iPosition;
}

// Map a source-space rect to destination pixels and fill it.
static void gifFillSrcRect(int sx, int sy, int sw, int sh, uint16_t color) {
  int x0 = gifDstX + (int)((int64_t)sx * gifDstW / gifSrcW);
  int x1 = gifDstX + (int)((int64_t)(sx + sw) * gifDstW / gifSrcW);
  int y0 = gifDstY + (int)((int64_t)sy * gifDstH / gifSrcH);
  int y1 = gifDstY + (int)((int64_t)(sy + sh) * gifDstH / gifSrcH);
  if (x1 <= x0) x1 = x0 + 1;
  if (y1 <= y0) y1 = y0 + 1;
  for (int y = max(y0, 0); y < min(y1, SCREEN_H); y++) {
    for (int x = max(x0, 0); x < min(x1, SCREEN_W); x++) {
      gifCanvas[y * SCREEN_W + x] = color;
    }
  }
}

// One source line of palette indices, scaled nearest-neighbour into
// the composite canvas. Transparent pixels keep the previous frame;
// disposal of the previous frame is applied at frame start.
static void gifDrawCb(GIFDRAW* pDraw) {
  if (!gifCanvas) return;
  if (gifFrameStart) {
    gifFrameStart = false;
    if (gifPrevValid && gifPrevDisposal == 2) {
      // Restore previous frame area to background color.
      gifFillSrcRect(gifPrevX, gifPrevY, gifPrevW, gifPrevH, gifPrevBg);
    } else if (gifPrevValid && gifPrevDisposal == 3 && gifCanvasBackup) {
      memcpy(gifCanvas, gifCanvasBackup,
             SCREEN_W * SCREEN_H * sizeof(uint16_t));
    }
    if (pDraw->ucDisposalMethod == 3 && gifCanvasBackup) {
      memcpy(gifCanvasBackup, gifCanvas,
             SCREEN_W * SCREEN_H * sizeof(uint16_t));
    }
    gifPrevValid = true;
    gifPrevX = pDraw->iX;
    gifPrevY = pDraw->iY;
    gifPrevW = pDraw->iWidth;
    gifPrevH = pDraw->iHeight;
    gifPrevDisposal = pDraw->ucDisposalMethod;
    gifPrevBg = pDraw->pPalette[pDraw->ucBackground];
  }
  int srcY = pDraw->iY + pDraw->y;
  int dstY0 = gifDstY + (int)((int64_t)srcY * gifDstH / gifSrcH);
  int dstY1 = gifDstY + (int)((int64_t)(srcY + 1) * gifDstH / gifSrcH);
  if (dstY1 <= dstY0) dstY1 = dstY0 + 1;
  int dstX0 = gifDstX + (int)((int64_t)pDraw->iX * gifDstW / gifSrcW);
  int dstX1 = gifDstX + (int)((int64_t)(pDraw->iX + pDraw->iWidth) * gifDstW / gifSrcW);
  if (dstX1 <= dstX0) dstX1 = dstX0 + 1;
  if (gifColMapX != pDraw->iX || gifColMapW != pDraw->iWidth) {
    gifColMapX = pDraw->iX;
    gifColMapW = pDraw->iWidth;
    for (int dx = 0; dx < SCREEN_W; dx++) {
      int sx = (int)((int64_t)(dx - gifDstX) * gifSrcW / gifDstW) - pDraw->iX;
      if (sx < 0) sx = 0;
      if (sx >= pDraw->iWidth) sx = pDraw->iWidth - 1;
      gifColMap[dx] = (int16_t)sx;
    }
  }
  for (int y = max(dstY0, 0); y < min(dstY1, SCREEN_H); y++) {
    uint16_t* row = gifCanvas + y * SCREEN_W;
    for (int dx = max(dstX0, 0); dx < min(dstX1, SCREEN_W); dx++) {
      uint8_t idx = pDraw->pPixels[gifColMap[dx]];
      if (pDraw->ucHasTransparency && idx == pDraw->ucTransparent) continue;
      row[dx] = pDraw->pPalette[idx];
    }
  }
}

static void closeGif() {
  if (gifOpen) {
    gif.close();
    gifOpen = false;
  }
}

// Minimal JPEG dimension reader (SOF0/SOF1/SOF2 scan) for scale-to-fit.
static bool jpegSize(const String& path, int& w, int& h,
                     bool* progressive = nullptr) {
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  uint8_t buf[4];
  if (f.read(buf, 2) != 2 || buf[0] != 0xFF || buf[1] != 0xD8) { f.close(); return false; }
  while (f.available() > 4) {
    if (f.read(buf, 2) != 2) break;
    if (buf[0] != 0xFF) break;
    uint8_t marker = buf[1];
    if (marker == 0xD9 || marker == 0xDA) break;
    if (f.read(buf, 2) != 2) break;
    int len = (buf[0] << 8) | buf[1];
    if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
      if (progressive) *progressive = (marker == 0xC2);  // SOF2
      uint8_t sof[5];
      if (f.read(sof, 5) != 5) break;
      h = (sof[1] << 8) | sof[2];
      w = (sof[3] << 8) | sof[4];
      f.close();
      return w > 0 && h > 0;
    }
    f.seek(f.position() + len - 2);
  }
  f.close();
  return false;
}

static void showMediaFile() {
  closeGif();
  mediaShownAt = millis();
  if (mediaFiles.empty()) {
    drawStatus("沒有媒體檔案",
               apMode ? String("連上 WiFi 熱點 ") + AP_SSID + "，開 192.168.4.1 上傳 GIF / 照片"
                      : String("開 http://") + WiFi.localIP().toString() + " 上傳 GIF / 照片");
    return;
  }
  String name = mediaFiles[mediaIndex];
  String path = String(MEDIA_DIR) + "/" + name;
  M5.Display.fillScreen(TFT_BLACK);
  if (!gifCanvas) {
    gifCanvas = (uint16_t*)ps_malloc(SCREEN_W * SCREEN_H * sizeof(uint16_t));
    if (!gifCanvas)
      gifCanvas = (uint16_t*)malloc(SCREEN_W * SCREEN_H * sizeof(uint16_t));
    gifCanvasBackup =
        (uint16_t*)ps_malloc(SCREEN_W * SCREEN_H * sizeof(uint16_t));
  }
  if (gifCanvas)
    memset(gifCanvas, 0, SCREEN_W * SCREEN_H * sizeof(uint16_t));
  gifPrevValid = false;
  gifFrameStart = true;

  if (hasExt(name, ".gif")) {
    gif.begin(GIF_PALETTE_RGB565_BE);
    if (gif.open(path.c_str(), gifOpenCb, gifCloseCb, gifReadCb, gifSeekCb, gifDrawCb)) {
      gifOpen = true;
      gifSrcW = max(1, gif.getCanvasWidth());
      gifSrcH = max(1, gif.getCanvasHeight());
      float scale = min((float)SCREEN_W / gifSrcW, (float)SCREEN_H / gifSrcH);
      gifDstW = max(1, (int)(gifSrcW * scale));
      gifDstH = max(1, (int)(gifSrcH * scale));
      gifDstX = (SCREEN_W - gifDstW) / 2;
      gifDstY = (SCREEN_H - gifDstH) / 2;
      gifNextFrameAt = 0;
      gifEnded = false;
      gifColMapX = -1;
      gifStatFrames = 0;
      gifStatDelayMs = 0;
      gifStatFirstAt = 0;
      gifStatLastAt = 0;
      Serial.printf("gif: %s %dx%d -> %dx%d\n", name.c_str(), gifSrcW,
                    gifSrcH, gifDstW, gifDstH);
    } else {
      drawStatus("GIF 開啟失敗", name);
    }
  } else {
    int w = 0, h = 0;
    bool progressive = false;
    float scale = 1.0f;
    if (jpegSize(path, w, h, &progressive)) {
      scale = min((float)SCREEN_W / w, (float)SCREEN_H / h);
    }
    int dw = (int)(w * scale), dh = (int)(h * scale);
    int x = (SCREEN_W - dw) / 2, y = (SCREEN_H - dh) / 2;
    // M5GFX has no DataWrapper for LittleFS, so decode from memory.
    bool ok = false;
    File f = LittleFS.open(path, "r");
    if (f) {
      size_t len = f.size();
      uint8_t* buf = (uint8_t*)ps_malloc(len);
      if (!buf) buf = (uint8_t*)malloc(len);
      if (buf && f.read(buf, len) == len) {
        // Both scale arguments are required; scale_y defaults to 0.
        ok = M5.Display.drawJpg(buf, len, x, y, SCREEN_W, SCREEN_H,
                                0, 0, scale, scale);
      }
      free(buf);
      f.close();
    }
    if (!ok) {
      drawStatus("圖片格式不支援",
                 name + (progressive
                             ? "（漸進式 JPEG，請用 WebUI 轉換後上傳）"
                             : "（需 baseline JPEG，請用 WebUI 轉換後上傳）"));
    }
  }
  drawBattery();
}

static void mediaLoop() {
  if (uploadActive || screenOff) return;  // paused while screen is off
  if (mediaDirty) {
    mediaDirty = false;
    refreshMediaList();
    showMediaFile();
  }
  if (gifOpen && (int32_t)(millis() - gifNextFrameAt) >= 0) {
    if (gifEnded) {  // last frame had its delay: reopen to loop
      if (gifStatFrames > 0) {
        Serial.printf(
            "gif: loop %u frames, avg delay %u ms, avg period %u ms\n",
            (unsigned)gifStatFrames,
            (unsigned)(gifStatDelayMs / gifStatFrames),
            gifStatFrames > 1
                ? (unsigned)((gifStatLastAt - gifStatFirstAt) /
                             (gifStatFrames - 1))
                : 0);
      }
      showMediaFile();
      return;
    }
    // Absolute timeline: this frame was due at gifNextFrameAt, so
    // decode+push time counts toward the delay instead of being
    // added after it (that made playback slower than the file).
    uint32_t frameStart = millis();
    uint32_t dueAt = gifNextFrameAt ? gifNextFrameAt : frameStart;
    if (gifStatFirstAt == 0) gifStatFirstAt = frameStart;
    gifStatLastAt = frameStart;
    int delayMs = 0;
    gifFrameStart = true;
    int rc = gif.playFrame(false, &delayMs);
    if (rc >= 0 && gifCanvas) {
      M5.Display.pushImage(0, 0, SCREEN_W, SCREEN_H, gifCanvas);
      drawBattery();
    }
    // AnimatedGIF returns ms (centiseconds x10, 0 already -> 100).
    // Match browsers: 0/1cs delays display as 100ms. No upper clamp:
    // slideshow GIFs legitimately hold frames for seconds.
    if (delayMs <= 10) delayMs = 100;
    uint32_t nextAt = dueAt + (uint32_t)delayMs;
    uint32_t now = millis();
    if ((int32_t)(now - nextAt) > delayMs) {
      nextAt = now;  // fell far behind: resync, don't burst catch-up
    }
    gifNextFrameAt = nextAt;
    gifStatFrames++;
    gifStatDelayMs += (uint32_t)delayMs;
    if (rc == 0) {
      gifEnded = true;  // hold the last frame for its delay, then loop
    } else if (rc < 0) {
      Serial.printf("gif: playFrame error %d, reopening\n",
                    gif.getLastError());
      gifEnded = true;
    }
  }
  if (!gifOpen && mediaFiles.size() > 1 &&
      millis() - mediaShownAt >= PHOTO_ADVANCE_MS) {
    mediaIndex = (mediaIndex + 1) % mediaFiles.size();
    showMediaFile();
  }
}

static void mediaNext() {
  if (mediaFiles.empty()) { mediaDirty = true; return; }
  mediaIndex = (mediaIndex + 1) % mediaFiles.size();
  showMediaFile();
}

// ---------------------------------------------------------------- music mode

struct LyricLine {
  int32_t timeMs;
  String text;
  String backing;  // backing-vocal line (x-bg), empty when none
};

struct TrackState {
  bool valid = false;
  bool reachable = false;
  String title, artist, album;
  int64_t durationMs = 0;
  int64_t positionMs = 0;
  bool isPlaying = false;
  uint32_t polledAt = 0;
  int64_t timestampMs = 0;  // media_control snapshot time (phone clock)
  String lastError;  // why the last poll failed, shown on screen
};

static TrackState track;
static int64_t serverOffsetMs = 0;  // phone clock minus device millis
static bool serverOffsetValid = false;
// Offset estimate quality: a poll sample's uncertainty is half its
// round-trip time, so only the lowest-RTT sample is kept. An
// epoch-derived estimate (device NTP/RTC clock vs phone clock) is
// a stopgap until a poll sample replaces it.
static uint32_t serverOffsetRttMs = 0xFFFFFFFF;
static bool serverOffsetFromEpoch = false;
static uint32_t serverOffsetAt = 0;
static uint32_t lastCalibPollAt = 0;
// On-device diagnostics (menu status line, no serial needed):
// age of the last snapshot when it was received, and how long the
// last blocking lyrics fetch froze the music loop.
static int64_t lastSnapshotAgeMs = -1;   // -1 = unknown yet
static uint32_t lastLyricsFetchMs = 0;
static std::vector<LyricLine> lyrics;
static String lyricsKey;       // track identity the lyrics belong to
static String plainLyrics;     // fallback when no synced lyrics
static String lyricsSource = "無歌詞";  // provider shown in the menu
static int currentLyricIdx = -2;
static int lastCountdownSec = -1;  // interlude countdown on screen
static int interludeForNextIdx = -999;  // latched interlude target
static int64_t interludeLastPos = -1;
static String drawnTrackKey;   // identity currently on screen
static uint32_t lastPollAt = 0;
static uint32_t lastProgressAt = 0;
static bool musicDirty = true;
static int pollFailStreak = 0;  // consecutive failed polls
static int idleStreak = 0;      // consecutive successful-but-idle polls
static int lyricsAttempts = 0;
// Music display layout: 0 normal, 1 fullscreen lyrics, 2 fullscreen
// title. RAM only - boots back to normal.
static int musicDisplayMode = 0;
static bool controlMenuOpen = false;
static int controlMenuSel = 0;
static uint32_t controlMenuAt = 0;  // last button press in the menu
static int lastMenuSecond = -1;     // header time currently on screen
static int lastMenuCountdown = -2;
static int controlMenuScroll = 0;   // first visible item index
static uint32_t lastMenuHeaderAt = 0;  // per-second header refresh
static uint32_t lyricsRetryAt = 0;
// SSE transport state (media_control /api/events?artwork=0). Polling
// is only a fallback while SSE is down; see sseService()/musicLoop().
static WiFiClient sseClient;
static bool sseConnected = false;    // TCP up (headers may be pending)
static bool sseEstablished = false;  // 200 + headers done, streaming
static bool sseDisabled = false;     // oversized events: poll until
                                     // music mode is re-entered
static size_t sseOversizedBytes = 0; // event size that tripped it
static bool sseRefreshPending = false;
static bool sseFallbackLogged = false;
static bool sseBackoffLogged = false;  // one log per backoff wait
static bool lastSnapshotViaSse = false;
static String sseBaseUrl;            // effectiveMediaUrl() at connect
static uint32_t sseDownSince = 0;
static uint32_t sseNextAttemptAt = 0;
static uint32_t sseLastByteAt = 0;
static int sseBackoffIdx = 0;

static String urlEncode(const String& s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", c);
      out += buf;
    }
  }
  return out;
}

static String trackKeyOf(const TrackState& t) {
  return t.title + "\n" + t.artist + "\n" + String((long)(t.durationMs / 1000));
}

// Parse LRC text ("[mm:ss.xx] words" per line) into timed lines.
// Works on the raw C string so the lyrics are never copied wholesale.
static void parseLrc(const char* lrc) {
  lyrics.clear();
  const char* p = lrc;
  while (*p) {
    const char* nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    String line(p, len);
    p = nl ? nl + 1 : p + len;
    line.trim();
    // A line may carry several timestamps; take the first, strip all.
    int32_t timeMs = -1;
    while (line.startsWith("[")) {
      int close = line.indexOf(']');
      if (close < 0) break;
      String tag = line.substring(1, close);
      int colon = tag.indexOf(':');
      if (colon > 0 && isDigit(tag[0])) {
        int mm = tag.substring(0, colon).toInt();
        float ss = tag.substring(colon + 1).toFloat();
        if (timeMs < 0) timeMs = mm * 60000 + (int32_t)(ss * 1000);
      }
      line = line.substring(close + 1);
      line.trim();
    }
    if (timeMs >= 0 && line.length()) {
      // Fallback providers have no backing track, but many LRCs put
      // backing vocals in trailing parentheses; split those out so
      // they render as the small backing line too.
      String backing;
      int open = -1;
      for (int i = (int)line.length() - 1; i >= 0; i--) {
        if (line[i] == '(') { open = i; break; }
        if (i >= 2 && line.substring(i - 2, i + 1) == "（") {
          open = i - 2;
          break;
        }
      }
      bool closes = line.endsWith(")") || line.endsWith("）");
      if (open > 0 && closes) {
        String main = line.substring(0, open);
        main.trim();
        String inner = line.substring(open);
        inner.replace("(", "");
        inner.replace(")", "");
        inner.replace("（", "");
        inner.replace("）", "");
        inner.trim();
        if (main.length() && inner.length() && inner.length() <= 60) {
          line = main;
          backing = inner;
        }
      }
      lyrics.push_back({timeMs, line, backing});
    }
  }
  std::sort(lyrics.begin(), lyrics.end(),
            [](const LyricLine& a, const LyricLine& b) { return a.timeMs < b.timeMs; });
}


// ------------------------------------------------------------------
// HTTP body pull-stream for ArduinoJson.
//
// HTTPClient::getStream() returns the raw socket: chunked transfer
// encoding is NOT decoded, and a momentary network stall looks like
// EOF to ArduinoJson (the intermittent InvalidInput seen on device).
// This adapter fixes both: it de-chunks when needed, bounds reads by
// Content-Length, and blocks (with an inactivity timeout) instead of
// returning -1 while the connection is still open.
class HttpBodyStream : public Stream {
 public:
  HttpBodyStream(Client* client, bool chunked, int32_t contentLength)
      : client_(client),
        chunked_(chunked),
        remaining_(chunked ? 0 : contentLength) {
    if (!chunked_ && contentLength < 0) setUnbounded();
  }

  // Bytes of decoded body delivered to the reader so far.
  size_t totalRead() const { return totalRead_; }
  bool truncated() const { return truncated_; }

  int available() override {
    if (peeked_ >= 0) return 1;
    if (bufPos_ < bufLen_) return bufLen_ - bufPos_;
    if (done_) return 0;
    int n = client_->available();
    if (remaining_ > 0 && n > remaining_) n = remaining_;
    // Report at least 1 while more may come: read() blocks properly,
    // and ArduinoJson must not mistake a stall for end of input.
    return n > 0 ? n : 1;
  }

  // Buffered: ArduinoJson reads byte by byte, and an unbuffered
  // socket read per byte made a 255KB response take 10 seconds.
  int read() override {
    if (peeked_ >= 0) {
      int c = peeked_;
      peeked_ = -1;
      return c;
    }
    if (bufPos_ >= bufLen_) {
      bufLen_ = readRaw(buf_, sizeof(buf_));
      bufPos_ = 0;
      if (bufLen_ == 0) return -1;
    }
    return buf_[bufPos_++];
  }

  int peek() override {
    if (peeked_ < 0) peeked_ = read();
    return peeked_;
  }

  size_t readBytes(char* buffer, size_t length) override {
    size_t got = 0;
    if (peeked_ >= 0 && length > 0) {
      buffer[0] = (char)peeked_;
      peeked_ = -1;
      got = 1;
    }
    while (got < length && bufPos_ < bufLen_) {
      buffer[got++] = (char)buf_[bufPos_++];
    }
    if (got < length) {
      got += readRaw((uint8_t*)buffer + got, length - got);
    }
    return got;
  }

  size_t write(uint8_t) override { return 0; }

 private:
  // Wait until at least one byte is available, the connection closes,
  // or the inactivity timeout expires. Returns false on EOF/timeout.
  bool waitReadable() {
    uint32_t start = millis();
    while (client_->available() == 0) {
      if (!client_->connected()) return false;
      if (millis() - start > 3000) {
        truncated_ = true;
        return false;
      }
      delay(1);
    }
    return true;
  }

  // Read one CRLF-terminated line directly from the socket (chunk
  // headers and trailers). Returns false on EOF/timeout.
  bool readSocketLine(char* buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
      if (!waitReadable()) return false;
      int c = client_->read();
      if (c < 0) continue;
      if (c == '\n') break;
      if (c != '\r') buf[n++] = (char)c;
    }
    buf[n] = '\0';
    return true;
  }

  // Advance to the next chunk when chunked. Sets done_ at the end.
  bool nextChunk() {
    char line[32];
    if (!readSocketLine(line, sizeof(line))) {
      done_ = true;
      truncated_ = true;
      return false;
    }
    long size = strtol(line, nullptr, 16);  // extensions after ';' ignored
    if (size <= 0) {
      // Terminal chunk: swallow trailer headers up to the empty line.
      while (readSocketLine(line, sizeof(line)) && line[0] != '\0') {
      }
      done_ = true;
      return false;
    }
    remaining_ = (int32_t)size;
    return true;
  }

  // Consume the CRLF that follows each chunk's data.
  void consumeChunkCrlf() {
    char line[8];
    readSocketLine(line, sizeof(line));
  }

  size_t readRaw(uint8_t* dst, size_t want) {
    size_t got = 0;
    while (got < want && !done_) {
      if (remaining_ == 0) {
        if (chunked_) {
          if (!nextChunk()) break;
        } else if (remaining_ == 0 && bounded_) {
          done_ = true;
          break;
        }
        // Unbounded (no length, not chunked): read until close.
      }
      size_t ask = want - got;
      if (remaining_ > 0 && ask > (size_t)remaining_) ask = remaining_;
      if (!waitReadable()) {
        done_ = true;
        if (remaining_ > 0) truncated_ = true;
        break;
      }
      int avail = client_->available();
      if (avail <= 0) continue;
      if (ask > (size_t)avail) ask = avail;
      int n = client_->read(dst + got, ask);
      if (n <= 0) continue;
      if (remaining_ > 0) remaining_ -= n;
      got += n;
      totalRead_ += n;
      if (chunked_ && remaining_ == 0) consumeChunkCrlf();
    }
    return got;
  }

  Client* client_;
  bool chunked_;
  bool bounded_ = true;
  int32_t remaining_;  // bytes left in chunk / body; -1 = until close
  bool done_ = false;
  bool truncated_ = false;
  int peeked_ = -1;
  size_t totalRead_ = 0;
  uint8_t buf_[4096];
  size_t bufPos_ = 0;
  size_t bufLen_ = 0;


 public:
  // Call when the server sent neither chunked nor Content-Length.
  void setUnbounded() {
    bounded_ = false;
    remaining_ = -1;
  }
};

// ArduinoJson allocator backed by PSRAM, so large filtered documents
// (LRCLIB search results) do not exhaust internal RAM.
struct PsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t size) override {
    void* p = ps_malloc(size);
    return p ? p : malloc(size);
  }
  void deallocate(void* p) override { free(p); }
  void* reallocate(void* p, size_t size) override {
    void* q = ps_realloc(p, size);
    return q ? q : realloc(p, size);
  }
};
static PsramAllocator psramAllocator;

// Fetch lyrics for the current track from LRCLIB. Blocking; called
// once per track change. Certificate validation is skipped (the
// device carries no root CA store); this is a public read-only API.
// One LRCLIB request; fills lyrics/plainLyrics on success.
// isSearch=true expects an array and picks the closest duration.
static bool lrclibQuery(const String& url, bool isSearch) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(3000);
  http.setUserAgent("Aiixi-clip/1.0 (M5StickC Plus2 DIY display)");
  static const char* kHeaders[] = {"Transfer-Encoding", "Content-Length"};
  http.collectHeaders(kHeaders, 2);
  if (!http.begin(client, url)) {
    Serial.println("lrclib: begin failed");
    return false;
  }
  int code = http.GET();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    // Filter keeps only the fields we use; search responses carry
    // many full lyric texts and must not land in internal RAM whole.
    JsonDocument filter(&psramAllocator);
    JsonObject fRec = isSearch ? filter[0].to<JsonObject>()
                               : filter.to<JsonObject>();
    fRec["syncedLyrics"] = true;
    fRec["plainLyrics"] = true;
    fRec["duration"] = true;
    bool chunked = http.header("Transfer-Encoding").indexOf("chunked") >= 0;
    HttpBodyStream body(http.getStreamPtr(), chunked, http.getSize());
    JsonDocument doc(&psramAllocator);
    DeserializationError err =
        deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err == DeserializationError::Ok) {
      JsonObject rec;
      if (isSearch) {
        long want = (long)(track.durationMs / 1000);
        long bestDiff = 1000000;
        for (JsonObject r : doc.as<JsonArray>()) {
          const char* synced = r["syncedLyrics"] | "";
          if (!synced[0]) continue;
          long diff = labs((long)(r["duration"] | 0.0) - want);
          if (diff < bestDiff) { bestDiff = diff; rec = r; }
        }
        Serial.printf("lrclib search: %u results, best duration diff %ld\n",
                      (unsigned)doc.as<JsonArray>().size(), bestDiff);
        if (bestDiff > 30) rec = JsonObject();  // too far off, skip
      } else {
        rec = doc.as<JsonObject>();
      }
      if (!rec.isNull()) {
        const char* synced = rec["syncedLyrics"] | "";
        const char* plain = rec["plainLyrics"] | "";
        Serial.printf("lrclib picked: synced %u chars, plain %u chars\n",
                      (unsigned)strlen(synced), (unsigned)strlen(plain));
        if (synced[0]) parseLrc(synced);
        if (lyrics.empty() && plain[0]) plainLyrics = plain;
        ok = !lyrics.empty() || plainLyrics.length() > 0;
        if (ok) lyricsSource = lyrics.empty() ? "純文字" : "LRCLIB";
      }
    } else {
      Serial.printf("lrclib: JSON %s after %u bytes\n", err.c_str(),
                    (unsigned)body.totalRead());
    }
  }
  Serial.printf("lrclib %s: HTTP %d, %u synced lines, plain %u chars\n",
                isSearch ? "search" : "get", code, (unsigned)lyrics.size(),
                (unsigned)plainLyrics.length());
  http.end();
  return ok;
}

// ------------------------------------------------------------------
// Fallback lyric providers: NetEase, then Kugou. Both are unofficial
// public endpoints, no key; only synced LRC is used. Same pattern as
// lrclibQuery: insecure TLS, 4s timeout, filtered streaming parse.

// One HTTPS JSON request (GET, or POST form when postBody != nullptr).
// Returns the HTTP code; doc is filled only on 200 + clean parse.
static int httpsJson(const char* tag, const String& url,
                     const String* postBody, const char* referer,
                     JsonDocument& filter, JsonDocument& doc) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(3000);
  http.setUserAgent(
      "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
      "(KHTML, like Gecko) Chrome/124.0 Safari/537.36");
  static const char* kHeaders[] = {"Transfer-Encoding", "Content-Length"};
  http.collectHeaders(kHeaders, 2);
  if (!http.begin(client, url)) {
    Serial.printf("%s: begin failed\n", tag);
    return -1;
  }
  if (referer) http.addHeader("Referer", referer);
  int code;
  if (postBody) {
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    code = http.POST(*postBody);
  } else {
    code = http.GET();
  }
  if (code == HTTP_CODE_OK) {
    bool chunked = http.header("Transfer-Encoding").indexOf("chunked") >= 0;
    HttpBodyStream body(http.getStreamPtr(), chunked, http.getSize());
    DeserializationError err =
        deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err != DeserializationError::Ok) {
      Serial.printf("%s: JSON %s after %u bytes\n", tag, err.c_str(),
                    (unsigned)body.totalRead());
      code = -2;
    }
  }
  Serial.printf("%s: HTTP %d\n", tag, code);
  http.end();
  return code;
}

static bool netEaseLyrics(const String& clean, const String& artist) {
  String keyword = clean + " " + artist;
  JsonDocument filter(&psramAllocator);
  JsonObject fSong = filter["result"]["songs"][0].to<JsonObject>();
  fSong["id"] = true;
  fSong["name"] = true;
  fSong["dt"] = true;        // cloudsearch: duration ms
  fSong["duration"] = true;  // legacy search: duration ms
  JsonDocument doc(&psramAllocator);
  String body = "s=" + urlEncode(keyword) + "&type=1&limit=5&offset=0";
  int code = httpsJson("netease search",
                       "https://music.163.com/api/cloudsearch/pc", &body,
                       "https://music.163.com/", filter, doc);
  if (code != HTTP_CODE_OK ||
      doc["result"]["songs"].as<JsonArray>().size() == 0) {
    doc.clear();
    code = httpsJson("netease search (legacy)",
                     "https://music.163.com/api/search/pc?s=" +
                         urlEncode(keyword) + "&type=1&limit=5&offset=0",
                     nullptr, "https://music.163.com/", filter, doc);
    if (code != HTTP_CODE_OK) return false;
  }
  JsonArray songs = doc["result"]["songs"].as<JsonArray>();
  long long bestId = 0;
  long bestDiff = 1000000;
  for (JsonObject song : songs) {
    long long ms = song["dt"] | 0LL;
    if (ms == 0) ms = song["duration"] | 0LL;
    if (ms == 0) continue;
    long diff = labs((long)(ms / 1000) - (long)(track.durationMs / 1000));
    if (diff < bestDiff) {
      bestDiff = diff;
      bestId = song["id"] | 0LL;
    }
  }
  Serial.printf("netease search: %u results, best duration diff %ld\n",
                (unsigned)songs.size(), bestDiff);
  if (!bestId || bestDiff > 30) return false;

  JsonDocument lfilter(&psramAllocator);
  lfilter["lrc"]["lyric"] = true;
  JsonDocument ldoc(&psramAllocator);
  code = httpsJson("netease lyric",
                   "https://music.163.com/api/song/lyric?id=" +
                       String(bestId) + "&lv=1&kv=1&tv=-1",
                   nullptr, "https://music.163.com/", lfilter, ldoc);
  if (code != HTTP_CODE_OK) return false;
  const char* lrc = ldoc["lrc"]["lyric"] | "";
  if (lrc[0]) parseLrc(lrc);
  Serial.printf("netease: %u synced lines\n", (unsigned)lyrics.size());
  if (!lyrics.empty()) lyricsSource = "NetEase";
  return !lyrics.empty();
}

static bool kugouLyrics(const String& clean, const String& artist) {
  String keyword = clean + " " + artist;
  JsonDocument filter(&psramAllocator);
  JsonObject fInfo = filter["data"]["info"][0].to<JsonObject>();
  fInfo["hash"] = true;
  fInfo["duration"] = true;  // seconds
  fInfo["songname"] = true;
  JsonDocument doc(&psramAllocator);
  int code = httpsJson(
      "kugou search",
      "https://mobileservice.kugou.com/api/v3/search/song?format=json"
      "&keyword=" +
          urlEncode(keyword) + "&page=1&pagesize=5&showtype=1",
      nullptr, nullptr, filter, doc);
  if (code != HTTP_CODE_OK) return false;
  JsonArray info = doc["data"]["info"].as<JsonArray>();
  String bestHash;
  long bestDiff = 1000000;
  for (JsonObject song : info) {
    const char* hash = song["hash"] | "";
    long dur = song["duration"] | 0L;
    if (!hash[0] || dur == 0) continue;
    long diff = labs(dur - (long)(track.durationMs / 1000));
    if (diff < bestDiff) {
      bestDiff = diff;
      bestHash = hash;
    }
  }
  Serial.printf("kugou search: %u results, best duration diff %ld\n",
                (unsigned)info.size(), bestDiff);
  if (!bestHash.length() || bestDiff > 30) return false;

  JsonDocument cfilter(&psramAllocator);
  JsonObject fCand = cfilter["candidates"][0].to<JsonObject>();
  fCand["id"] = true;
  fCand["accesskey"] = true;
  fCand["duration"] = true;  // ms
  JsonDocument cdoc(&psramAllocator);
  code = httpsJson("kugou candidates",
                   "https://lyrics.kugou.com/search?ver=1&man=yes"
                   "&client=mobi&keyword=" +
                       urlEncode(keyword) +
                       "&duration=" + String((long)track.durationMs) +
                       "&hash=" + bestHash,
                   nullptr, nullptr, cfilter, cdoc);
  if (code != HTTP_CODE_OK) return false;
  JsonArray cands = cdoc["candidates"].as<JsonArray>();
  String bestId, bestKey;
  bestDiff = 1000000;
  for (JsonObject cand : cands) {
    const char* key = cand["accesskey"] | "";
    if (!key[0]) continue;
    long ms = cand["duration"] | 0L;
    long diff = ms ? labs(ms / 1000 - (long)(track.durationMs / 1000)) : 0;
    if (diff < bestDiff) {
      bestDiff = diff;
      bestKey = key;
      // id arrives as a number on some responses, a string on others.
      bestId = cand["id"].is<const char*>()
                   ? String(cand["id"] | "")
                   : String(cand["id"] | 0LL);
    }
  }
  Serial.printf("kugou candidates: %u results, best duration diff %ld\n",
                (unsigned)cands.size(), bestDiff);
  if (!bestId.length() || !bestKey.length() || bestDiff > 30) return false;

  JsonDocument dfilter(&psramAllocator);
  dfilter["content"] = true;
  JsonDocument ddoc(&psramAllocator);
  code = httpsJson("kugou download",
                   "https://lyrics.kugou.com/download?ver=1&client=pc&id=" +
                       bestId + "&accesskey=" + urlEncode(bestKey) +
                       "&fmt=lrc&charset=utf8",
                   nullptr, nullptr, dfilter, ddoc);
  if (code != HTTP_CODE_OK) return false;
  const char* b64 = ddoc["content"] | "";
  size_t b64Len = strlen(b64);
  if (!b64Len) return false;
  size_t cap = b64Len * 3 / 4 + 1;
  char* buf = (char*)ps_malloc(cap);
  if (!buf) buf = (char*)malloc(cap);
  if (!buf) {
    Serial.println("kugou: out of memory for lyric decode");
    return false;
  }
  size_t outLen = 0;
  int rc = mbedtls_base64_decode((unsigned char*)buf, cap - 1, &outLen,
                                 (const unsigned char*)b64, b64Len);
  if (rc == 0) {
    buf[outLen] = '\0';
    parseLrc(buf);
  } else {
    Serial.printf("kugou: base64 decode failed rc=%d\n", rc);
  }
  free(buf);
  Serial.printf("kugou: %u synced lines\n", (unsigned)lyrics.size());
  if (!lyrics.empty()) lyricsSource = "Kugou";
  return !lyrics.empty();
}


// ------------------------------------------------------------------
// First lyric provider: Paxsenix (Apple Music TTML proxy, no key).
// iTunes Search resolves title/artist to an Apple track id, then
// lyrics.paxsenix.org returns the TTML in a JSON envelope. TTML is
// the only source here with a real backing-vocal track
// (ttm:role="x-bg" spans); transliterations (pinyin) are ignored.
// The ~60KB+ document is parsed as a stream: JSON string escapes
// are decoded on the fly and only per-line begin/text/backing are
// kept, so the whole TTML never lands in RAM. Any failure falls
// through to the LRCLIB -> NetEase -> Kugou chain unchanged.

// Remember a track Paxsenix definitively has nothing for (no iTunes
// match / empty TTML) so the 3x lyric retry does not re-hammer it.
// Network/HTTP errors are not remembered; a retry may succeed.
static String paxsenixMissKey;

// Lowercase ASCII, drop parenthetical suffixes and punctuation
// spacing, for title matching ("孤勇者 (《...》主題曲)" -> "孤勇者").
static String normalizeTitle(const String& in) {
  String out;
  int depth = 0;
  for (size_t i = 0; i < in.length();) {
    uint8_t c = (uint8_t)in[i];
    // Full-width parentheses are 3-byte UTF-8 sequences.
    if (c == 0xEF && i + 2 < in.length() &&
        (uint8_t)in[i + 1] == 0xBC &&
        ((uint8_t)in[i + 2] == 0x88 || (uint8_t)in[i + 2] == 0x89)) {
      depth += ((uint8_t)in[i + 2] == 0x88) ? 1 : -1;
      if (depth < 0) depth = 0;
      i += 3;
      continue;
    }
    if (c == '(' || c == '[') { depth++; i++; continue; }
    if (c == ')' || c == ']') { if (depth > 0) depth--; i++; continue; }
    if (depth == 0) {
      if (c >= 'A' && c <= 'Z') c += 32;
      if (c != ' ' && c != '\t') out += (char)c;
    }
    i++;
  }
  return out;
}

// TTML clock: "22.262", "3:19.899" or "0:03:19.899" -> ms, -1 bad.
static int32_t parseTtmlTime(const String& v) {
  if (!v.length()) return -1;
  int lastColon = v.lastIndexOf(':');
  String last = lastColon < 0 ? v : v.substring(lastColon + 1);
  if (!last.length()) return -1;
  int32_t mins = 0;
  int s0 = 0;
  while (lastColon >= 0) {
    int colon = v.indexOf(':', s0);
    if (colon < 0) return -1;
    mins = mins * 60 + v.substring(s0, colon).toInt();
    if (colon == lastColon) break;
    s0 = colon + 1;
  }
  return mins * 60000 + (int32_t)(last.toFloat() * 1000 + 0.5f);
}

// Byte reader over the JSON envelope that yields the decoded
// "content" string (the TTML) one byte at a time.
class JsonContentReader {
 public:
  explicit JsonContentReader(HttpBodyStream& body) : body_(body) {}

  // Skip the envelope up to the opening quote of "content"'s value.
  bool seekContent() {
    static const char kKey[] = "\"content\"";
    size_t matched = 0;
    int c;
    while ((c = body_.read()) >= 0) {
      if (c == kKey[matched]) {
        if (++matched == sizeof(kKey) - 1) break;
      } else {
        matched = (c == '"') ? 1 : 0;
      }
    }
    if (matched != sizeof(kKey) - 1) return false;
    // Skip whitespace, ':', whitespace, then the opening quote.
    while ((c = body_.read()) >= 0) {
      if (c == '"') return true;
      if (c != ':' && c != ' ' && c != '\t' && c != '\r' && c != '\n')
        return false;
    }
    return false;
  }

  // Next decoded byte of the content string, -1 at its end/EOF.
  int read() {
    if (pendingLen_ > 0) {
      int c = pending_[pendingPos_++];
      if (pendingPos_ >= pendingLen_) { pendingLen_ = 0; pendingPos_ = 0; }
      return c;
    }
    int c = body_.read();
    if (c < 0 || c == '"') return -1;  // closing quote ends content
    if (c != '\\') return c;
    int e = body_.read();
    switch (e) {
      case '"': return '"';
      case '\\': return '\\';
      case '/': return '/';
      case 'n': return '\n';
      case 'r': return '\r';
      case 't': return '\t';
      case 'b': return '\b';
      case 'f': return '\f';
      case 'u': {
        uint32_t cp = readHex4();
        if (cp >= 0xD800 && cp <= 0xDBFF) {
          // Possible surrogate pair: \uDC00-\uDFFF follows.
          int c1 = body_.read();
          int c2 = body_.read();
          if (c1 == '\\' && c2 == 'u') {
            uint32_t lo = readHex4();
            if (lo >= 0xDC00 && lo <= 0xDFFF)
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
        }
        encodeUtf8(cp);
        return read();
      }
      default: return e;
    }
  }

 private:
  uint32_t readHex4() {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
      int c = body_.read();
      v <<= 4;
      if (c >= '0' && c <= '9') v += c - '0';
      else if (c >= 'a' && c <= 'f') v += c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v += c - 'A' + 10;
    }
    return v;
  }

  void encodeUtf8(uint32_t cp) {
    pendingPos_ = 0;
    if (cp < 0x80) {
      pending_[0] = (uint8_t)cp;
      pendingLen_ = 1;
    } else if (cp < 0x800) {
      pending_[0] = 0xC0 | (cp >> 6);
      pending_[1] = 0x80 | (cp & 0x3F);
      pendingLen_ = 2;
    } else if (cp < 0x10000) {
      pending_[0] = 0xE0 | (cp >> 12);
      pending_[1] = 0x80 | ((cp >> 6) & 0x3F);
      pending_[2] = 0x80 | (cp & 0x3F);
      pendingLen_ = 3;
    } else {
      pending_[0] = 0xF0 | (cp >> 18);
      pending_[1] = 0x80 | ((cp >> 12) & 0x3F);
      pending_[2] = 0x80 | ((cp >> 6) & 0x3F);
      pending_[3] = 0x80 | (cp & 0x3F);
      pendingLen_ = 4;
    }
  }

  HttpBodyStream& body_;
  uint8_t pending_[4];
  int pendingLen_ = 0;
  int pendingPos_ = 0;
};

static String collapseSpaces(const String& in) {
  String out;
  bool lastSpace = true;  // also trims the front
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!lastSpace) out += ' ';
      lastSpace = true;
    } else {
      out += c;
      lastSpace = false;
    }
  }
  out.trim();
  return out;
}

static String stripOuterParens(String s) {
  s = collapseSpaces(s);
  if ((s.startsWith("(") && s.endsWith(")")) ||
      (s.startsWith("（") && s.endsWith("）"))) {
    s = s.substring(s.startsWith("(") ? 1 : 3,
                    s.length() - (s.endsWith(")") ? 1 : 3));
    s.trim();
  }
  return s;
}

// Stream-parse TTML from the Paxsenix envelope into `out`.
// Only <body> content is read, so head metadata, translations and
// transliterations (pinyin) never reach the lyric lines.
static bool parseTtmlStream(HttpBodyStream& body,
                            std::vector<LyricLine>& out) {
  JsonContentReader reader(body);
  if (!reader.seekContent()) {
    Serial.println("paxsenix: no content field in envelope");
    return false;
  }
  bool inBody = false;
  bool sawBodyEnd = false;
  bool inP = false;
  int32_t pBegin = -1;
  String mainText, bgText;
  // Span stack: true = this span is (inside) an x-bg backing span.
  bool spanBg[16];
  int spanDepth = 0;
  String tag;
  bool inTag = false;
  int c;
  while ((c = reader.read()) >= 0) {
    if (inTag) {
      if (c == '>') {
        inTag = false;
        String t = tag;
        tag = "";
        bool closing = t.startsWith("/");
        if (closing) t = t.substring(1);
        // Tag name is up to the first space.
        int sp = t.indexOf(' ');
        String name = sp < 0 ? t : t.substring(0, sp);
        if (name == "body") {
          if (closing) { sawBodyEnd = true; break; }
          inBody = true;
        } else if (!inBody) {
          continue;
        } else if (name == "p" && !closing) {
          inP = true;
          pBegin = -1;
          mainText = "";
          bgText = "";
          spanDepth = 0;
          int at = t.indexOf("begin=\"");
          if (at >= 0) {
            int from = at + 7;
            int to = t.indexOf('"', from);
            if (to > from) pBegin = parseTtmlTime(t.substring(from, to));
          }
        } else if (name == "p" && closing) {
          if (inP && pBegin >= 0) {
            String text = collapseSpaces(mainText);
            if (text.length() && out.size() < 300) {
              out.push_back({pBegin, text, stripOuterParens(bgText)});
            }
          }
          inP = false;
        } else if (name == "span" && inP) {
          if (closing) {
            if (spanDepth > 0) spanDepth--;
          } else if (!t.endsWith("/")) {
            bool isBg = t.indexOf("x-bg") >= 0;
            bool parentBg = spanDepth > 0 && spanBg[spanDepth - 1];
            if (spanDepth < 16) spanBg[spanDepth++] = isBg || parentBg;
          }
        }
        // br and everything else: ignored (br inside a line is a
        // visual break; a space keeps words apart).
        if (inP && name == "br") {
          if (spanDepth > 0 && spanBg[spanDepth - 1]) bgText += ' ';
          else mainText += ' ';
        }
      } else if (tag.length() < 512) {
        tag += (char)c;
      }
      continue;
    }
    if (c == '<') {
      inTag = true;
      tag = "";
      continue;
    }
    if (!inBody || !inP) continue;
    String& dst = (spanDepth > 0 && spanBg[spanDepth - 1]) ? bgText
                                                           : mainText;
    if (dst.length() > 400) continue;
    if (c == '&') {
      // Minimal entity decoding for lyric text.
      String ent;
      int e;
      while ((e = reader.read()) >= 0 && e != ';' && ent.length() < 10)
        ent += (char)e;
      if (ent == "amp") dst += '&';
      else if (ent == "lt") dst += '<';
      else if (ent == "gt") dst += '>';
      else if (ent == "quot") dst += '"';
      else if (ent == "apos") dst += '\'';
      else if (ent.startsWith("#")) {
        long cp = ent.substring(1).toInt();
        if (cp > 0 && cp < 128) dst += (char)cp;
      }
      continue;
    }
    dst += (char)c;
  }
  std::sort(out.begin(), out.end(),
            [](const LyricLine& a, const LyricLine& b) {
              return a.timeMs < b.timeMs;
            });
  Serial.printf("paxsenix ttml: %u lines, body %s, %u bytes read\n",
                (unsigned)out.size(), sawBodyEnd ? "complete" : "partial",
                (unsigned)body.totalRead());
  // Accept a complete document with any lines, or a long partial
  // one; a handful of lines from a truncated stream is a miss.
  return out.size() >= 3 || (sawBodyEnd && !out.empty());
}

static bool paxsenixLyrics(const String& clean, const String& artist) {
  String key = trackKeyOf(track);
  if (key == paxsenixMissKey) {
    Serial.println("paxsenix: known miss for this track, skipping");
    return false;
  }
  // 1) iTunes Search: resolve to an Apple track id.
  JsonDocument filter(&psramAllocator);
  JsonObject fRes = filter["results"][0].to<JsonObject>();
  fRes["trackId"] = true;
  fRes["trackName"] = true;
  fRes["artistName"] = true;
  fRes["trackTimeMillis"] = true;
  JsonDocument doc(&psramAllocator);
  int code = httpsJson(
      "paxsenix itunes",
      "https://itunes.apple.com/search?term=" +
          urlEncode(clean + " " + artist) +
          "&entity=song&limit=5&country=TW",
      nullptr, nullptr, filter, doc);
  if (code != HTTP_CODE_OK) return false;  // network: retry may work
  String wantTitle = normalizeTitle(clean);
  String wantArtist = normalizeTitle(artist);
  long wantDur = (long)(track.durationMs / 1000);
  long long bestId = 0;
  long bestDiff = 1000000;
  for (JsonObject r : doc["results"].as<JsonArray>()) {
    String name = normalizeTitle(String(r["trackName"] | ""));
    if (!name.length() || !wantTitle.length()) continue;
    // Title must match after stripping parenthetical suffixes
    // (either direction contains, for feat./version decorations).
    if (name != wantTitle && name.indexOf(wantTitle) < 0 &&
        wantTitle.indexOf(name) < 0)
      continue;
    long dur = (long)((r["trackTimeMillis"] | 0LL) / 1000);
    long diff = (wantDur > 0 && dur > 0) ? labs(dur - wantDur) : 0;
    if (diff > 30) continue;
    // Prefer an artist match when durations tie-ish.
    String who = normalizeTitle(String(r["artistName"] | ""));
    long score = diff;
    if (wantArtist.length() && who.indexOf(wantArtist) < 0 &&
        wantArtist.indexOf(who) < 0)
      score += 15;
    if (score < bestDiff) {
      bestDiff = score;
      bestId = r["trackId"] | 0LL;
    }
  }
  Serial.printf("paxsenix itunes: best id %lld score %ld\n", bestId,
                bestDiff);
  if (!bestId) {
    paxsenixMissKey = key;  // definitive miss: do not re-ask
    return false;
  }
  // 2) Paxsenix TTML for that id, stream-parsed.
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(4000);
  http.setUserAgent("Aiixi-clip/1.0 (M5StickC Plus2 DIY display)");
  static const char* kHeaders[] = {"Transfer-Encoding", "Content-Length"};
  http.collectHeaders(kHeaders, 2);
  String url = "https://lyrics.paxsenix.org/apple-music/lyrics?id=" +
               String(bestId) + "&ttml=true";
  if (!http.begin(client, url)) {
    Serial.println("paxsenix: begin failed");
    return false;
  }
  code = http.GET();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    bool chunked = http.header("Transfer-Encoding").indexOf("chunked") >= 0;
    HttpBodyStream body(http.getStreamPtr(), chunked, http.getSize());
    std::vector<LyricLine> parsed;
    if (parseTtmlStream(body, parsed)) {
      lyrics = parsed;
      lyricsSource = "Paxsenix";
      ok = true;
    } else {
      paxsenixMissKey = key;  // no usable TTML for this track
    }
  }
  Serial.printf("paxsenix: HTTP %d, %u synced lines\n", code,
                (unsigned)lyrics.size());
  http.end();
  return ok;
}

// Total wall-clock budget for one fetchLyrics() chain. The chain
// is blocking (Paxsenix iTunes+TTML, up to 4 LRCLIB queries,
// NetEase, Kugou - each with its own TLS handshake), so without a
// cap a slow/missing track freezes the music screen and SSE
// draining for 10s+, which reads as lyrics lagging ~10s. Providers
// are skipped once the budget is spent; the retry timer can try
// again later.
static uint32_t lyricsFetchDeadline = 0;
static bool lyricsBudgetLeft() {
  return (int32_t)(lyricsFetchDeadline - millis()) > 0;
}

static void fetchLyrics() {
  uint32_t fetchStart = millis();
  lyricsFetchDeadline = fetchStart + 9000;
  lyrics.clear();
  plainLyrics = "";
  lyricsSource = "無歌詞";
  currentLyricIdx = -2;
  interludeForNextIdx = -999;
  interludeLastPos = -1;
  lyricsKey = trackKeyOf(track);
  lyricsAttempts++;
  lyricsRetryAt = millis() + 15000;
  if (!track.valid) return;

  long dur = (long)(track.durationMs / 1000);
  Serial.printf("lyrics query: title=%s artist=%s album=%s dur=%ld\n",
                track.title.c_str(), track.artist.c_str(),
                track.album.c_str(), dur);
  // Cleaned title (strip " - ..." suffixes streaming apps append,
  // e.g. romanized titles) and first artist only.
  String clean = track.title;
  int dash = clean.indexOf(" - ");
  if (dash > 0) clean = clean.substring(0, dash);
  String artist = track.artist;
  for (const char* sep : {",", "/", "&"}) {
    int at = artist.indexOf(sep);
    if (at > 0) artist = artist.substring(0, at);
  }
  artist.trim();
  // Paxsenix (Apple Music TTML) first: only source with a real
  // backing-vocal track. Any miss falls through to the chain below.
  if (paxsenixLyrics(clean, artist)) goto done;
  // LRCLIB exact signature.
  if (lyricsBudgetLeft() && lrclibQuery("https://lrclib.net/api/get?track_name=" +
                      urlEncode(track.title) +
                      "&artist_name=" + urlEncode(track.artist) +
                      "&album_name=" + urlEncode(track.album) +
                      "&duration=" + String(dur),
                  false)) {
    return;
  }
  // Without album: album name mismatches are the usual 404 cause.
  if (lyricsBudgetLeft() && lrclibQuery("https://lrclib.net/api/get?track_name=" +
                      urlEncode(clean) +
                      "&artist_name=" + urlEncode(artist) +
                      "&duration=" + String(dur),
                  false)) {
    return;
  }
  if (lyricsBudgetLeft() && lrclibQuery("https://lrclib.net/api/search?track_name=" +
                      urlEncode(clean) +
                      "&artist_name=" + urlEncode(artist),
                  true)) {
    return;
  }
  if (lyricsBudgetLeft() && lrclibQuery("https://lrclib.net/api/search?q=" + urlEncode(clean),
                  true)) {
    return;
  }
  // LRCLIB missed: fall back to NetEase, then Kugou (synced only).
  if (lyricsBudgetLeft() && netEaseLyrics(clean, artist)) goto done;
  if (lyricsBudgetLeft()) kugouLyrics(clean, artist);
done:
  lastLyricsFetchMs = millis() - fetchStart;
  Serial.printf("lyrics fetch: %u ms, source %s\n",
                (unsigned)lastLyricsFetchMs, lyricsSource.c_str());
}

static void failSnapshot(const String& why) {
  track.reachable = false;
  track.lastError = why;
  pollFailStreak++;
  Serial.printf("media_control poll failed (%d): %s\n", pollFailStreak,
                why.c_str());
}

static void snapshotFilter(JsonDocument& filter) {
  filter["timestampMs"] = true;
  JsonObject fSession = filter["sessions"][0].to<JsonObject>();
  fSession["title"] = true;
  fSession["artist"] = true;
  fSession["album"] = true;
  fSession["durationMs"] = true;
  fSession["positionMs"] = true;
  fSession["isPlaying"] = true;
}

// Apply one media_control snapshot (same JSON shape from /api/state
// poll and /api/events SSE) to the track state. requestStart is when
// the snapshot was requested/sent, for clock-offset estimation.
static void applySnapshot(JsonDocument& doc, uint32_t requestStart,
                          bool viaSse) {
  lastSnapshotViaSse = viaSse;
  track.reachable = true;
  pollFailStreak = 0;
  JsonArray sessions = doc["sessions"].as<JsonArray>();
  JsonObject chosen;
  for (JsonObject sess : sessions) {
    const char* t = sess["title"] | "";
    if (!t[0]) continue;  // skip placeholder sessions with no title
    if (sess["isPlaying"] | false) { chosen = sess; break; }
    if (chosen.isNull()) chosen = sess;
  }
  if (chosen.isNull()) {
    track.valid = false;
    idleStreak++;
    return;
  }
  idleStreak = 0;
  track.valid = true;
  track.title = chosen["title"] | "";
  track.artist = chosen["artist"] | "";
  track.album = chosen["album"] | "";
  track.durationMs = chosen["durationMs"] | 0LL;
  track.positionMs = chosen["positionMs"] | 0LL;
  track.isPlaying = chosen["isPlaying"] | false;
  track.polledAt = millis();
  track.timestampMs = doc["timestampMs"] | 0LL;
  if (track.timestampMs > 0 && !viaSse) {
    // Poll: the snapshot was taken somewhere between request start
    // and receipt; the midpoint estimates the clock offset with
    // uncertainty = RTT/2. Keep only the best (lowest-RTT) sample:
    // recomputing the offset from every snapshot would absorb the
    // snapshot's own age into the offset, making the position
    // start counting from receipt time and lagging lyrics by the
    // server's check interval. A stale sample (>10 min) is
    // refreshed regardless, to track clock drift.
    uint32_t rtt = track.polledAt - requestStart;
    // A sample with a multi-second RTT has seconds of midpoint
    // uncertainty and would bake that error into every lyric line;
    // only trust it when nothing better exists yet.
    if ((rtt <= 2000 || !serverOffsetValid) &&
        (!serverOffsetValid || serverOffsetFromEpoch ||
        rtt <= serverOffsetRttMs ||
        millis() - serverOffsetAt > 600000)) {
      int64_t midpoint = (int64_t)requestStart + rtt / 2;
      serverOffsetMs = track.timestampMs - midpoint;
      serverOffsetValid = true;
      serverOffsetFromEpoch = false;
      serverOffsetRttMs = rtt;
      serverOffsetAt = millis();
      Serial.printf("clock offset: %lld ms (poll rtt %u ms)\n",
                    (long long)serverOffsetMs, (unsigned)rtt);
    }
  } else if (track.timestampMs > 0 && !serverOffsetValid &&
             clockValid()) {
    // SSE push with no poll sample yet: the push delay is unknown,
    // so receipt time must NOT be used to derive the offset (that
    // cancels the snapshot age and lyrics lag). Both clocks are
    // NTP-synced, so the device epoch clock is a sane stopgap
    // until a calibration poll refines it (see musicLoop).
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    int64_t epochMs = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    serverOffsetMs = epochMs - (int64_t)millis();
    serverOffsetValid = true;
    serverOffsetFromEpoch = true;
    serverOffsetAt = millis();
    Serial.printf("clock offset: %lld ms (epoch estimate)\n",
                  (long long)serverOffsetMs);
  }
  // SSE with a valid offset: keep it. interpolatedPosition() then
  // adds the snapshot's true age (now - timestampMs), so lyrics
  // track the phone instead of restarting at receipt time.
  if (track.timestampMs > 0 && serverOffsetValid) {
    int64_t age = (int64_t)millis() + serverOffsetMs - track.timestampMs;
    if (serverOffsetFromEpoch && (age > 30000 || age < -30000)) {
      // Device epoch clock disagrees wildly with the phone (RTC
      // drift / NTP not yet synced): trusting it would shift
      // lyrics by that whole error. Drop it; receipt-time
      // interpolation plus a calibration poll is safer.
      Serial.printf("clock offset: epoch estimate rejected, age %lld ms\n",
                    (long long)age);
      serverOffsetValid = false;
      serverOffsetFromEpoch = false;
      lastSnapshotAgeMs = -1;
    } else {
      lastSnapshotAgeMs = age;
      if (viaSse) {
        Serial.printf("sse: snapshot age %lld ms%s\n", (long long)age,
                      serverOffsetFromEpoch ? " (epoch offset)" : "");
      }
    }
  }
}

// Poll media_control /api/state and update the track state. Fallback
// transport while SSE is unavailable. The body is streamed through
// HttpBodyStream: a filter keeps the huge base64 artwork field out
// of the JSON document, and nothing holds the whole body at once.
static void pollMusic() {
  lastPollAt = millis();
  uint32_t pollStart = millis();
  if (WiFi.status() != WL_CONNECTED) {
    failSnapshot("WiFi 未連線");
    return;
  }
  HTTPClient http;
  http.setTimeout(4000);
  http.setReuse(false);
  static const char* kHeaders[] = {"Transfer-Encoding", "Content-Length"};
  http.collectHeaders(kHeaders, 2);
  // artwork=0 asks media_control to omit the base64 cover (the bulk
  // of the response; this firmware no longer displays it). Older
  // media_control builds ignore the query and return the full body,
  // which the streaming filter below still handles.
  if (!http.begin(effectiveMediaUrl() + "/api/state?artwork=0")) {
    failSnapshot("URL 無效");
    return;
  }
  http.addHeader("Connection", "close");
  if (cfg.mediaKey.length()) {
    http.addHeader("Authorization", "Bearer " + cfg.mediaKey);
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    http.end();
    failSnapshot(code > 0 ? "HTTP " + String(code)
                          : "連線失敗 (" + String(code) + ")");
    return;
  }
  JsonDocument filter(&psramAllocator);
  snapshotFilter(filter);
  bool chunked = http.header("Transfer-Encoding").indexOf("chunked") >= 0;
  HttpBodyStream body(http.getStreamPtr(), chunked, http.getSize());
  JsonDocument doc(&psramAllocator);
  DeserializationError err =
      deserializeJson(doc, body, DeserializationOption::Filter(filter));
  size_t bodyBytes = body.totalRead();
  bool truncated = body.truncated();
  http.end();
  if (err != DeserializationError::Ok) {
    failSnapshot(String("JSON 解析失敗: ") + err.c_str() + "（" +
                 String(bodyBytes) + " bytes" +
                 (truncated ? ", truncated" : "") +
                 (chunked ? ", chunked" : "") + "）");
    return;
  }
  applySnapshot(doc, pollStart, false);
  Serial.printf("poll ok: %u ms, %u bytes\n",
                (unsigned)(millis() - pollStart), (unsigned)bodyBytes);
}

static int64_t interpolatedPosition() {
  int64_t pos = track.positionMs;
  if (track.isPlaying) {
    if (serverOffsetValid && track.timestampMs > 0) {
      // Snapshot age at receipt plus elapsed since; grows for the
      // whole song under change-only SSE, which is correct. A
      // negative age means offset error - clamp it away.
      int64_t age = (int64_t)millis() + serverOffsetMs -
                    track.timestampMs;
      if (age > 0) pos += age;
    } else {
      pos += (int64_t)(millis() - track.polledAt);
    }
  }
  if (track.durationMs > 0 && pos > track.durationMs) pos = track.durationMs;
  if (pos < 0) pos = 0;
  return pos;
}

static const int TEXT_X = 8;
static const int TEXT_W = SCREEN_W - TEXT_X - 4;

// Song title marquee: single line, scrolls left when wider than the
// text column (pause at start, smooth scroll, pause at end, loop).
static String titleText;
static int titleWidth = 0;
static uint32_t titleScrollStart = 0;
static uint32_t lastTitleDrawAt = 0;
static int lastTitleOffset = -1;
static const int TITLE_Y = 4;
static const int TITLE_H = 19;

static void drawTitleBand(int offset) {
  auto& d = M5.Display;
  d.fillRect(TEXT_X, TITLE_Y, TEXT_W, TITLE_H, TFT_BLACK);
  d.setClipRect(TEXT_X, TITLE_Y, TEXT_W, TITLE_H);
  d.setFont(pickFont(titleText, 16));
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setTextDatum(top_left);
  d.drawString(titleText, TEXT_X - offset, TITLE_Y);
  d.clearClipRect();
  lastTitleOffset = offset;
  lastTitleDrawAt = millis();
}

static void titleMarqueeTick() {
  if (titleWidth <= TEXT_W) return;  // fits: static, already drawn
  if (millis() - lastTitleDrawAt < 40) return;
  const int maxOff = titleWidth - TEXT_W;
  const uint32_t kPauseMs = 800;
  const uint32_t kSpeedPxPerSec = 35;
  uint32_t scrollMs = (uint32_t)maxOff * 1000 / kSpeedPxPerSec;
  uint32_t cycle = kPauseMs + scrollMs + kPauseMs;
  uint32_t t = (millis() - titleScrollStart) % cycle;
  int offset;
  if (t < kPauseMs) {
    offset = 0;
  } else if (t < kPauseMs + scrollMs) {
    offset = (int)((t - kPauseMs) * kSpeedPxPerSec / 1000);
    if (offset > maxOff) offset = maxOff;
  } else {
    offset = maxOff;
  }
  if (offset != lastTitleOffset) drawTitleBand(offset);
}

static void drawFullscreenLyrics();
static void drawFullscreenTitle();

static void drawMusicStatic() {
  if (musicDisplayMode == 1) { drawFullscreenLyrics(); return; }
  if (musicDisplayMode == 2) { drawFullscreenTitle(); return; }
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  titleText = track.title.length() ? track.title : String("(無標題)");
  d.setFont(pickFont(titleText, 16));
  titleWidth = d.textWidth(titleText);
  titleScrollStart = millis();
  drawTitleBand(0);
  drawWrapped(track.artist, TEXT_X, 42, TEXT_W, 14, 0xBDF7, 1);
  d.drawFastHLine(TEXT_X, 62, TEXT_W, 0x4208);
  drawBattery();
  currentLyricIdx = -2;  // force lyric redraw
}

// Seconds until the next lyric line when in a long interlude gap
// (>5s, including before the first line), else -1. The current line
// gets a 4s grace period so a long held line is not replaced at once.
// Once a countdown starts for a gap it persists until the next
// line, instead of vanishing when the remainder drops under 5s.
static int interludeCountdown(int64_t pos, int idx) {
  if (lyrics.empty() || idx + 1 >= (int)lyrics.size()) {
    interludeForNextIdx = -999;
    return -1;
  }
  // A backward seek invalidates a latched countdown.
  if (interludeLastPos >= 0 && pos < interludeLastPos - 1000)
    interludeForNextIdx = -999;
  interludeLastPos = pos;
  int64_t gap = (int64_t)lyrics[idx + 1].timeMs - pos;
  if (gap <= 0) {
    interludeForNextIdx = -999;
    return -1;
  }
  if (interludeForNextIdx == idx + 1)
    return (int)((gap + 999) / 1000);  // latched: count down to 1
  if (gap <= 5000) return -1;
  if (idx >= 0 && pos - lyrics[idx].timeMs < 4000) return -1;
  interludeForNextIdx = idx + 1;
  return (int)((gap + 999) / 1000);
}

static void drawLyrics() {
  if (musicDisplayMode == 1) { drawFullscreenLyrics(); return; }
  if (musicDisplayMode == 2) {
    // Title screen: keep lyric tracking in sync so musicLoop does
    // not redraw every pass, but draw nothing.
    int64_t pos = interpolatedPosition();
    int idx = -1;
    for (int i = 0; i < (int)lyrics.size(); i++) {
      if (lyrics[i].timeMs <= pos) idx = i;
      else break;
    }
    currentLyricIdx = idx;
    lastCountdownSec = -1;
    return;
  }
  auto& d = M5.Display;
  d.fillRect(TEXT_X, 66, TEXT_W, 54, TFT_BLACK);
  int64_t pos = interpolatedPosition();
  if (!lyrics.empty()) {
    int idx = -1;
    for (int i = 0; i < (int)lyrics.size(); i++) {
      if (lyrics[i].timeMs <= pos) idx = i;
      else break;
    }
    currentLyricIdx = idx;
    String next = (idx + 1 < (int)lyrics.size()) ? lyrics[idx + 1].text : String("");
    int countdown = interludeCountdown(pos, idx);
    lastCountdownSec = countdown;
    String backing =
        (countdown < 0 && idx >= 0) ? lyrics[idx].backing : String("");
    if (countdown >= 0) {
      drawWrapped(String("間奏 ") + String(countdown) + " 秒", TEXT_X, 66, TEXT_W,
                  16, 0xFEA0, 2);
    } else {
      String cur = idx >= 0 ? lyrics[idx].text : String("...");
      drawWrapped(cur, TEXT_X, 66, TEXT_W, 16, 0xFEA0, 2);
      if (backing.length()) {
        // Backing vocals: small dim line under the main lyric,
        // centered. A one-line main lyric leaves room for the
        // next-line preview too; a two-line main lyric gives the
        // preview slot to the backing line.
        int curLines = countWrappedLines(cur, TEXT_W, 16, 2);
        int by = curLines >= 2 ? 106 : 88;
        drawWrapped(backing, TEXT_X, by, TEXT_W, 12, 0xBDF7, 1, true);
        if (curLines >= 2) next = "";
      }
    }
    if (next.length()) drawWrapped(next, TEXT_X, 106, TEXT_W, 12, 0x8410, 1);
  } else if (plainLyrics.length()) {
    currentLyricIdx = -1;
    lastCountdownSec = -1;
    drawWrapped(plainLyrics, TEXT_X, 66, TEXT_W, 12, 0xBDF7, 4);
  } else {
    currentLyricIdx = -1;
    lastCountdownSec = -1;
    drawWrapped("沒有歌詞", TEXT_X, 66, TEXT_W, 14, 0x8410, 1);
  }
}

// Fullscreen lyrics: current line large and centered, next line dim
// below, interlude countdown large. Battery corner kept.
static void drawFullscreenLyrics() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  const int x = 8, w = SCREEN_W - 16;
  int64_t pos = interpolatedPosition();
  if (!lyrics.empty()) {
    int idx = -1;
    for (int i = 0; i < (int)lyrics.size(); i++) {
      if (lyrics[i].timeMs <= pos) idx = i;
      else break;
    }
    currentLyricIdx = idx;
    String next = (idx + 1 < (int)lyrics.size()) ? lyrics[idx + 1].text : String("");
    int countdown = interludeCountdown(pos, idx);
    lastCountdownSec = countdown;
    String cur = countdown >= 0
                     ? String("間奏 ") + String(countdown) + " 秒"
                     : (idx >= 0 ? lyrics[idx].text : String("..."));
    int lines = countWrappedLines(cur, w, 16, 4);
    String backing =
        (countdown < 0 && idx >= 0) ? lyrics[idx].backing : String("");
    int blockH = lines * 19 + (backing.length() ? 17 : 0);
    int y = (108 - blockH) / 2;
    if (y < 6) y = 6;
    drawWrapped(cur, x, y, w, 16, 0xFEA0, 4, true);
    if (backing.length())
      drawWrapped(backing, x, y + lines * 19 + 2, w, 12, 0xBDF7, 1, true);
    if (next.length()) drawWrapped(next, x, 112, w, 12, 0x8410, 1, true);
  } else if (plainLyrics.length()) {
    currentLyricIdx = -1;
    lastCountdownSec = -1;
    drawWrapped(plainLyrics, x, 14, w, 14, 0xBDF7, 6, true);
  } else {
    currentLyricIdx = -1;
    lastCountdownSec = -1;
    drawWrapped("沒有歌詞", x, 56, w, 16, 0x8410, 1, true);
  }
  drawBattery();
}

// Fullscreen title: title large wrapped centered, artist dim below.
static void drawFullscreenTitle() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  const int x = 8, w = SCREEN_W - 16;
  String title = track.title.length() ? track.title : String("(無標題)");
  int lines = countWrappedLines(title, w, 16, 4);
  int blockH = lines * 19 + (track.artist.length() ? 24 : 0);
  int y = (SCREEN_H - blockH) / 2;
  if (y < 6) y = 6;
  drawWrapped(title, x, y, w, 16, TFT_WHITE, 4, true);
  if (track.artist.length())
    drawWrapped(track.artist, x, y + lines * 19 + 6, w, 14, 0xBDF7, 1, true);
  drawBattery();
  currentLyricIdx = -2;  // resync lyric tracking on next drawLyrics
}

static void drawProgress() {
  if (musicDisplayMode != 0) return;  // fullscreen: no progress bar
  auto& d = M5.Display;
  int y = SCREEN_H - 9;
  d.fillRect(4, y, SCREEN_W - 8, 4, 0x2104);
  if (track.durationMs > 0) {
    int w = (int)((SCREEN_W - 8) * interpolatedPosition() / track.durationMs);
    d.fillRect(4, y, w, 4, track.isPlaying ? 0xFEA0 : 0x8410);
  }
}

// ------------------------------------------------------------ menus
// Music/BLE overlays share geometry: two header lines (title/clock,
// then lyrics source / connection / battery) over a scrollable item
// window. BtnB cycles (wrapping), BtnA confirms, 5s idle auto-close.
static bool sseUp();  // defined in the SSE section below

static const int MENU_BOX_W = 216;
static const int MENU_BOX_H = 130;
static const int MENU_VISIBLE = 7;
static const int MENU_ROW_H = 13;
static const int MENU_ITEMS_Y = 31;  // offset inside the box

static int menuBoxX() { return (SCREEN_W - MENU_BOX_W) / 2; }
static int menuBoxY() { return (SCREEN_H - MENU_BOX_H) / 2; }

// Connection method for the status line (music wording; the BLE
// menu passes its own label).
static String connectionLabel() {
  if (cfg.wifiOff) return "WiFi 已關閉";
  if (apMode) return "設定 AP";
  if (WiFi.status() != WL_CONNECTED) return "WiFi 未連線";
  String ssid = WiFi.SSID();
  return String(sseUp() ? "SSE" : "Poll 備援") +
         (ssid.length() ? " · " + ssid : "");
}

// Second header line: 歌詞來源 · 連線方式 (left) and battery
// (right, fixed). When the left text is wider than its region it
// marquees (pause-scroll-loop, same timing as the title marquee);
// the header redraws it once a second and menuStatusMarqueeTick()
// steps it between header ticks. Battery is never scrolled over.
static String menuStatusText;
static int menuStatusTextW = 0;
static int menuStatusRegionW = 0;
static int menuStatusOffset = -1;
static uint32_t menuStatusScrollStart = 0;
static uint32_t menuStatusDrawAt = 0;

static int menuStatusMarqueeOffset() {
  if (menuStatusTextW <= menuStatusRegionW) return 0;
  const int maxOff = menuStatusTextW - menuStatusRegionW;
  const uint32_t kPauseMs = 800;
  const uint32_t kSpeedPxPerSec = 35;
  uint32_t scrollMs = (uint32_t)maxOff * 1000 / kSpeedPxPerSec;
  uint32_t cycle = kPauseMs + scrollMs + kPauseMs;
  uint32_t t = (millis() - menuStatusScrollStart) % cycle;
  if (t < kPauseMs) return 0;
  if (t >= kPauseMs + scrollMs) return maxOff;
  int offset = (int)((t - kPauseMs) * kSpeedPxPerSec / 1000);
  return offset > maxOff ? maxOff : offset;
}

// Redraw only the scrolling left region (battery stays untouched).
static void drawMenuStatusBand(int offset) {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  const int regionX = boxX + 6;
  d.fillRect(boxX + 2, boxY + 15, menuStatusRegionW + 4, 13, 0x2104);
  d.setClipRect(regionX, boxY + 15, menuStatusRegionW, 13);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_left);
  d.drawString(menuStatusText, regionX - offset, boxY + 15);
  d.clearClipRect();
  menuStatusOffset = offset;
  menuStatusDrawAt = millis();
}

static void drawMenuStatusLine(const String& conn) {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  d.fillRect(boxX + 2, boxY + 15, MENU_BOX_W - 4, 13, 0x2104);
  d.setFont(&lgfx::fonts::efontTW_12);
  int level = M5.Power.getBatteryLevel();
  String batt = "電量 " + (level >= 0 ? String(level) + "%" : String("--%"));
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_right);
  d.drawString(batt, boxX + MENU_BOX_W - 6, boxY + 15);
  d.setTextDatum(top_left);
  String left = "歌詞：" + lyricsSource + " · " + conn;
  // Diagnostics readable without serial: snapshot age at receipt
  // (transport/server delay) + last lyrics-fetch blocking time.
  if (lastSnapshotAgeMs >= 0) {
    char buf[24];
    snprintf(buf, sizeof(buf), " · 延遲 %.1fs",
             (double)lastSnapshotAgeMs / 1000.0);
    left += buf;
  }
  if (lastLyricsFetchMs > 0) {
    char buf[24];
    snprintf(buf, sizeof(buf), " · 抓詞 %.1fs",
             (double)lastLyricsFetchMs / 1000.0);
    left += buf;
  }
  left += serverOffsetValid
              ? (serverOffsetFromEpoch ? " · 時鐘校準" : " · Poll校準")
              : " · 未校準";
  int regionW = MENU_BOX_W - 12 - d.textWidth(batt) - 6;
  if (left != menuStatusText || regionW != menuStatusRegionW) {
    menuStatusText = left;
    menuStatusTextW = d.textWidth(left);
    menuStatusRegionW = regionW;
    menuStatusScrollStart = millis();  // restart pause-scroll-loop
    menuStatusOffset = -1;
  }
  drawMenuStatusBand(menuStatusMarqueeOffset());
}

// Step the status marquee between the once-a-second header ticks.
static void menuStatusMarqueeTick() {
  if (menuStatusTextW <= menuStatusRegionW) return;  // fits: static
  if (millis() - menuStatusDrawAt < 40) return;
  int offset = menuStatusMarqueeOffset();
  if (offset != menuStatusOffset) drawMenuStatusBand(offset);
}

// Scrollable item window: keeps the selection visible, wraps via
// the caller's modulo, triangle indicators when more items exist
// above/below. scroll is updated in place.
static void drawMenuItems(const String* labels, int count, int sel,
                          int& scroll) {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  if (sel < scroll) scroll = sel;
  if (sel >= scroll + MENU_VISIBLE) scroll = sel - MENU_VISIBLE + 1;
  if (scroll > count - MENU_VISIBLE) scroll = max(0, count - MENU_VISIBLE);
  d.fillRect(boxX + 2, boxY + MENU_ITEMS_Y - 2, MENU_BOX_W - 4,
             MENU_VISIBLE * MENU_ROW_H + 4, 0x2104);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextDatum(top_center);
  for (int row = 0; row < MENU_VISIBLE && scroll + row < count; row++) {
    int i = scroll + row;
    int y = boxY + MENU_ITEMS_Y + row * MENU_ROW_H;
    if (i == sel) {
      d.fillRect(boxX + 4, y - 1, MENU_BOX_W - 8, MENU_ROW_H, 0xFEA0);
      d.setTextColor(TFT_BLACK, 0xFEA0);
    } else {
      d.setTextColor(TFT_WHITE, 0x2104);
    }
    d.drawString(labels[i], SCREEN_W / 2, y);
  }
  d.setTextDatum(top_left);
  // Scroll indicators on the right edge of the item window.
  int indX = boxX + MENU_BOX_W - 9;
  if (scroll > 0) {
    int y = boxY + MENU_ITEMS_Y;
    d.fillTriangle(indX, y + 5, indX + 6, y + 5, indX + 3, y, 0xBDF7);
  }
  if (scroll + MENU_VISIBLE < count) {
    int y = boxY + MENU_ITEMS_Y + MENU_VISIBLE * MENU_ROW_H - 6;
    d.fillTriangle(indX, y, indX + 6, y, indX + 3, y + 5, 0xBDF7);
  }
}

static void drawMenuBox() {
  auto& d = M5.Display;
  d.fillRect(menuBoxX(), menuBoxY(), MENU_BOX_W, MENU_BOX_H, 0x2104);
  d.drawRect(menuBoxX(), menuBoxY(), MENU_BOX_W, MENU_BOX_H, 0x8410);
}

// ------------------------------------------------------- control menu
// Music mode BtnB opens this overlay; actions POST to
// media_control /api/control/*.

static String formatClock(int64_t ms) {
  if (ms < 0) ms = 0;
  long sec = (long)(ms / 1000);
  char buf[16];
  snprintf(buf, sizeof(buf), "%ld:%02ld", sec / 60, sec % 60);
  return String(buf);
}

// Menu header: line 1 title + position/duration (plus interlude
// countdown) + clock; line 2 lyrics source / connection / battery.
// Redrawn alone once a second while the menu is open.
static void drawControlMenuHeader() {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  d.fillRect(boxX + 2, boxY + 2, MENU_BOX_W - 4, 13, 0x2104);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_left);
  // Clock on the left: interlude + position + clock would not fit
  // next to a title in this width.
  d.drawString(clockLabel(), boxX + 6, boxY + 2);
  String timeText;
  int countdown = -1;
  if (track.valid) {
    int64_t pos = interpolatedPosition();
    lastMenuSecond = (int)(pos / 1000);
    timeText = formatClock(pos) + " / " + formatClock(track.durationMs);
    int idx = -1;
    for (int i = 0; i < (int)lyrics.size(); i++) {
      if (lyrics[i].timeMs <= pos) idx = i;
      else break;
    }
    countdown = interludeCountdown(pos, idx);
    if (countdown >= 0) {
      timeText = String("間奏 ") + String(countdown) + " 秒 " + timeText;
    }
  } else {
    lastMenuSecond = -1;
    timeText = "--:-- / --:--";
  }
  lastMenuCountdown = countdown;
  d.setTextDatum(top_right);
  d.drawString(timeText, boxX + MENU_BOX_W - 6, boxY + 2);
  d.setTextDatum(top_left);
  drawMenuStatusLine(connectionLabel());
  lastMenuHeaderAt = millis();
}

static void drawControlMenu() {
  String labels[10] = {track.isPlaying ? "暫停" : "播放",
                       "下一首",
                       "上一首",
                       String(musicDisplayMode == 0 ? "● " : "") + "一般顯示",
                       String(musicDisplayMode == 1 ? "● " : "") + "全螢幕歌詞",
                       String(musicDisplayMode == 2 ? "● " : "") + "全螢幕歌名",
                       screenTimeoutLabel(),
                       brightnessLabel(),
                       wifiToggleLabel(),
                       "關閉"};
  drawMenuBox();
  drawControlMenuHeader();
  drawMenuItems(labels, 10, controlMenuSel, controlMenuScroll);
}

static void closeControlMenu() {
  controlMenuOpen = false;
  if (track.valid && drawnTrackKey.length() && drawnTrackKey[0] != '!') {
    if (musicDisplayMode == 1) {
      drawFullscreenLyrics();
    } else {
      drawMusicStatic();
      drawLyrics();
      drawProgress();
    }
  } else {
    drawnTrackKey = "";
    musicDirty = true;  // let musicLoop repaint status/idle/error
  }
}

static void openControlMenu() {
  controlMenuOpen = true;
  controlMenuSel = 0;
  controlMenuScroll = 0;
  controlMenuAt = millis();
  drawControlMenu();
}

static void sendMediaControl(const char* action) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("control %s: WiFi not connected\n", action);
    return;
  }
  HTTPClient http;
  http.setTimeout(3000);
  http.setReuse(false);
  if (!http.begin(effectiveMediaUrl() + "/api/control/" + action)) {
    Serial.printf("control %s: URL invalid\n", action);
    return;
  }
  http.addHeader("Connection", "close");
  http.addHeader("Content-Type", "application/json");
  if (cfg.mediaKey.length()) {
    http.addHeader("Authorization", "Bearer " + cfg.mediaKey);
  }
  int code = http.POST("{}");
  Serial.printf("control %s: HTTP %d\n", action, code);
  http.end();
}

static void executeControlMenu() {
  int sel = controlMenuSel;
  if (sel >= 6 && sel <= 8) {  // cycle in place, menu stays open
    if (sel == 6) cycleScreenTimeout();
    else if (sel == 7) cycleBrightness();
    else cycleWifiToggle();
    controlMenuAt = millis();
    drawControlMenu();
    return;
  }
  if (sel >= 3 && sel <= 5) {  // display layout items
    musicDisplayMode = sel - 3;
    closeControlMenu();  // redraws in the new layout
    return;
  }
  closeControlMenu();
  if (sel == 9) return;  // 關閉
  const char* action = sel == 0 ? (track.isPlaying ? "pause" : "play")
                       : sel == 1 ? "next"
                                  : "previous";
  if (sel == 0 && track.valid) {
    // Optimistic flip so progress/lyrics react before the poll lands;
    // drop the snapshot anchor so interpolation uses local time, but
    // keep the clock offset estimate for the next snapshot.
    track.positionMs = interpolatedPosition();
    track.isPlaying = !track.isPlaying;
    track.polledAt = millis();
    track.timestampMs = 0;
    drawProgress();
  }
  sendMediaControl(action);
  musicDirty = true;  // immediate poll on next musicLoop
  lastPollAt = 0;
}

// ---------------------------------------------------------------- SSE
// Primary music-state transport: GET /api/events?artwork=0, server
// pushes a snapshot on state change plus heartbeat comments. Poll
// takes over while SSE is down (see musicLoop). Screen-off keeps
// the SSE connection (change-only push is cheap; no redraws until
// wake). Menu-open also keeps receiving; state updates underneath
// and the screen redraws on close.

enum SsePhase { SSE_HEADERS, SSE_CHUNK_SIZE, SSE_CHUNK_DATA,
                SSE_CHUNK_CRLF, SSE_RAW };
static SsePhase ssePhase = SSE_HEADERS;
static bool sseChunked = false;
static bool sseStatusOk = false;
static int32_t sseChunkLeft = 0;
static int sseCrlfLeft = 0;
static String sseLine;   // current transport/SSE line being built
static String sseData;   // accumulated data: payload of one event
static const size_t SSE_MAX_EVENT = 8192;

static void sseDisconnect(const char* why, bool scheduleRetry) {
  if (sseConnected) Serial.printf("sse: disconnected (%s)\n", why);
  sseClient.stop();
  bool wasUp = sseEstablished;
  sseConnected = false;
  sseEstablished = false;
  sseLine = "";
  sseData = "";
  if (!scheduleRetry) {
    sseDownSince = 0;
    sseNextAttemptAt = 0;
    sseBackoffIdx = 0;
    sseFallbackLogged = false;
    sseBackoffLogged = false;
    return;
  }
  if (wasUp || sseDownSince == 0)
    sseDownSince = millis() ? millis() : 1;  // 0 is the sentinel
  sseBackoffLogged = false;
  static const uint32_t kBackoff[] = {1000, 2000, 5000, 10000};
  uint32_t wait = kBackoff[sseBackoffIdx < 3 ? sseBackoffIdx : 3];
  if (sseBackoffIdx < 3) sseBackoffIdx++;
  sseNextAttemptAt = millis() + wait;
  Serial.printf("sse: retry in %u ms\n", (unsigned)wait);
}

static bool sseUp() { return sseConnected && sseEstablished; }

// One complete SSE event: parse and apply the snapshot.
static void sseDispatchEvent() {
  if (sseData.isEmpty()) return;
  Serial.printf("sse: event %u bytes\n", (unsigned)sseData.length());
  JsonDocument filter(&psramAllocator);
  snapshotFilter(filter);
  JsonDocument doc(&psramAllocator);
  DeserializationError err = deserializeJson(
      doc, sseData, DeserializationOption::Filter(filter));
  sseData = "";
  if (err != DeserializationError::Ok) {
    Serial.printf("sse: JSON %s, reconnecting\n", err.c_str());
    sseDisconnect("bad json", true);
    return;
  }
  applySnapshot(doc, millis(), true);
  sseRefreshPending = true;
}

// Feed one decoded body byte into the SSE line parser. Returns false
// when the connection was torn down (oversized event) mid-feed.
static bool sseFeedBodyByte(uint8_t c) {
  if (c != '\n') {
    if (c != '\r') sseLine += (char)c;
    if (sseLine.length() > SSE_MAX_EVENT ||
        sseData.length() + sseLine.length() > SSE_MAX_EVENT) {
      // Old media_control ignoring artwork=0: events carry the
      // base64 cover. Give up on SSE until music mode is
      // re-entered; poll instead (its streaming filter handles
      // the big body).
      sseOversizedBytes = sseData.length() + sseLine.length();
      Serial.printf("sse: oversized event (%u bytes so far, line "
                    "%u + data %u), disabling SSE until music "
                    "mode re-entry, poll fallback\n",
                    (unsigned)sseOversizedBytes,
                    (unsigned)sseLine.length(),
                    (unsigned)sseData.length());
      sseDisabled = true;
      sseDisconnect("oversized event", false);
      return false;
    }
    return true;
  }
  String line = sseLine;
  sseLine = "";
  if (line.isEmpty()) {
    sseDispatchEvent();
  } else if (line[0] == ':') {
    // Heartbeat comment; last-byte time already updated by caller.
  } else if (line.startsWith("data:")) {
    String payload = line.substring(5);
    if (payload.startsWith(" ")) payload.remove(0, 1);
    if (sseData.length()) sseData += '\n';
    sseData += payload;
  }
  // event:/id:/retry: fields are ignored.
  return sseConnected;
}

// Feed raw transport bytes: headers, then chunked or raw body.
static void sseFeed(const uint8_t* buf, size_t len) {
  for (size_t i = 0; i < len && sseConnected; i++) {
    uint8_t c = buf[i];
    switch (ssePhase) {
      case SSE_HEADERS:
        if (c == '\n') {
          String line = sseLine;
          sseLine = "";
          if (line.isEmpty()) {
            if (!sseStatusOk) {
              sseDisconnect("non-200 response", true);
              return;
            }
            sseEstablished = true;
            sseDownSince = 0;
            sseBackoffIdx = 0;
            sseFallbackLogged = false;
            ssePhase = sseChunked ? SSE_CHUNK_SIZE : SSE_RAW;
            Serial.printf("sse: connected (%s)\n",
                          sseChunked ? "chunked" : "raw");
          } else if (line.startsWith("HTTP/")) {
            sseStatusOk = line.indexOf(" 200") >= 0;
            if (!sseStatusOk)
              Serial.printf("sse: HTTP status: %s\n", line.c_str());
          } else {
            String lower = line;
            lower.toLowerCase();
            if (lower.startsWith("transfer-encoding:") &&
                lower.indexOf("chunked") >= 0)
              sseChunked = true;
          }
        } else if (c != '\r') {
          sseLine += (char)c;
          if (sseLine.length() > 512) {
            sseDisconnect("header too long", true);
            return;
          }
        }
        break;
      case SSE_CHUNK_SIZE:
        if (c == '\n') {
          long size = strtol(sseLine.c_str(), nullptr, 16);
          sseLine = "";
          if (size <= 0) {  // terminal chunk: stream ended
            sseDisconnect("stream ended", true);
            return;
          }
          sseChunkLeft = (int32_t)size;
          ssePhase = SSE_CHUNK_DATA;
        } else if (c != '\r') {
          sseLine += (char)c;
          if (sseLine.length() > 32) {
            sseDisconnect("bad chunk size", true);
            return;
          }
        }
        break;
      case SSE_CHUNK_DATA:
        if (!sseFeedBodyByte(c)) return;
        if (--sseChunkLeft <= 0) {
          ssePhase = SSE_CHUNK_CRLF;
          sseCrlfLeft = 2;
        }
        break;
      case SSE_CHUNK_CRLF:
        if (--sseCrlfLeft <= 0) ssePhase = SSE_CHUNK_SIZE;
        break;
      case SSE_RAW:
        if (!sseFeedBodyByte(c)) return;
        break;
    }
  }
}

static void sseConnect() {
  String base = effectiveMediaUrl();
  // Parse http://host[:port][/prefix]
  int scheme = base.indexOf("://");
  String rest = scheme >= 0 ? base.substring(scheme + 3) : base;
  int slash = rest.indexOf('/');
  String hostPort = slash >= 0 ? rest.substring(0, slash) : rest;
  String prefix = slash >= 0 ? rest.substring(slash) : "";
  String host = hostPort;
  int port = 80;
  int colon = hostPort.indexOf(':');
  if (colon >= 0) {
    host = hostPort.substring(0, colon);
    port = hostPort.substring(colon + 1).toInt();
    if (port <= 0) port = 80;
  }
  Serial.printf("sse: connecting %s:%d%s/api/events?artwork=0\n",
                host.c_str(), port, prefix.c_str());
  sseClient.stop();
  sseBackoffLogged = false;
  if (sseDownSince == 0)
    sseDownSince = millis() ? millis() : 1;  // until established
  if (!sseClient.connect(host.c_str(), (uint16_t)port, 2000)) {
    Serial.println("sse: connect failed");
    if (sseDownSince == 0)
      sseDownSince = millis() ? millis() : 1;
    sseDisconnect("connect failed", true);
    return;
  }
  String req = "GET " + prefix + "/api/events?artwork=0 HTTP/1.1\r\n" +
               "Host: " + hostPort + "\r\n" +
               "Accept: text/event-stream\r\n" +
               "Cache-Control: no-cache\r\n";
  if (cfg.mediaKey.length())
    req += "Authorization: Bearer " + cfg.mediaKey + "\r\n";
  req += "Connection: keep-alive\r\n\r\n";
  sseClient.print(req);
  sseBaseUrl = base;
  sseConnected = true;
  sseEstablished = false;
  sseStatusOk = false;
  sseChunked = false;
  ssePhase = SSE_HEADERS;
  sseLine = "";
  sseData = "";
  sseLastByteAt = millis();
}

// Pump the SSE connection: reconnect with backoff, read available
// bytes without blocking the loop.
static void sseService() {
  if (sseDisabled) return;
  if (apMode || WiFi.status() != WL_CONNECTED) {
    if (sseConnected) sseDisconnect("wifi down", false);
    return;
  }
  if (sseConnected && effectiveMediaUrl() != sseBaseUrl) {
    sseDisconnect("media url changed", false);
    // Brief pause before reconnecting so a flapping effective URL
    // (e.g. gateway IP churn on hotspot) cannot spin a tight
    // connect/disconnect loop; downSince keeps fallback honest.
    sseDownSince = millis() ? millis() : 1;
    sseNextAttemptAt = millis() + 500;
  }
  if (!sseConnected) {
    int32_t waitMs = (int32_t)(sseNextAttemptAt - millis());
    if (waitMs > 0) {
      if (!sseBackoffLogged) {
        sseBackoffLogged = true;
        Serial.printf("sse: backoff, next attempt in %d ms\n",
                      (int)waitMs);
      }
      return;
    }
    sseConnect();
    return;
  }
  uint8_t buf[512];
  size_t budget = 4096;
  while (sseConnected && budget > 0) {
    int avail = sseClient.available();
    if (avail <= 0) break;
    size_t want = avail < (int)sizeof(buf) ? (size_t)avail : sizeof(buf);
    if (want > budget) want = budget;
    int got = sseClient.read(buf, want);
    if (got <= 0) break;
    budget -= got;
    sseLastByteAt = millis();
    sseFeed(buf, (size_t)got);
  }
  if (!sseConnected) return;
  if (!sseClient.connected() && sseClient.available() <= 0) {
    sseDisconnect("closed by server", true);
  } else if (!sseEstablished &&
             millis() - sseLastByteAt > 10000) {
    // TCP accepted but headers never completed: don't sit in
    // limbo until the 60s heartbeat timeout.
    sseDisconnect("headers timeout", true);
  } else if (millis() - sseLastByteAt > 60000) {
    sseDisconnect("heartbeat timeout", true);
  }
}

// Repaint music screen from current track state after a poll/SSE
// update. Returns true when a status (error/idle) screen is shown.
static bool refreshMusicScreen(bool wasDirty) {
  if (!track.reachable) {
    // Anti-flash: a transient failure keeps the last good track on
    // screen (progress/lyrics keep interpolating). Only sustained
    // failure, or having nothing to show, switches to error screen.
    bool haveTrack = track.valid && drawnTrackKey.length() &&
                     drawnTrackKey[0] != '!';
    if (!haveTrack || pollFailStreak >= 3) {
      String errKey = "!unreachable" + track.lastError;
      if (wasDirty || drawnTrackKey != errKey) {
        drawnTrackKey = errKey;
        drawStatus("連不到 media_control",
                   effectiveMediaUrl() + "\n" + track.lastError +
                       "\n裝置 IP " + WiFi.localIP().toString() + "（" +
                       WiFi.SSID() + "）");
      }
      return true;
    }
    return false;
  }
  if (!track.valid) {
    // Nothing playing. Poll requires two in a row before leaving a
    // track screen (sessions flicker); an SSE idle event is an
    // authoritative change, so one is enough.
    bool haveTrack = drawnTrackKey.length() && drawnTrackKey[0] != '!';
    if (!haveTrack || idleStreak >= 2 || lastSnapshotViaSse) {
      if (wasDirty || drawnTrackKey != "!idle") {
        drawnTrackKey = "!idle";
        drawStatus("現在沒有播放", "在手機上放首歌吧");
      }
      return true;
    }
    return false;
  }
  String key = trackKeyOf(track);
  if (key != drawnTrackKey) {
    drawnTrackKey = key;
    if (musicDisplayMode != 1) drawMusicStatic();
    drawProgress();
    if (key != lyricsKey) {
      lyricsAttempts = 0;
      fetchLyrics();
    }
    drawLyrics();
  }
  return false;
}

static void musicLoop() {
  if (uploadActive) return;  // keep the loop free for the upload
  if (screenOff) {
    // Keep SSE connected (change-only push is cheap); no redraws or
    // lyric fetches until wake. Slow poll only while SSE is down.
    sseService();
    if (sseRefreshPending) {
      sseRefreshPending = false;
      musicDirty = true;  // repaint on wake
    }
    if (!sseUp() && millis() - lastPollAt >= 5000 &&
        WiFi.status() == WL_CONNECTED && !apMode) {
      pollMusic();
    }
    return;
  }
  if (controlMenuOpen) {
    // Keep receiving SSE under the menu; state updates, screen
    // redraws on close. Header clock ticks from local interpolation.
    sseService();
    if (sseRefreshPending) {
      sseRefreshPending = false;
      musicDirty = true;
    }
    if (millis() - controlMenuAt >= 5000) {
      closeControlMenu();
    } else {
      // Header ticks once a second (position, countdown, clock,
      // connection, battery); position second changes can land
      // between ticks, so check those too.
      bool tick = millis() - lastMenuHeaderAt >= 1000;
      if (!tick && track.valid) {
        int64_t pos = interpolatedPosition();
        int idx = -1;
        for (int i = 0; i < (int)lyrics.size(); i++) {
          if (lyrics[i].timeMs <= pos) idx = i;
          else break;
        }
        tick = (int)(pos / 1000) != lastMenuSecond ||
               interludeCountdown(pos, idx) != lastMenuCountdown;
      }
      if (tick) drawControlMenuHeader();
      menuStatusMarqueeTick();
    }
    return;  // menu overlay owns the screen
  }
  if (apMode || WiFi.status() != WL_CONNECTED) {
    sseService();  // tears the connection down
    if (musicDirty) {
      musicDirty = false;
      drawStatus("音樂模式需要 WiFi",
                 cfg.wifiOff ? "WiFi 已關閉（選單可開啟）"
                 : apMode ? String("連上熱點 ") + AP_SSID + " 設定家裡 WiFi"
                          : "WiFi 未連線");
    }
    return;
  }
  bool wasDirty = musicDirty;
  musicDirty = false;
  sseService();
  bool needRefresh = wasDirty;
  if (sseRefreshPending) {
    sseRefreshPending = false;
    needRefresh = true;
  }
  // Poll fallback: SSE disabled, or down for over 3s. Adaptive
  // interval - 1s while playing/unreachable, 5s paused/idle. A
  // dirty flag (boot, wake, control action) polls immediately when
  // SSE is not up so first paint / feedback stays fast.
  bool fallback = sseDisabled ||
                  (!sseUp() && sseDownSince != 0 &&
                   millis() - sseDownSince >= 3000);
  uint32_t pollInterval =
      (!track.reachable || (track.valid && track.isPlaying))
          ? MUSIC_POLL_MS
          : 5000;
  // One calibration poll when the clock offset is missing or only
  // epoch-estimated, even while SSE is up: SSE receipt time cannot
  // measure the offset, and without a good offset the snapshot age
  // cannot be compensated (lyrics lag). Throttled to 30s.
  bool needCalib = track.valid &&
                   (!serverOffsetValid || serverOffsetFromEpoch) &&
                   millis() - lastCalibPollAt >= 30000;
  if (needCalib) lastCalibPollAt = millis();
  if (needCalib || (wasDirty && !sseUp()) ||
      (fallback && millis() - lastPollAt >= pollInterval)) {
    if (fallback && !sseFallbackLogged) {
      sseFallbackLogged = true;
      if (sseDisabled) {
        Serial.printf("sse: poll fallback engaged (disabled: "
                      "oversized event %u bytes; re-enter music "
                      "mode to retry SSE)\n",
                      (unsigned)sseOversizedBytes);
      } else if (sseConnected && !sseEstablished) {
        Serial.printf("sse: poll fallback engaged (down %u ms, "
                      "awaiting response headers)\n",
                      (unsigned)(millis() - sseDownSince));
      } else {
        int32_t waitMs = (int32_t)(sseNextAttemptAt - millis());
        Serial.printf("sse: poll fallback engaged (down %u ms, "
                      "next attempt in %d ms)\n",
                      (unsigned)(millis() - sseDownSince),
                      (int)(waitMs > 0 ? waitMs : 0));
      }
    }
    pollMusic();
    needRefresh = true;
  }
  if (needRefresh && refreshMusicScreen(wasDirty)) return;
  if (!track.valid) return;
  if (drawnTrackKey.length() && drawnTrackKey[0] == '!') return;
  // Retry lyrics a few times if the first fetch came back empty
  // (transient network failure should not mean no lyrics all song).
  if (lyrics.empty() && plainLyrics.length() == 0 &&
      lyricsAttempts > 0 && lyricsAttempts < 3 &&
      millis() >= lyricsRetryAt && trackKeyOf(track) == lyricsKey) {
    fetchLyrics();
    drawLyrics();
  }
  // Lyric line changes and progress run on local interpolation.
  int64_t pos = interpolatedPosition();
  int idx = -1;
  for (int i = 0; i < (int)lyrics.size(); i++) {
    if (lyrics[i].timeMs <= pos) idx = i;
    else break;
  }
  if (idx != currentLyricIdx ||
      interludeCountdown(pos, idx) != lastCountdownSec) {
    drawLyrics();
  }
  if (musicDisplayMode == 0 && drawnTrackKey.length() &&
      drawnTrackKey[0] != '!')
    titleMarqueeTick();
  if (millis() - lastProgressAt >= 500) {
    lastProgressAt = millis();
    drawProgress();
  }
}

// ---------------------------------------------------------------- BLE mode
// Offline media remote: BLE HID consumer control. The phone pairs
// with "Aiixi-clip" and receives play/pause/next/previous/volume
// keys; no WiFi or media_control needed. The NimBLE stack is only
// initialised while this mode is active and deinitialised on exit
// (bonds persist in NVS, so the phone reconnects automatically).
// WiFi is left as-is: if already connected the WebUI keeps working,
// but music polling is suspended and no reconnect attempts are made
// in this mode (see loop()/setup()).

#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>

static bool bleActive = false;               // stack initialised
static volatile bool bleConnected = false;   // set from NimBLE task
static bool bleDirty = true;                 // page needs redraw
static bool bleMenuOpen = false;
static int bleMenuSel = 0;
static int bleMenuScroll = 0;
static uint32_t bleMenuAt = 0;
static uint32_t lastBleMenuHeaderAt = 0;
static uint32_t bleBatteryAt = 0;
static String bleHint;                       // transient hint line
static uint32_t bleHintUntil = 0;
static NimBLEHIDDevice* bleHid = nullptr;
static NimBLECharacteristic* bleInput = nullptr;

// Consumer-control report: one 16-bit usage ID per report.
static const uint8_t BLE_REPORT_MAP[] = {
    0x05, 0x0C,        // Usage Page (Consumer)
    0x09, 0x01,        // Usage (Consumer Control)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1) - must match inputReport(1)
    0x15, 0x00,        //   Logical Minimum (0)
    0x26, 0xFF, 0x03,  //   Logical Maximum (1023)
    0x19, 0x00,        //   Usage Minimum (0)
    0x2A, 0xFF, 0x03,  //   Usage Maximum (1023)
    0x75, 0x10,        //   Report Size (16)
    0x95, 0x01,        //   Report Count (1)
    0x81, 0x00,        //   Input (Data,Array,Abs)
    0xC0               // End Collection
};

// Consumer usage IDs.
static const uint16_t BLE_KEY_PLAY_PAUSE = 0x00CD;
static const uint16_t BLE_KEY_NEXT = 0x00B5;
static const uint16_t BLE_KEY_PREVIOUS = 0x00B6;
static const uint16_t BLE_KEY_VOLUME_UP = 0x00E9;
static const uint16_t BLE_KEY_VOLUME_DOWN = 0x00EA;

class BleServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* server, ble_gap_conn_desc* desc) override {
    bleConnected = true;
    bleDirty = true;
    Serial.printf("ble: connected handle=%u encrypted=%u bonded=%u\n",
                  desc->conn_handle, desc->sec_state.encrypted,
                  desc->sec_state.bonded);
    // Android will not accept HID reports on an unencrypted link.
    // Do not rely on the phone initiating pairing/encryption,
    // especially on reconnects with a cached (broken) descriptor.
    if (!desc->sec_state.encrypted) {
      int rc = NimBLEDevice::startSecurity(desc->conn_handle);
      Serial.printf("ble: startSecurity rc=%d\n", rc);
    }
  }
  void onAuthenticationComplete(ble_gap_conn_desc* desc) override {
    Serial.printf(
        "ble: auth complete handle=%u encrypted=%u bonded=%u "
        "authenticated=%u key_size=%u\n",
        desc->conn_handle, desc->sec_state.encrypted,
        desc->sec_state.bonded, desc->sec_state.authenticated,
        desc->sec_state.key_size);
    bleDirty = true;
  }
  void onDisconnect(NimBLEServer* server, ble_gap_conn_desc* desc) override {
    bleConnected = false;
    bleDirty = true;
    Serial.printf("ble: disconnected handle=%u, re-advertising\n",
                  desc->conn_handle);
    if (bleActive) NimBLEDevice::startAdvertising();
  }
};
static BleServerCallbacks bleCallbacks;

class BleInputCallbacks : public NimBLECharacteristicCallbacks {
  void onSubscribe(NimBLECharacteristic* characteristic,
                   ble_gap_conn_desc* desc, uint16_t subValue) override {
    Serial.printf("ble: input report subscribe handle=%u value=%u "
                  "subscribed=%u\n",
                  desc->conn_handle, subValue,
                  (unsigned)characteristic->getSubscribedCount());
  }
};
static BleInputCallbacks bleInputCallbacks;

static void bleStart() {
  if (bleActive) return;
  NimBLEDevice::init("Aiixi-clip");
  // Bonding + Secure Connections, no IO capability (just works):
  // HID requires an encrypted link, and bonding lets the phone
  // reconnect without re-pairing.
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEServer* server = NimBLEDevice::createServer();
  server->setCallbacks(&bleCallbacks, false);
  bleHid = new NimBLEHIDDevice(server);
  bleInput = bleHid->inputReport(1);
  bleInput->setCallbacks(&bleInputCallbacks);
  bleHid->manufacturer("Aiixi");
  // Generic USB-source PnP identity (Espressif VID), not Apple's:
  // some Android stacks special-case Apple keyboards.
  bleHid->pnp(0x02, 0x303A, 0x0001, 0x0110);
  bleHid->hidInfo(0x00, 0x01);
  bleHid->reportMap((uint8_t*)BLE_REPORT_MAP, sizeof(BLE_REPORT_MAP));
  bleHid->startServices();
  int level = M5.Power.getBatteryLevel();
  if (level >= 0) bleHid->setBatteryLevel((uint8_t)level);
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setAppearance(0x03C1);  // HID keyboard
  adv->addServiceUUID(bleHid->hidService()->getUUID());
  adv->setScanResponse(true);
  adv->start();
  bleActive = true;
  bleDirty = true;
  Serial.println("ble: advertising as Aiixi-clip");
}

static void bleStop() {
  if (!bleActive) return;
  bleActive = false;  // before deinit so onDisconnect won't re-advertise
  bleConnected = false;
  bleMenuOpen = false;
  NimBLEDevice::stopAdvertising();
  delete bleHid;
  bleHid = nullptr;
  bleInput = nullptr;
  NimBLEDevice::deinit(true);  // bonds in NVS are kept
  Serial.println("ble: stopped");
}

static bool bleSendKey(uint16_t usage) {
  if (!bleActive || !bleConnected || !bleInput) return false;
  size_t subscribed = bleInput->getSubscribedCount();
  Serial.printf("ble: sending key 0x%04X subscribed=%u\n", usage,
                (unsigned)subscribed);
  if (subscribed == 0) {
    Serial.println("ble: phone has not subscribed to input report; "
                   "forget Aiixi-clip on phone and re-pair");
    return false;
  }
  uint8_t report[2] = {(uint8_t)(usage & 0xFF), (uint8_t)(usage >> 8)};
  bleInput->setValue(report, sizeof(report));
  bleInput->notify();
  delay(50);
  report[0] = report[1] = 0;  // key release
  bleInput->setValue(report, sizeof(report));
  bleInput->notify();
  Serial.printf("ble: sent key 0x%04X\n", usage);
  return true;
}

static void drawBlePage() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawWrapped("BLE 模式", 8, 18, SCREEN_W - 16, 16, TFT_WHITE, 1, true);
  drawWrapped(bleConnected ? "已連線" : "等待配對…", 8, 48,
              SCREEN_W - 16, 16, bleConnected ? 0x07E0 : 0xFEA0, 1, true);
  drawWrapped("Aiixi-clip", 8, 74, SCREEN_W - 16, 14, 0xBDF7, 1, true);
  String hint = (bleHint.length() && millis() < bleHintUntil)
                    ? bleHint
                    : String("BtnB 開選單控制播放");
  drawWrapped(hint, 8, 104, SCREEN_W - 16, 12, 0x8410, 1, true);
  drawBattery();
  bleDirty = false;
}

static const char* BLE_MENU_LABELS[5] = {"播放/暫停", "下一首", "上一首",
                                         "音量+",     "音量-"};

// BLE menu header: line 1 title + link state + clock; line 2
// lyrics source / connection / battery (shared status line).
static void drawBleMenuHeader() {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  d.fillRect(boxX + 2, boxY + 2, MENU_BOX_W - 4, 13, 0x2104);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_left);
  d.drawString("BLE 控制", boxX + 6, boxY + 2);
  d.setTextDatum(top_right);
  d.drawString(String(bleConnected ? "已連線" : "未連線") + "  " +
                   clockLabel(),
               boxX + MENU_BOX_W - 6, boxY + 2);
  d.setTextDatum(top_left);
  String conn = String("BLE") + (bleConnected ? " 已連線" : " 等待配對");
  if (cfg.wifiOff) conn += " · WiFi 已關閉";
  else if (apMode) conn += " · 設定 AP";
  else if (WiFi.status() == WL_CONNECTED) conn += " · WiFi " + WiFi.SSID();
  else conn += " · WiFi 未連線";
  drawMenuStatusLine(conn);
  lastBleMenuHeaderAt = millis();
}

static void drawBleMenu() {
  String labels[9];
  for (int i = 0; i < 5; i++) labels[i] = BLE_MENU_LABELS[i];
  labels[5] = screenTimeoutLabel();
  labels[6] = brightnessLabel();
  labels[7] = wifiToggleLabel();
  labels[8] = "關閉";
  drawMenuBox();
  drawBleMenuHeader();
  drawMenuItems(labels, 9, bleMenuSel, bleMenuScroll);
}

static void openBleMenu() {
  bleMenuOpen = true;
  bleMenuSel = 0;
  bleMenuScroll = 0;
  bleMenuAt = millis();
  drawBleMenu();
}

static void executeBleMenu() {
  int sel = bleMenuSel;
  if (sel >= 5 && sel <= 7) {  // cycle in place, menu stays open
    if (sel == 5) cycleScreenTimeout();
    else if (sel == 6) cycleBrightness();
    else cycleWifiToggle();
    bleMenuAt = millis();
    drawBleMenu();
    return;
  }
  bleMenuOpen = false;
  if (sel < 5) {
    static const uint16_t keys[5] = {BLE_KEY_PLAY_PAUSE, BLE_KEY_NEXT,
                                     BLE_KEY_PREVIOUS, BLE_KEY_VOLUME_UP,
                                     BLE_KEY_VOLUME_DOWN};
    if (!bleSendKey(keys[sel])) {
      bleHint = "未連線，請先配對";
      bleHintUntil = millis() + 3000;
    } else {
      bleHint = String("已送出：") + BLE_MENU_LABELS[sel];
      bleHintUntil = millis() + 2000;
    }
  }
  drawBlePage();
}

static void bleLoop() {
  if (uploadActive) return;
  if (!bleActive) bleStart();
  if (screenOff) return;  // HID stays up; page redraws on wake
  if (bleMenuOpen) {
    if (millis() - bleMenuAt >= 5000) {
      bleMenuOpen = false;
      drawBlePage();
    } else if (bleDirty) {
      bleDirty = false;
      drawBleMenuHeader();  // connection status in header changed
    } else if (millis() - lastBleMenuHeaderAt >= 1000) {
      drawBleMenuHeader();  // clock / battery tick
    }
    menuStatusMarqueeTick();
    return;
  }
  if (bleDirty || millis() - bleBatteryAt >= 30000 ||
      (bleHint.length() && millis() >= bleHintUntil)) {
    bleBatteryAt = millis();
    if (millis() >= bleHintUntil) bleHint = "";
    drawBlePage();
    int level = M5.Power.getBatteryLevel();
    if (bleHid && level >= 0) bleHid->setBatteryLevel((uint8_t)level);
  }
}


// ------------------------------------------------------------- clock mode
// Independent clock page: large HH:MM:SS + date/weekday, battery
// and connection status. Time comes from the BM8563-seeded system
// clock, so it works fully offline; WiFi is kept/reconnected in the
// background (loop() runs wifiReconnectLoop for every mode except
// BLE) purely so NTP can correct it. No SSE/poll here. BtnB opens
// the shared settings menu (screen timeout / brightness / close).

static bool clockDirty = true;       // full page redraw pending
static bool clockMenuOpen = false;
static int clockMenuSel = 0;
static int clockMenuScroll = 0;
static uint32_t clockMenuAt = 0;
static uint32_t lastClockMenuHeaderAt = 0;
static int lastClockSecond = -1;     // partial-redraw tracking
// Sub-pages under the clock (TOTP / weather), opened from its menu.
static int clockSubPage = 0;  // 0 = clock, 1 = TOTP, 2 = weather
static bool subPageDirty = true;
static bool weatherRefreshRequested = false;
static void openClockSubPage(int page);  // defined below clockLoop
static void clockSubPageLoop();

// Connection wording without music transport (no SSE/poll here).
static String clockConnectionLabel() {
  if (cfg.wifiOff) return "WiFi 已關閉";
  if (apMode) return "設定 AP";
  if (WiFi.status() != WL_CONNECTED) return "WiFi 未連線";
  String ssid = WiFi.SSID();
  return String("WiFi") + (ssid.length() ? " " + ssid : "");
}

static void drawClockPage(bool full) {
  auto& d = M5.Display;
  if (full) d.fillScreen(TFT_BLACK);
  bool valid = clockValid();
  String timeText = "--:--:--";
  String dateText = "時間未設定";
  int second = -1;
  if (valid) {
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    second = tmv.tm_sec;
    char buf[32];
    snprintf(buf, sizeof(buf), "%02d:%02d:%02d", tmv.tm_hour,
             tmv.tm_min, tmv.tm_sec);
    timeText = buf;
    static const char* kWeekday[] = {"週日", "週一", "週二", "週三",
                                     "週四", "週五", "週六"};
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d ", tmv.tm_year + 1900,
             tmv.tm_mon + 1, tmv.tm_mday);
    dateText = String(buf) + kWeekday[tmv.tm_wday];
  }
  lastClockSecond = second;
  // Large time: efontTW_16 scaled x3 (linking efontTW_24 would cost
  // far more flash than we have); fall back to x2 if it ever
  // measures wider than the screen.
  d.fillRect(0, 26, SCREEN_W, 54, TFT_BLACK);
  d.setFont(&lgfx::fonts::efontTW_16);
  d.setTextSize(3);
  if (d.textWidth(timeText) > SCREEN_W - 8) d.setTextSize(2);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setTextDatum(top_center);
  d.drawString(timeText, SCREEN_W / 2, 30);
  d.setTextSize(1);
  // Date + weekday, then connection / battery (or the set-time hint).
  d.fillRect(0, 86, SCREEN_W, 44, TFT_BLACK);
  d.setFont(&lgfx::fonts::efontTW_14);
  d.setTextColor(0xBDF7, TFT_BLACK);
  d.drawString(dateText, SCREEN_W / 2, 88);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0x8410, TFT_BLACK);
  String status;
  if (!valid) {
    status = "連 WiFi 同步或 WebUI 設定";
  } else {
    int level = M5.Power.getBatteryLevel();
    status = clockConnectionLabel() + " · 電量 " +
             (level >= 0 ? String(level) + "%" : String("--%"));
    status = truncateToWidth(status, SCREEN_W - 16);
  }
  d.drawString(status, SCREEN_W / 2, 112);
  d.setTextDatum(top_left);
  drawBattery();
  clockDirty = false;
}

// Clock menu header: line 1 title + clock; line 2 shared status
// line (lyrics source / connection / battery, marquee if wide).
static void drawClockMenuHeader() {
  auto& d = M5.Display;
  const int boxX = menuBoxX(), boxY = menuBoxY();
  d.fillRect(boxX + 2, boxY + 2, MENU_BOX_W - 4, 13, 0x2104);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_left);
  d.drawString("時鐘", boxX + 6, boxY + 2);
  d.setTextDatum(top_right);
  d.drawString(clockLabel(), boxX + MENU_BOX_W - 6, boxY + 2);
  d.setTextDatum(top_left);
  drawMenuStatusLine(clockConnectionLabel());
  lastClockMenuHeaderAt = millis();
}

static void drawClockMenu() {
  String labels[6] = {"TOTP", "天氣", wifiToggleLabel(),
                      screenTimeoutLabel(), brightnessLabel(), "關閉"};
  drawMenuBox();
  drawClockMenuHeader();
  drawMenuItems(labels, 6, clockMenuSel, clockMenuScroll);
}

static void openClockMenu() {
  clockMenuOpen = true;
  clockMenuSel = 0;
  clockMenuScroll = 0;
  clockMenuAt = millis();
  drawClockMenu();
}

static void executeClockMenu() {
  int sel = clockMenuSel;
  if (sel == 0 || sel == 1) {  // TOTP / weather sub-page
    clockMenuOpen = false;
    openClockSubPage(sel + 1);
    return;
  }
  if (sel >= 2 && sel <= 4) {  // cycle in place, menu stays open
    if (sel == 2) cycleWifiToggle();
    else if (sel == 3) cycleScreenTimeout();
    else cycleBrightness();
    clockMenuAt = millis();
    drawClockMenu();
    return;
  }
  clockMenuOpen = false;
  drawClockPage(true);
}

static void clockLoop() {
  if (uploadActive) return;
  if (screenOff) return;  // page redraws on wake (clockDirty)
  if (clockSubPage != 0) {
    clockSubPageLoop();
    return;
  }
  if (clockMenuOpen) {
    if (millis() - clockMenuAt >= 5000) {
      clockMenuOpen = false;
      drawClockPage(true);
    } else {
      if (millis() - lastClockMenuHeaderAt >= 1000)
        drawClockMenuHeader();
      menuStatusMarqueeTick();
    }
    return;
  }
  if (clockDirty) {
    drawClockPage(true);
    return;
  }
  // Partial redraw once a second (time/date/status bands only).
  int second = -1;
  if (clockValid()) {
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    second = tmv.tm_sec;
  }
  if (second != lastClockSecond) drawClockPage(false);
}

// ------------------------------------------------- clock sub-pages
// TOTP and weather live under the clock page (its BtnB menu opens
// them). BtnA short returns to the clock; BtnB short is the page
// action (next TOTP account / weather refresh). BtnA long (WiFi
// menu) and BtnB long (flip) keep working via loop().

// Decode a base32 secret (RFC 4648; spaces/hyphens ignored, case
// insensitive, padding optional). Returns bytes written, 0 on error.
static int base32Decode(const String& in, uint8_t* out, int outMax) {
  int bits = 0, value = 0, n = 0;
  for (size_t i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == ' ' || c == '-' || c == '=') continue;
    if (c >= 'a' && c <= 'z') c -= 32;
    int v;
    if (c >= 'A' && c <= 'Z') v = c - 'A';
    else if (c >= '2' && c <= '7') v = c - '2' + 26;
    else return 0;
    value = (value << 5) | v;
    bits += 5;
    if (bits >= 8) {
      if (n >= outMax) return 0;
      out[n++] = (uint8_t)(value >> (bits - 8));
      bits -= 8;
    }
  }
  return n;
}

// Normalise a user-entered secret for storage; "" when invalid.
static String normalizeTotpSecret(String s) {
  s.trim();
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == ' ' || c == '-' || c == '=') continue;
    if (c >= 'a' && c <= 'z') c -= 32;
    out += c;
  }
  uint8_t key[64];
  int keyLen = base32Decode(out, key, sizeof(key));
  return keyLen >= 8 ? out : String("");
}

// RFC 6238 TOTP, 30s period, 6 digits, HMAC-SHA1 (mbedtls is
// already linked for TLS). "" when the secret does not decode.
static String totpCode(const String& secret, time_t now) {
  uint8_t key[64];
  int keyLen = base32Decode(secret, key, sizeof(key));
  if (keyLen <= 0) return "";
  uint64_t counter = (uint64_t)(now / 30);
  uint8_t msg[8];
  for (int i = 7; i >= 0; i--) {
    msg[i] = (uint8_t)(counter & 0xFF);
    counter >>= 8;
  }
  uint8_t hash[20];
  const mbedtls_md_info_t* info =
      mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
  if (!info ||
      mbedtls_md_hmac(info, key, keyLen, msg, sizeof(msg), hash) != 0) {
    return "";
  }
  int offset = hash[19] & 0x0F;
  uint32_t binary = ((uint32_t)(hash[offset] & 0x7F) << 24) |
                    ((uint32_t)hash[offset + 1] << 16) |
                    ((uint32_t)hash[offset + 2] << 8) |
                    (uint32_t)hash[offset + 3];
  char buf[8];
  snprintf(buf, sizeof(buf), "%06u", (unsigned)(binary % 1000000));
  return String(buf);
}

static int totpSel = 0;
static int lastTotpSecond = -1;

static void drawTotpPage() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawBattery();
  if (totpCount == 0) {
    drawWrapped("TOTP", 8, 18, SCREEN_W - 16, 16, TFT_WHITE, 1, true);
    drawWrapped("尚未設定帳號\n請在 WebUI 設定頁新增", 8, 52,
                SCREEN_W - 16, 14, 0xBDF7, 2, true);
    drawWrapped("BtnA 返回時鐘", 8, 112, SCREEN_W - 16, 12, 0x8410, 1,
                true);
    return;
  }
  if (totpSel >= totpCount) totpSel = 0;
  const TotpEntry& e = totpEntries[totpSel];
  drawWrapped(e.label.length() ? e.label : String("TOTP"), 8, 10,
              SCREEN_W - 16, 16, TFT_WHITE, 1, true);
  if (!clockValid()) {
    drawWrapped("時間未設定\n連 WiFi 同步或 WebUI 設定", 8, 52,
                SCREEN_W - 16, 14, 0xFEA0, 2, true);
    drawWrapped("BtnA 返回時鐘", 8, 112, SCREEN_W - 16, 12, 0x8410, 1,
                true);
    return;
  }
  time_t now = time(nullptr);
  String code = totpCode(e.secret, now);
  String shown = code.length() == 6
                     ? code.substring(0, 3) + " " + code.substring(3)
                     : String("------");
  d.setFont(&lgfx::fonts::efontTW_16);
  d.setTextSize(3);
  if (d.textWidth(shown) > SCREEN_W - 8) d.setTextSize(2);
  d.setTextColor(0xFEA0, TFT_BLACK);
  d.setTextDatum(top_center);
  d.drawString(shown, SCREEN_W / 2, 38);
  d.setTextSize(1);
  int remain = 30 - (int)(now % 30);
  lastTotpSecond = (int)now;
  // Countdown bar + seconds; redrawn by the sub-page loop.
  d.fillRect(20, 96, SCREEN_W - 40, 6, 0x2104);
  d.fillRect(20, 96, (SCREEN_W - 40) * remain / 30, 6, 0x07E0);
  d.setFont(&lgfx::fonts::efontTW_12);
  d.setTextColor(0xBDF7, TFT_BLACK);
  String foot = String(remain) + " 秒後更新";
  if (totpCount > 1) {
    foot += " · " + String(totpSel + 1) + "/" + String(totpCount) +
            "（BtnB 切換）";
  }
  d.drawString(foot, SCREEN_W / 2, 108);
  d.setTextDatum(top_left);
}

// Weather: county forecast scraped from the CWA public website
// (no API key - user rule; the OpenData API needs one). Location
// is municipality-level only, chosen in the WebUI. Last result is
// cached in NVS so the page works offline with an age label.
struct CountyInfo {
  const char* name;
  const char* cid;  // CWA County.html?CID= code
};
static const CountyInfo kCounties[] = {
    {"基隆市", "10017"}, {"臺北市", "63"},    {"新北市", "65"},
    {"桃園市", "68"},    {"新竹縣", "10004"}, {"新竹市", "10018"},
    {"苗栗縣", "10005"}, {"臺中市", "66"},    {"彰化縣", "10007"},
    {"南投縣", "10008"}, {"雲林縣", "10009"}, {"嘉義縣", "10010"},
    {"嘉義市", "10020"}, {"臺南市", "67"},    {"高雄市", "64"},
    {"屏東縣", "10013"}, {"宜蘭縣", "10002"}, {"花蓮縣", "10015"},
    {"臺東縣", "10014"}, {"澎湖縣", "10016"}, {"金門縣", "09020"},
    {"連江縣", "09007"},
};
static const int kCountyCount =
    sizeof(kCounties) / sizeof(kCounties[0]);

struct WeatherCache {
  bool ok = false;
  uint8_t county = 0xFF;
  String condition;
  int tempMin = 0, tempMax = 0;
  int rainChance = -1;   // -1 = not reported
  String period;         // forecast period label from CWA
  time_t fetchedAt = 0;  // device time of fetch (0 = unknown)
};
static WeatherCache weatherCache;
static bool weatherCacheLoaded = false;
static String weatherError;

static void loadWeatherCache() {
  if (weatherCacheLoaded) return;
  weatherCacheLoaded = true;
  prefs.begin("aiixi-clip", true);
  // isKey guards: missing keys log NOT_FOUND errors otherwise
  // (normal on first boot before any successful fetch).
  if (prefs.isKey("wx_c_county"))
    weatherCache.county = prefs.getUChar("wx_c_county", 0xFF);
  if (prefs.isKey("wx_c_cond"))
    weatherCache.condition = prefs.getString("wx_c_cond", "");
  if (prefs.isKey("wx_c_tmin"))
    weatherCache.tempMin = prefs.getInt("wx_c_tmin", 0);
  if (prefs.isKey("wx_c_tmax"))
    weatherCache.tempMax = prefs.getInt("wx_c_tmax", 0);
  if (prefs.isKey("wx_c_pop"))
    weatherCache.rainChance = prefs.getInt("wx_c_pop", -1);
  if (prefs.isKey("wx_c_period"))
    weatherCache.period = prefs.getString("wx_c_period", "");
  if (prefs.isKey("wx_c_at"))
    weatherCache.fetchedAt = (time_t)prefs.getULong64("wx_c_at", 0);
  prefs.end();
  weatherCache.ok = weatherCache.condition.length() > 0;
}

static void saveWeatherCache() {
  prefs.begin("aiixi-clip", false);
  prefs.putUChar("wx_c_county", weatherCache.county);
  prefs.putString("wx_c_cond", weatherCache.condition);
  prefs.putInt("wx_c_tmin", weatherCache.tempMin);
  prefs.putInt("wx_c_tmax", weatherCache.tempMax);
  prefs.putInt("wx_c_pop", weatherCache.rainChance);
  prefs.putString("wx_c_period", weatherCache.period);
  prefs.putULong64("wx_c_at", (uint64_t)weatherCache.fetchedAt);
  prefs.end();
}

static bool fetchWeather();  // defined just below drawWeatherPage

static String weatherAgeLabel() {
  if (!clockValid() || weatherCache.fetchedAt <= 0) return "快取資料";
  long ageMin = (long)((time(nullptr) - weatherCache.fetchedAt) / 60);
  if (ageMin < 1) return "剛更新";
  if (ageMin < 60) return String(ageMin) + " 分鐘前更新";
  if (ageMin < 60 * 24) return String(ageMin / 60) + " 小時前更新";
  return String(ageMin / (60 * 24)) + " 天前更新";
}

static void drawWeatherPage() {
  auto& d = M5.Display;
  d.fillScreen(TFT_BLACK);
  drawBattery();
  const char* countyName =
      kCounties[cfg.weatherCounty < kCountyCount ? cfg.weatherCounty
                                                 : 13]
          .name;
  drawWrapped(String(countyName) + " 天氣", 8, 8, SCREEN_W - 16, 16,
              TFT_WHITE, 1, true);
  bool haveCache = weatherCache.ok &&
                   weatherCache.county == cfg.weatherCounty;
  if (!haveCache) {
    drawWrapped(weatherError.length() ? weatherError
                                      : String("尚無天氣資料"),
                8, 48, SCREEN_W - 16, 14, 0xFEA0, 2, true);
    drawWrapped(cfg.wifiOff ? "WiFi 已關閉（選單可開啟）"
                            : "BtnB 重新抓取 · BtnA 返回",
                8, 104, SCREEN_W - 16, 12, 0x8410, 1, true);
    return;
  }
  drawWrapped(weatherCache.condition, 8, 34, SCREEN_W - 16, 16,
              0xFEA0, 1, true);
  char buf[48];
  snprintf(buf, sizeof(buf), "%d ~ %d °C", weatherCache.tempMin,
           weatherCache.tempMax);
  d.setFont(&lgfx::fonts::efontTW_16);
  d.setTextSize(2);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
  d.setTextDatum(top_center);
  d.drawString(buf, SCREEN_W / 2, 58);
  d.setTextSize(1);
  String detail;
  if (weatherCache.rainChance >= 0)
    detail = "降雨機率 " + String(weatherCache.rainChance) + "%";
  if (weatherCache.period.length()) {
    if (detail.length()) detail += " · ";
    detail += weatherCache.period;
  }
  drawWrapped(detail, 8, 92, SCREEN_W - 16, 12, 0xBDF7, 1, true);
  String foot = weatherAgeLabel();
  if (weatherError.length()) foot += "（更新失敗）";
  foot += " · BtnB 更新";
  drawWrapped(foot, 8, 112, SCREEN_W - 16, 12, 0x8410, 1, true);
  d.setTextDatum(top_left);
}

// First integer at/after pos, or -1. Stops scanning after limit
// bytes so a missing number cannot run into the next sentence.
static int scanInt(const String& s, int pos, int limit) {
  int end = min((int)s.length(), pos + limit);
  // Digit value at byte i (ASCII or full-width ０-９, UTF-8
  // EF BC 90-99, which some CWA entries use), -1 if none.
  // Sets width to the digit's byte length.
  auto digitAt = [&](int i, int& width) -> int {
    width = 1;
    if (i >= end) return -1;
    unsigned char c = (unsigned char)s[i];
    if (c >= '0' && c <= '9') return c - '0';
    if (c == 0xEF && i + 2 < (int)s.length() &&
        (unsigned char)s[i + 1] == 0xBC &&
        (unsigned char)s[i + 2] >= 0x90 &&
        (unsigned char)s[i + 2] <= 0x99) {
      width = 3;
      return (unsigned char)s[i + 2] - 0x90;
    }
    return -1;
  };
  for (int i = pos; i < end; i++) {
    int w;
    int d = digitAt(i, w);
    if (d >= 0) {
      int v = 0;
      while (d >= 0) {
        v = v * 10 + d;
        i += w;
        d = digitAt(i, w);
      }
      return v;
    }
  }
  return -1;
}

// Fetch the CWA public county helper file (the data behind
// County.html, no API key): var W50_County = { '67': { Title,
// Content:[...], DataTime }, ... }. Condition/temps/rain chance
// live inside the Content[0] sentence, so they are scanned out of
// the text. TLS certificate validation is skipped, same as the
// lyrics fetch (no root CA store on device). The file is ~30KB;
// stream it and keep only this county's entry.
static bool fetchWeather() {
  uint8_t county =
      cfg.weatherCounty < kCountyCount ? cfg.weatherCounty : 13;
  String marker = String("'") + kCounties[county].cid + "':";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(6000);
  http.setUserAgent("Aiixi-clip/1.0 (M5StickC Plus2 DIY display)");
  static const char* kHeaders[] = {"Transfer-Encoding", "Content-Length"};
  http.collectHeaders(kHeaders, 2);
  if (!http.begin(client,
                  "https://www.cwa.gov.tw/Data/js/fcst/W50_Data.js")) {
    weatherError = "連線失敗";
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("weather: HTTP %d\n", code);
    weatherError = "抓取失敗 (" + String(code) + ")";
    http.end();
    return false;
  }
  bool chunked = http.header("Transfer-Encoding").indexOf("chunked") >= 0;
  HttpBodyStream body(http.getStreamPtr(), chunked, http.getSize());
  String entry;
  entry.reserve(3072);
  int matched = 0;
  int c;
  while ((c = body.read()) >= 0) {
    if (entry.length() == 0) {
      if (c == marker[matched]) {
        if (++matched == (int)marker.length()) entry = marker;
      } else {
        matched = c == marker[0] ? 1 : 0;
      }
    } else {
      entry += (char)c;
      if (entry.length() >= 3072) break;
      // Entry ends at the next county key; DataTime is last field.
      if (entry.indexOf("DataTime") > 0 &&
          entry.indexOf("}", entry.indexOf("DataTime")) > 0)
        break;
    }
  }
  http.end();
  if (entry.length() == 0) {
    Serial.println("weather: county entry not found");
    weatherError = "解析失敗";
    return false;
  }
  // Real format: 'Title':'...','Content':['...',...],
  // 'DataTime':'12/13 17:58' -- colon sits OUTSIDE the quotes,
  // and Content's array bracket/newlines sit between colon and
  // first sentence. Match 'Key', then colon, then next quoted
  // string, tolerating any spacing/brackets in between.
  auto quotedAfter = [&](const char* key) -> String {
    String pat = String("'") + key + "'";
    int p = entry.indexOf(pat);
    if (p < 0) return "";
    int colon = entry.indexOf(':', p + pat.length());
    if (colon < 0) return "";
    int q1 = entry.indexOf('\'', colon + 1);
    if (q1 < 0) return "";
    int q2 = entry.indexOf('\'', q1 + 1);
    if (q2 < 0) return "";
    return entry.substring(q1 + 1, q2);
  };
  String title = quotedAfter("Title");
  String sentence = quotedAfter("Content");
  String dataTime = quotedAfter("DataTime");
  if (title.isEmpty() && sentence.isEmpty()) {
    Serial.println("weather: empty entry");
    weatherError = "解析失敗";
    return false;
  }
  int tmin = -1, tmax = -1, pop = -1;
  int tp = sentence.indexOf("氣溫");
  if (tp < 0) tp = sentence.indexOf("溫度");
  if (tp >= 0) {
    tmin = scanInt(sentence, tp, 30);
    int zp = sentence.indexOf("至", tp);
    if (zp >= 0) tmax = scanInt(sentence, zp, 15);
  }
  int pp = sentence.indexOf("降雨機率");
  if (pp >= 0) pop = scanInt(sentence, pp, 30);
  weatherCache.ok = true;
  weatherCache.county = county;
  weatherCache.condition = title.length() ? title : sentence;
  weatherCache.tempMin = tmin >= 0 ? tmin : 0;
  weatherCache.tempMax = tmax >= 0 ? tmax : weatherCache.tempMin;
  weatherCache.rainChance = pop;
  weatherCache.period =
      dataTime.length() ? "氣象署 " + dataTime : String("");
  weatherCache.fetchedAt = clockValid() ? time(nullptr) : 0;
  saveWeatherCache();
  Serial.printf("weather: %s %d-%dC pop %d (%s)\n",
                kCounties[county].name, weatherCache.tempMin,
                weatherCache.tempMax, pop, dataTime.c_str());
  return true;
}

static void openClockSubPage(int page) {
  clockSubPage = page;
  subPageDirty = true;
  lastTotpSecond = -1;
  if (page == 2) {
    loadWeatherCache();
    // Refresh on entry when the cache is missing, for another
    // county, or older than 30 minutes.
    bool stale = !weatherCache.ok ||
                 weatherCache.county != cfg.weatherCounty ||
                 !clockValid() || weatherCache.fetchedAt <= 0 ||
                 time(nullptr) - weatherCache.fetchedAt > 30 * 60;
    if (stale && !cfg.wifiOff && WiFi.status() == WL_CONNECTED) {
      weatherRefreshRequested = true;
    }
  }
}

static void clockSubPageLoop() {
  if (clockSubPage == 1) {
    int second = clockValid() ? (int)time(nullptr) : -1;
    if (subPageDirty || second != lastTotpSecond) {
      subPageDirty = false;
      drawTotpPage();
    }
    return;
  }
  // Weather page.
  if (weatherRefreshRequested) {
    weatherRefreshRequested = false;
    if (cfg.wifiOff || WiFi.status() != WL_CONNECTED) {
      weatherError = cfg.wifiOff ? "WiFi 已關閉" : "WiFi 未連線";
    } else {
      drawStatus("天氣更新中…", kCounties[cfg.weatherCounty].name);
      if (fetchWeather()) {
        weatherError = "";
      } else if (!weatherError.length()) {
        weatherError = "抓取失敗";
      }
    }
    subPageDirty = true;
  }
  if (subPageDirty) {
    subPageDirty = false;
    drawWeatherPage();
  }
}

// ---------------------------------------------------------------- web UI

static String htmlEscape(const String& s) {
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

// Keep only a safe basename for uploads.
static String sanitizeFilename(String name) {
  int slash = max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
  if (slash >= 0) name = name.substring(slash + 1);
  String out;
  for (size_t i = 0; i < name.length(); i++) {
    char c = name[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_') {
      out += c;
    } else {
      out += '_';
    }
  }
  return out;
}

// HTTP Basic Auth for the whole WebUI when a password is set
// (username "admin"). Empty password = no auth, so a fresh device
// can never lock its owner out.
static bool requireAuth() {
  if (cfg.webPassword.isEmpty()) return true;
  if (server.authenticate("admin", cfg.webPassword.c_str())) return true;
  server.requestAuthentication(BASIC_AUTH, "Aiixi-clip");
  return false;
}

// Browser-side GIF crop/compress editor (self-contained, no CDN:
// works on the device AP without internet).
static const char GIF_EDITOR_JS[] = R"GIFJS(
// ---- GIF decode (composite to full frames) ----
function lzwDecode(minCode,data){
  var clear=1<<minCode,eoi=clear+1,codeSize=minCode+1,dict=[],out=[];
  function reset(){dict=[];for(var i=0;i<clear;i++)dict.push([i]);dict.push(null);dict.push(null);codeSize=minCode+1;}
  reset();
  var bitPos=0,prev=null;
  function readCode(){
    var bytePos=bitPos>>3;if(bytePos>=data.length)return -1;
    var val=0,bits=0,pos=bitPos;
    while(bits<codeSize){
      var bp=pos>>3;if(bp>=data.length)return -1;
      var take=Math.min(codeSize-bits,8-(pos&7));
      val|=((data[bp]>>(pos&7))&((1<<take)-1))<<bits;
      bits+=take;pos+=take;
    }
    bitPos+=codeSize;return val;
  }
  while(true){
    var code=readCode();if(code<0||code===eoi)break;
    if(code===clear){reset();prev=null;continue;}
    var entry;
    if(dict[code])entry=dict[code];
    else if(prev)entry=prev.concat(prev[0]);
    else break;
    for(var i=0;i<entry.length;i++)out.push(entry[i]);
    if(prev){dict.push(prev.concat(entry[0]));
      if(dict.length===(1<<codeSize)&&codeSize<12)codeSize++;}
    prev=entry;
  }
  return out;
}
function parseGif(buf){
  var u8=new Uint8Array(buf),dv=new DataView(buf),p=0;
  function u16(){var v=dv.getUint16(p,true);p+=2;return v;}
  var sig=String.fromCharCode(u8[0],u8[1],u8[2]);
  if(sig!=='GIF')throw new Error('不是 GIF 檔案');
  p=6;var W=u16(),H=u16(),packed=u8[p++],bgIdx=u8[p++];p++;
  var gct=null;
  if(packed&0x80){var n=3*(1<<((packed&7)+1));gct=u8.slice(p,p+n);p+=n;}
  var bg=[0,0,0];
  if(gct&&bgIdx*3+2<gct.length)bg=[gct[bgIdx*3],gct[bgIdx*3+1],gct[bgIdx*3+2]];
  var canvas=new Uint8ClampedArray(W*H*4);
  for(var i=0;i<W*H;i++){canvas[i*4]=bg[0];canvas[i*4+1]=bg[1];canvas[i*4+2]=bg[2];canvas[i*4+3]=255;}
  var frames=[],gce={delay:10,disposal:0,trans:-1},prev=null,saved=null;
  function skipSub(){while(p<u8.length){var n=u8[p++];if(n===0)break;p+=n;}}
  while(p<u8.length){
    var id=u8[p++];
    if(id===0x3B)break;
    if(id===0x21){
      var label=u8[p++];
      if(label===0xF9){
        p++;var gp=u8[p++],delay=u16(),trans=u8[p++];p++;
        gce={delay:delay,disposal:(gp>>2)&7,trans:(gp&1)?trans:-1};
      }else skipSub();
    }else if(id===0x2C){
      var x=u16(),y=u16(),w=u16(),h=u16(),ip=u8[p++],ct=gct;
      if(ip&0x80){var ln=3*(1<<((ip&7)+1));ct=u8.slice(p,p+ln);p+=ln;}
      var minCode=u8[p++],chunks=[],total=0;
      while(p<u8.length){var n=u8[p++];if(n===0)break;chunks.push(u8.slice(p,p+n));total+=n;p+=n;}
      var data=new Uint8Array(total),off=0;
      chunks.forEach(function(c){data.set(c,off);off+=c.length;});
      var idx=lzwDecode(minCode,data);
      // disposal of previous frame
      if(prev){
        if(prev.disposal===2){
          for(var yy=0;yy<prev.h;yy++)for(var xx=0;xx<prev.w;xx++){
            var o=((prev.y+yy)*W+prev.x+xx)*4;
            canvas[o]=bg[0];canvas[o+1]=bg[1];canvas[o+2]=bg[2];canvas[o+3]=255;}
        }else if(prev.disposal===3&&saved)canvas.set(saved);
      }
      saved=(gce.disposal===3)?canvas.slice():null;
      var interlace=!!(ip&0x40);
      var order=[];
      if(interlace){[0,4,2,1].forEach(function(s,gi){var step=[8,8,4,2][gi];
        for(var r=s;r<h;r+=step)order.push(r);});}
      else for(var r2=0;r2<h;r2++)order.push(r2);
      for(var row=0;row<h;row++){
        var sy=order[row];if(y+sy>=H)continue;
        for(var col=0;col<w;col++){
          if(x+col>=W)continue;
          var ci=idx[row*w+col];
          if(ci===undefined||ci===gce.trans)continue;
          var o2=((y+sy)*W+x+col)*4;
          canvas[o2]=ct[ci*3];canvas[o2+1]=ct[ci*3+1];canvas[o2+2]=ct[ci*3+2];canvas[o2+3]=255;
        }
      }
      var dly=gce.delay<2?10:gce.delay; // match browser clamp
      frames.push({data:canvas.slice(),delay:dly});
      prev={x:x,y:y,w:w,h:h,disposal:gce.disposal};
      gce={delay:10,disposal:0,trans:-1};
    }else break;
  }
  if(!frames.length)throw new Error('GIF 沒有可解碼的幀');
  return {width:W,height:H,frames:frames};
}
// ---- median-cut quantization ----
function buildPalette(samples,maxColors){
  var boxes=[samples];
  function range(box){
    var mn=[255,255,255],mx=[0,0,0];
    box.forEach(function(px){for(var c=0;c<3;c++){
      if(px[c]<mn[c])mn[c]=px[c];if(px[c]>mx[c])mx[c]=px[c];}});
    var r=[mx[0]-mn[0],mx[1]-mn[1],mx[2]-mn[2]];
    var ch=r.indexOf(Math.max(r[0],r[1],r[2]));
    return {ch:ch,span:r[ch]};
  }
  while(boxes.length<maxColors){
    var bi=-1,br=null;
    boxes.forEach(function(box,i){if(box.length<2)return;
      var r=range(box);if(!br||r.span>br.span){br=r;bi=i;}});
    if(bi<0||br.span===0)break;
    var box=boxes.splice(bi,1)[0],ch=br.ch;
    box.sort(function(a,b){return a[ch]-b[ch];});
    var mid=box.length>>1;
    boxes.push(box.slice(0,mid),box.slice(mid));
  }
  return boxes.map(function(box){
    var s=[0,0,0];box.forEach(function(px){s[0]+=px[0];s[1]+=px[1];s[2]+=px[2];});
    return [Math.round(s[0]/box.length),Math.round(s[1]/box.length),Math.round(s[2]/box.length)];
  });
}
function makeMapper(palette){
  var cache=new Map();
  return function(r,g,b){
    var key=((r>>3)<<10)|((g>>3)<<5)|(b>>3);
    var hit=cache.get(key);if(hit!==undefined)return hit;
    var best=0,bd=1e18;
    for(var i=0;i<palette.length;i++){
      var dr=r-palette[i][0],dg=g-palette[i][1],db=b-palette[i][2];
      var d=dr*dr*3+dg*dg*4+db*db*2;
      if(d<bd){bd=d;best=i;}
    }
    cache.set(key,best);return best;
  };
}
// ---- GIF encode ----
function lzwEncode(minCode,indices){
  var clear=1<<minCode,eoi=clear+1,codeSize=minCode+1,next=eoi+1;
  var dict=new Map(),out=[],cur=0,curBits=0;
  function emit(code){
    cur|=code<<curBits;curBits+=codeSize;
    while(curBits>=8){out.push(cur&255);cur>>=8;curBits-=8;}
  }
  emit(clear);
  var prefix=indices[0];
  for(var i=1;i<indices.length;i++){
    var k=indices[i],key=(prefix<<8)|k;
    if(dict.has(key)){prefix=dict.get(key);continue;}
    emit(prefix);
    if(next<4096){
      dict.set(key,next++);
      if(next-1===(1<<codeSize)&&codeSize<12)codeSize++;
    }else{
      emit(clear);dict.clear();codeSize=minCode+1;next=eoi+1;
    }
    prefix=k;
  }
  emit(prefix);emit(eoi);
  if(curBits>0)out.push(cur&255);
  return out;
}
function encodeGif(width,height,frames,palette){
  // frames: [{indices:Uint8Array,delay:cs}]
  var palSize=2;while(palSize<palette.length)palSize*=2;
  var bits=Math.max(1,Math.round(Math.log2(palSize)));
  var bytes=[];
  function push(){for(var i=0;i<arguments.length;i++)bytes.push(arguments[i]&255);}
  function push16(v){push(v&255,(v>>8)&255);}
  'GIF89a'.split('').forEach(function(c){push(c.charCodeAt(0));});
  push16(width);push16(height);
  push(0x80|(bits-1)<<4|(bits-1),0,0);
  for(var i=0;i<palSize;i++){
    var c=palette[i]||[0,0,0];push(c[0],c[1],c[2]);
  }
  // NETSCAPE2.0 loop forever
  push(0x21,0xFF,11);
  'NETSCAPE2.0'.split('').forEach(function(c){push(c.charCodeAt(0));});
  push(3,1,0,0,0);
  var minCode=Math.max(2,bits);
  frames.forEach(function(fr){
    push(0x21,0xF9,4,0);push16(fr.delay);push(0,0);
    push(0x2C);push16(0);push16(0);push16(width);push16(height);push(0);
    push(minCode);
    var data=lzwEncode(minCode,fr.indices);
    for(var o=0;o<data.length;o+=255){
      var chunk=data.slice(o,o+255);push(chunk.length);
      chunk.forEach(function(b){push(b);});
    }
    push(0);
  });
  push(0x3B);
  return new Blob([new Uint8Array(bytes)],{type:'image/gif'});
}
// ---- editor UI ----
var gifState=null; // {name,width,height,frames,crop:{x,y,w,h}}
var imgState=null; // {name,width,height,bitmap,crop,progressive,srcType}
function curState(){return gifState||imgState;}
var $=function(id){return document.getElementById(id);};
function fmtSize(n){
  if(n<1024)return n+' B';
  if(n<1024*1024)return (n/1024).toFixed(1)+' KB';
  return (n/1024/1024).toFixed(2)+' MB';
}
function uploadBlob(blob,name){
  var bar=$('upbar'),msg=$('upmsg');
  bar.style.display='block';bar.value=0;
  msg.textContent='上傳中… ('+fmtSize(blob.size)+')';
  var fd=new FormData();fd.append('file',blob,name);
  var xhr=new XMLHttpRequest();xhr.open('POST','/upload');
  xhr.upload.onprogress=function(ev){if(ev.lengthComputable){
    var pct=Math.round(ev.loaded*100/ev.total);bar.value=pct;
    msg.textContent='上傳中… '+pct+'%';}};
  xhr.onload=function(){msg.textContent=xhr.status==200?'上傳完成，重新整理中…':'上傳失敗 ('+xhr.status+')';
    if(xhr.status==200)setTimeout(function(){location.reload();},800);};
  xhr.onerror=function(){msg.textContent='上傳失敗，連線中斷';};
  xhr.send(fd);
}
function togglePw(btn){var inp=btn.previousElementSibling;
  var show=inp.type=='password';inp.type=show?'text':'password';
  btn.textContent=show?'隱藏':'顯示';}
$('upform').addEventListener('submit',function(e){
  e.preventDefault();var f=$('upfile');
  if(!f.files.length)return;
  if(imgState&&imgState.progressive&&
     !confirm('這是漸進式 JPEG，裝置無法顯示。確定直接上傳原檔？'))return;
  if(imgState&&imgState.srcType!=='jpeg'&&
     !confirm('裝置只支援 baseline JPEG，直接上傳原檔無法顯示。確定直接上傳？'))return;
  uploadBlob(f.files[0],f.files[0].name);
});
function outHeight(){
  var w=parseInt($('outw').value,10),c=curState().crop;
  return Math.max(1,Math.round(w*c.h/c.w));
}
function refreshEditorInfo(){
  var st=curState();if(!st)return;
  var c=st.crop;
  $('cropinfo').textContent='原圖 '+st.width+'×'+st.height+
    (gifState?'，'+gifState.frames.length+' 幀':'')+
    '；裁切 '+Math.round(c.w)+'×'+Math.round(c.h)+
    ' → 輸出 '+$('outw').value+'×'+outHeight();
  var box=$('cropbox');
  box.style.left=(c.x/st.width*100)+'%';
  box.style.top=(c.y/st.height*100)+'%';
  box.style.width=(c.w/st.width*100)+'%';
  box.style.height=(c.h/st.height*100)+'%';
}
// ---- shared encode/preview pipeline ----
// fps cap: merge frames until accumulated delay reaches interval
function mergeFrames(srcFrames,fpsCap){
  if(!(fpsCap>0))return srcFrames;
  var minMs=1000/fpsCap,acc=0,cur=null,merged=[];
  srcFrames.forEach(function(fr){
    if(!cur){cur={data:fr.data,delay:fr.delay};acc=fr.delay*10;return;}
    if(acc<minMs){cur.delay+=fr.delay;acc+=fr.delay*10;}
    else{merged.push(cur);cur={data:fr.data,delay:fr.delay};acc=fr.delay*10;}
  });
  if(cur)merged.push(cur);
  return merged;
}
function quantizeIndices(data,w,h,palette,map,dither){
  var idx=new Uint8Array(w*h);
  if(dither){
    var buf=new Float32Array(data.length);
    for(var j=0;j<data.length;j++)buf[j]=data[j];
    for(var yy=0;yy<h;yy++)for(var xx=0;xx<w;xx++){
      var o=(yy*w+xx)*4;
      var r=Math.max(0,Math.min(255,buf[o])),
          g=Math.max(0,Math.min(255,buf[o+1])),
          b=Math.max(0,Math.min(255,buf[o+2]));
      var ci=map(r,g,b);idx[yy*w+xx]=ci;
      var er=r-palette[ci][0],eg=g-palette[ci][1],eb=b-palette[ci][2];
      function spread(nx,ny,f){
        if(nx<0||nx>=w||ny>=h)return;
        var no=(ny*w+nx)*4;
        buf[no]+=er*f;buf[no+1]+=eg*f;buf[no+2]+=eb*f;
      }
      spread(xx+1,yy,7/16);spread(xx-1,yy+1,3/16);
      spread(xx,yy+1,5/16);spread(xx+1,yy+1,1/16);
    }
  }else{
    for(var k=0;k<idx.length;k++)
      idx[k]=map(data[k*4],data[k*4+1],data[k*4+2]);
  }
  return idx;
}
function paletteFromScaled(scaled,outW,outH,maxColors){
  var samples=[],stepN=Math.max(1,Math.floor(outW*outH*scaled.length/60000));
  scaled.forEach(function(fr){
    for(var px=0;px<outW*outH;px+=stepN){
      var o=px*4;samples.push([fr.data[o],fr.data[o+1],fr.data[o+2]]);
    }
  });
  return buildPalette(samples,maxColors);
}
// ---- estimated output size ----
// GIF: quantize+LZW the scaled frames (same pipeline as encode) and
// sum exact byte counts, chunked so UI stays alive. Very large GIFs
// sample up to 16 frames and extrapolate (labeled as estimate).
function estimateGifSize(scaled,palette,map,outW,outH,dither,gen){
  var palSize=2;while(palSize<palette.length)palSize*=2;
  var bits=Math.max(1,Math.round(Math.log2(palSize)));
  var minCode=Math.max(2,bits);
  var header=6+7+3*palSize+19+1; // header+LSD+GCT+loop ext+trailer
  var totalPx=scaled.length*outW*outH;
  var exact=totalPx<=6000000;
  var picks=[];
  if(exact){for(var i=0;i<scaled.length;i++)picks.push(i);}
  else{
    var n=Math.min(16,scaled.length);
    for(var k=0;k<n;k++)picks.push(Math.floor(k*scaled.length/n));
  }
  $('estsize').textContent='預估輸出大小：計算中…';
  var sum=0,j=0;
  function step(){
    if(gen!==pvGen)return;
    var end=Math.min(picks.length,j+2);
    for(;j<end;j++){
      var idx=quantizeIndices(scaled[picks[j]].data,outW,outH,palette,map,dither);
      var dataLen=lzwEncode(minCode,idx).length;
      // GCE(8)+image descriptor(10)+minCode(1)+sub-blocks+terminator
      sum+=8+10+1+dataLen+Math.ceil(dataLen/255)+1;
    }
    if(j<picks.length){setTimeout(step,0);return;}
    var total=exact?header+sum
      :Math.round(header+sum/picks.length*scaled.length);
    $('estsize').textContent='預估輸出大小：'+(exact?'':'約 ')+
      fmtSize(total)+(exact?'':'（抽樣估算）');
  }
  step();
}
// JPEG: actually encode cropped canvas (cheap) for exact size.
var jpgEstGen=0,jpgEstTimer=null;
function estimateJpegSize(){
  if(!imgState)return;
  var gen=++jpgEstGen;
  if(jpgEstTimer)clearTimeout(jpgEstTimer);
  $('estsize').textContent='預估輸出大小：計算中…';
  jpgEstTimer=setTimeout(function(){
    if(gen!==jpgEstGen||!imgState)return;
    var outW=parseInt($('outw').value,10),outH=outHeight(),c=imgState.crop;
    var quality=parseInt($('jpgquality').value,10)/100;
    var cv=document.createElement('canvas');cv.width=outW;cv.height=outH;
    var ctx=cv.getContext('2d');
    ctx.fillStyle='#000';ctx.fillRect(0,0,outW,outH);
    ctx.imageSmoothingQuality='high';
    ctx.drawImage(imgState.bitmap,c.x,c.y,c.w,c.h,0,0,outW,outH);
    cv.toBlob(function(blob){
      if(gen!==jpgEstGen||!blob)return;
      $('estsize').textContent='預估輸出大小：'+fmtSize(blob.size);
    },'image/jpeg',quality);
  },250);
}
// ---- realtime preview: same pipeline as encode ----
// merged (fps cap) -> palette sampled from cropped/scaled output ->
// quantized frames at preview resolution (backing width follows the
// output width so pixelation is visible), crop overlay unchanged.
var previewTimer=null,pvGen=0,pvDebounce=null;
function stopPreview(){
  if(previewTimer){clearTimeout(previewTimer);previewTimer=null;}
  if(pvDebounce){clearTimeout(pvDebounce);pvDebounce=null;}
  if(jpgEstTimer){clearTimeout(jpgEstTimer);jpgEstTimer=null;}
  pvGen++;jpgEstGen++;
}
function schedulePreviewRebuild(){
  if(imgState){drawImgPreview();return;}
  if(!gifState)return;
  if(pvDebounce)clearTimeout(pvDebounce);
  pvDebounce=setTimeout(rebuildPreview,250);
}
function startPreview(){if(imgState)drawImgPreview();else rebuildPreview();}
function rebuildPreview(){
  if(!gifState)return;
  var gen=++pvGen;
  var outW=parseInt($('outw').value,10),outH=outHeight();
  var maxColors=parseInt($('colors').value,10);
  var fpsCap=parseInt($('fpscap').value,10);
  var dither=$('dither').checked,c={x:gifState.crop.x,y:gifState.crop.y,
    w:gifState.crop.w,h:gifState.crop.h};
  var W=gifState.width,H=gifState.height;
  var merged=mergeFrames(gifState.frames,fpsCap);
  $('pvmsg').textContent='處理預覽中…';
  // scale+crop merged frames to output size (for palette, as encode)
  var src=document.createElement('canvas');src.width=W;src.height=H;
  var sctx=src.getContext('2d');
  var dst=document.createElement('canvas');dst.width=outW;dst.height=outH;
  var dctx=dst.getContext('2d');dctx.imageSmoothingQuality='high';
  var scaled=[],i=0;
  function stepScale(){
    if(gen!==pvGen)return;
    var end=Math.min(merged.length,i+4);
    for(;i<end;i++){
      sctx.putImageData(new ImageData(merged[i].data,W,H),0,0);
      dctx.drawImage(src,c.x,c.y,c.w,c.h,0,0,outW,outH);
      scaled.push({data:dctx.getImageData(0,0,outW,outH).data,delay:merged[i].delay});
    }
    if(i<merged.length){setTimeout(stepScale,0);return;}
    var palette=paletteFromScaled(scaled,outW,outH,maxColors);
    var map=makeMapper(palette);
    estimateGifSize(scaled,palette,map,outW,outH,dither,gen);
    // preview backing resolution follows output width (pixelation sim)
    var bw=Math.max(120,Math.min(640,Math.round(outW*W/c.w)));
    var bh=Math.max(1,Math.round(bw*H/W));
    var useCache=bw*bh*4*merged.length<=48*1024*1024;
    var pv=document.createElement('canvas');pv.width=bw;pv.height=bh;
    var pctx=pv.getContext('2d');pctx.imageSmoothingQuality='high';
    function quantizePreviewFrame(fr){
      sctx.putImageData(new ImageData(fr.data,W,H),0,0);
      pctx.drawImage(src,0,0,bw,bh);
      var img=pctx.getImageData(0,0,bw,bh);
      var idx=quantizeIndices(img.data,bw,bh,palette,map,dither);
      var out=new Uint8ClampedArray(bw*bh*4);
      for(var k=0;k<idx.length;k++){
        var col=palette[idx[k]],o=k*4;
        out[o]=col[0];out[o+1]=col[1];out[o+2]=col[2];out[o+3]=255;
      }
      return new ImageData(out,bw,bh);
    }
    var cache=useCache?new Array(merged.length):null,j=0;
    function stepQuant(){
      if(gen!==pvGen)return;
      if(useCache){
        var end2=Math.min(merged.length,j+2);
        for(;j<end2;j++)cache[j]=quantizePreviewFrame(merged[j]);
        if(j<merged.length){setTimeout(stepQuant,0);return;}
      }
      play();
    }
    function play(){
      if(gen!==pvGen)return;
      $('pvmsg').textContent='預覽即時套用：'+palette.length+' 色，'+
        merged.length+' 幀'+(fpsCap>0?'（上限 '+fpsCap+' fps）':'')+
        '，輸出 '+outW+'×'+outH;
      var cv=$('preview'),ctx=cv.getContext('2d');
      cv.width=bw;cv.height=bh;
      if(previewTimer)clearTimeout(previewTimer);
      var fi=0;
      function draw(){
        if(gen!==pvGen)return;
        var img=useCache?cache[fi]:quantizePreviewFrame(merged[fi]);
        ctx.putImageData(img,0,0);
        var dly=merged[fi].delay;
        previewTimer=setTimeout(function(){
          fi=(fi+1)%merged.length;draw();
        },Math.max(20,dly*10));
      }
      draw();
    }
    stepQuant();
  }
  stepScale();
}
function defaultCrop(){
  var st=curState(),W=st.width,H=st.height,ratio=240/135,w,h;
  if(W/H>ratio){h=H;w=H*ratio;}else{w=W;h=W/ratio;}
  st.crop={x:(W-w)/2,y:(H-h)/2,w:w,h:h};
}
// ---- still image editor (JPG/PNG/WebP -> baseline JPEG) ----
// Canvas.toBlob('image/jpeg') always emits baseline (SOF0), which is
// what the device decoder (TJpgDec) supports; progressive (SOF2)
// JPEGs from phones/social apps do not display on device.
function isProgressiveJpeg(buf){
  var v=new DataView(buf);
  if(buf.byteLength<4||v.getUint8(0)!==0xFF||v.getUint8(1)!==0xD8)return false;
  var o=2;
  while(o+3<buf.byteLength){
    if(v.getUint8(o)!==0xFF)return false;
    var marker=v.getUint8(o+1);
    while(marker===0xFF&&o+2<buf.byteLength){o++;marker=v.getUint8(o+1);}
    if(marker===0xDA||marker===0xD9)return false; // SOS/EOI: no SOF found
    if(marker>=0xD0&&marker<=0xD7||marker===0x01){o+=2;continue;}
    var len=v.getUint16(o+2);
    if(marker===0xC2)return true;  // SOF2 = progressive
    if(marker===0xC0||marker===0xC1)return false; // baseline/extended
    if(len<2)return false;
    o+=2+len;
  }
  return false;
}
function drawImgPreview(){
  if(!imgState)return;
  var outW=parseInt($('outw').value,10);
  var bw=Math.max(120,Math.min(640,Math.round(outW*imgState.width/imgState.crop.w)));
  var bh=Math.max(1,Math.round(bw*imgState.height/imgState.width));
  var cv=$('preview'),ctx=cv.getContext('2d');
  cv.width=bw;cv.height=bh;
  ctx.fillStyle='#000';ctx.fillRect(0,0,bw,bh);
  ctx.imageSmoothingQuality='high';
  ctx.drawImage(imgState.bitmap,0,0,bw,bh);
  $('pvmsg').textContent='輸出 '+outW+'×'+outHeight()+'，JPEG 品質 '+
    $('jpgquality').value+'（baseline，裝置可顯示）';
  estimateJpegSize();
}
function loadImageFile(f){
  $('upmsg').textContent='載入圖片中…';
  var isJpeg=/\.jpe?g$/i.test(f.name)||f.type==='image/jpeg';
  f.arrayBuffer().then(function(buf){
    var progressive=isJpeg&&isProgressiveJpeg(buf);
    function ready(bmp){
      imgState={name:f.name,width:bmp.width,height:bmp.height,bitmap:bmp,
        crop:null,progressive:progressive,
        srcType:isJpeg?'jpeg':(f.type||'image')};
      defaultCrop();
      $('gifopts').style.display='none';
      $('imgopts').style.display='block';
      $('cropupload').textContent='裁切轉換後上傳';
      $('imgnotice').textContent=progressive?
        '這是漸進式 JPEG，裝置無法顯示，請用「裁切轉換後上傳」。':
        (isJpeg?'轉換後會重新編碼為 baseline JPEG（裝置可顯示），也可裁切縮小。':
          '裝置只支援 baseline JPEG，請用「裁切轉換後上傳」轉換。');
      $('editor').style.display='block';
      $('upmsg').textContent='';
      drawImgPreview();refreshEditorInfo();
    }
    if(window.createImageBitmap){
      createImageBitmap(f,{imageOrientation:'from-image'})
        .then(ready)
        .catch(function(){createImageBitmap(f).then(ready).catch(fail);});
    }else{
      var img=new Image(),url=URL.createObjectURL(f);
      img.onload=function(){URL.revokeObjectURL(url);ready(img);};
      img.onerror=fail;img.src=url;
    }
    function fail(){ $('upmsg').textContent='圖片載入失敗（仍可直接上傳原檔）'; }
  }).catch(function(err){
    $('upmsg').textContent='圖片載入失敗：'+err.message+'（仍可直接上傳原檔）';
  });
}
function processImageAndUpload(){
  if(!imgState)return;
  var outW=parseInt($('outw').value,10),outH=outHeight(),c=imgState.crop;
  var quality=parseInt($('jpgquality').value,10)/100;
  var cv=document.createElement('canvas');cv.width=outW;cv.height=outH;
  var ctx=cv.getContext('2d');
  ctx.fillStyle='#000';ctx.fillRect(0,0,outW,outH); // flatten transparency
  ctx.imageSmoothingQuality='high';
  ctx.drawImage(imgState.bitmap,c.x,c.y,c.w,c.h,0,0,outW,outH);
  var name=imgState.name.replace(/\.[^.]*$/,'')+'.jpg';
  $('upmsg').textContent='轉換中…';
  cv.toBlob(function(blob){
    if(!blob){$('upmsg').textContent='JPEG 轉換失敗';return;}
    $('upmsg').textContent='轉換完成：'+outW+'×'+outH+'，'+
      fmtSize(blob.size)+'，開始上傳…';
    uploadBlob(blob,name);
  },'image/jpeg',quality);
}
$('upfile').addEventListener('change',function(){
  var f=this.files[0];stopPreview();gifState=null;imgState=null;
  $('editor').style.display='none';
  if(!f)return;
  if(!/\.gif$/i.test(f.name)){
    if(/\.(jpe?g|png|webp)$/i.test(f.name)||/^image\//.test(f.type))
      loadImageFile(f);
    return;
  }
  $('upmsg').textContent='解碼 GIF 中…';
  f.arrayBuffer().then(function(buf){
    var g=parseGif(buf);
    var px=g.width*g.height*g.frames.length;
    if(px>120000000)throw new Error('GIF 太大（'+g.width+'×'+g.height+'×'+g.frames.length+' 幀），請改用直接上傳或先縮小');
    gifState={name:f.name,width:g.width,height:g.height,frames:g.frames,crop:null};
    $('gifopts').style.display='block';
    $('imgopts').style.display='none';
    $('cropupload').textContent='裁切壓縮後上傳';
    defaultCrop();
    $('editor').style.display='block';
    $('upmsg').textContent='';
    startPreview();refreshEditorInfo();
  }).catch(function(err){
    $('upmsg').textContent='GIF 解碼失敗：'+err.message+'（仍可直接上傳原檔）';
  });
});
['outw','colors','fpscap','lockratio','dither','jpgquality'].forEach(function(id){
  $(id).addEventListener('input',function(){
    if(id==='lockratio'&&this.checked&&curState()){
      var c=curState().crop,ratio=240/135;
      c.h=c.w/ratio;
      if(c.y+c.h>curState().height){c.h=curState().height-c.y;c.w=c.h*ratio;}
    }
    refreshEditorInfo();
    if(id!=='lockratio')schedulePreviewRebuild();
  });
});
// crop drag: move + 4 corner handles, pointer events (mouse + touch)
(function(){
  var drag=null;
  function toSrc(ev){
    var r=$('preview').getBoundingClientRect();
    return {x:(ev.clientX-r.left)/r.width*curState().width,
            y:(ev.clientY-r.top)/r.height*curState().height};
  }
  function clampCrop(){
    var c=curState().crop,W=curState().width,H=curState().height;
    c.w=Math.max(16,Math.min(c.w,W));c.h=Math.max(16,Math.min(c.h,H));
    c.x=Math.max(0,Math.min(c.x,W-c.w));c.y=Math.max(0,Math.min(c.y,H-c.h));
  }
  $('cropwrap').addEventListener('pointerdown',function(ev){
    if(!curState())return;
    var handle=ev.target.getAttribute('data-h'),st=curState();
    drag={mode:handle||'move',start:toSrc(ev),
          crop:{x:st.crop.x,y:st.crop.y,w:st.crop.w,h:st.crop.h}};
    ev.preventDefault();
  });
  window.addEventListener('pointermove',function(ev){
    if(!drag||!curState())return;
    var p=toSrc(ev),dx=p.x-drag.start.x,dy=p.y-drag.start.y;
    var o=drag.crop,c=curState().crop,lock=$('lockratio').checked,ratio=240/135;
    if(drag.mode==='move'){c.x=o.x+dx;c.y=o.y+dy;}
    else{
      var x1=o.x,y1=o.y,x2=o.x+o.w,y2=o.y+o.h;
      if(drag.mode.indexOf('e')>=0)x2=o.x+o.w+dx;
      if(drag.mode.indexOf('w')>=0)x1=o.x+dx;
      if(drag.mode.indexOf('s')>=0)y2=o.y+o.h+dy;
      if(drag.mode.indexOf('n')>=0)y1=o.y+dy;
      if(lock){
        var w=Math.max(16,x2-x1),h=w/ratio;
        if(drag.mode.indexOf('n')>=0)y1=y2-h;else y2=y1+h;
        if(drag.mode.indexOf('w')>=0)x1=x2-w;else x2=x1+w;
      }
      c.x=Math.min(x1,x2);c.y=Math.min(y1,y2);
      c.w=Math.abs(x2-x1);c.h=Math.abs(y2-y1);
    }
    clampCrop();refreshEditorInfo();schedulePreviewRebuild();
  });
  window.addEventListener('pointerup',function(){drag=null;});
})();
$('cropfull').addEventListener('click',function(){
  var st=curState();if(!st)return;
  st.crop={x:0,y:0,w:st.width,h:st.height};
  $('lockratio').checked=false;refreshEditorInfo();schedulePreviewRebuild();
});
$('crop169').addEventListener('click',function(){
  if(!curState())return;
  $('lockratio').checked=true;defaultCrop();refreshEditorInfo();schedulePreviewRebuild();
});
// ---- rotate source 90 degrees (before crop) ----
// Rotating the source data itself keeps crop/preview/estimate/encode
// pipelines unchanged; crop resets to centered 240:135 afterwards.
function rotateFrameData(data,W,H,dir){ // dir: 1=CW, -1=CCW
  var out=new Uint8ClampedArray(W*H*4);
  for(var y=0;y<H;y++)for(var x=0;x<W;x++){
    var si=(y*W+x)*4,dx,dy;
    if(dir>0){dx=H-1-y;dy=x;}else{dx=y;dy=W-1-x;}
    var di=(dy*H+dx)*4;
    out[di]=data[si];out[di+1]=data[si+1];
    out[di+2]=data[si+2];out[di+3]=data[si+3];
  }
  return out;
}
function rotateSource(dir){
  var st=curState();if(!st)return;
  stopPreview();
  if(imgState){
    var W=imgState.width,H=imgState.height;
    var cv=document.createElement('canvas');cv.width=H;cv.height=W;
    var ctx=cv.getContext('2d');
    if(dir>0){ctx.translate(H,0);ctx.rotate(Math.PI/2);}
    else{ctx.translate(0,W);ctx.rotate(-Math.PI/2);}
    ctx.drawImage(imgState.bitmap,0,0,W,H);
    imgState.bitmap=cv;imgState.width=H;imgState.height=W;
    defaultCrop();refreshEditorInfo();drawImgPreview();
    return;
  }
  var W2=gifState.width,H2=gifState.height,frames=gifState.frames,i=0;
  $('upmsg').textContent='旋轉中… 0/'+frames.length+' 幀';
  function step(){
    var end=Math.min(frames.length,i+4);
    for(;i<end;i++)frames[i].data=rotateFrameData(frames[i].data,W2,H2,dir);
    $('upmsg').textContent='旋轉中… '+i+'/'+frames.length+' 幀';
    if(i<frames.length){setTimeout(step,0);return;}
    gifState.width=H2;gifState.height=W2;
    $('upmsg').textContent='';
    defaultCrop();refreshEditorInfo();startPreview();
  }
  step();
}
$('rotleft').addEventListener('click',function(){rotateSource(-1);});
$('rotright').addEventListener('click',function(){rotateSource(1);});
function processAndUpload(){
  if(imgState){processImageAndUpload();return;}
  if(!gifState)return;
  var msg=$('upmsg'),outW=parseInt($('outw').value,10),outH=outHeight();
  var maxColors=parseInt($('colors').value,10);
  var fpsCap=parseInt($('fpscap').value,10);
  var dither=$('dither').checked,c=gifState.crop;
  var merged=mergeFrames(gifState.frames,fpsCap);
  msg.textContent='處理中… 0/'+merged.length+' 幀';
  // scale+crop each frame to output size (chunked to keep UI alive)
  var src=document.createElement('canvas');
  src.width=gifState.width;src.height=gifState.height;
  var sctx=src.getContext('2d');
  var dst=document.createElement('canvas');dst.width=outW;dst.height=outH;
  var dctx=dst.getContext('2d');dctx.imageSmoothingQuality='high';
  var scaled=[],i=0;
  function step(){
    var end=Math.min(merged.length,i+4);
    for(;i<end;i++){
      sctx.putImageData(new ImageData(merged[i].data,gifState.width,gifState.height),0,0);
      dctx.drawImage(src,c.x,c.y,c.w,c.h,0,0,outW,outH);
      scaled.push({data:dctx.getImageData(0,0,outW,outH).data,delay:merged[i].delay});
    }
    msg.textContent='處理中… '+i+'/'+merged.length+' 幀';
    if(i<merged.length){setTimeout(step,0);return;}
    var palette=paletteFromScaled(scaled,outW,outH,maxColors);
    var map=makeMapper(palette);
    var frames=scaled.map(function(fr){
      return {indices:quantizeIndices(fr.data,outW,outH,palette,map,dither),
              delay:fr.delay};
    });
    var blob=encodeGif(outW,outH,frames,palette);
    msg.textContent='處理完成：'+outW+'×'+outH+'，'+frames.length+' 幀，'+
      fmtSize(blob.size)+'，開始上傳…';
    uploadBlob(blob,gifState.name);
  }
  step();
}
$('cropupload').addEventListener('click',processAndUpload);
)GIFJS";

static void handleRoot() {
  if (!requireAuth()) return;
  refreshMediaList();
  String html;
  html.reserve(4096);
  html += "<!DOCTYPE html><html lang=\"zh-Hant\"><head><meta charset=\"utf-8\">"
          "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
          "<title>Aiixi-clip 設定</title><style>"
          "body{font-family:sans-serif;max-width:560px;margin:24px auto;padding:0 16px}"
          "label{display:block;margin:12px 0 4px}input,select{width:100%;padding:8px;box-sizing:border-box}"
          "fieldset{margin:16px 0;border:1px solid #ccc}"
          "button{margin-top:16px;padding:10px 20px}li{margin:6px 0}"
          ".pw{display:flex;gap:8px}.pw input{flex:1}"
          ".pw button{margin-top:0;padding:8px 12px;white-space:nowrap}"
          ".hdl{position:absolute;width:18px;height:18px;background:#faea4e;border:1px solid #000;box-sizing:border-box}"
          "</style></head><body>";
  html += "<h1>Aiixi-clip 設定</h1>";
  html += "<p>目前模式：" +
          String(cfg.mode == 1 ? "音樂"
                 : cfg.mode == 2 ? "BLE"
                 : cfg.mode == 3 ? "時鐘"
                                 : "GIF / 照片") +
          "（BtnA 短按切換）</p>";
  // WiFi state only - no off switch here (it would lock the user
  // out of this page); the toggle lives in the device menus.
  html += "<p>WiFi 狀態：" +
          String(cfg.wifiOff ? "已關閉（在裝置選單開啟）"
                 : apMode    ? "設定熱點模式"
                 : WiFi.status() == WL_CONNECTED
                     ? "已連線 " + htmlEscape(WiFi.SSID())
                     : "未連線") +
          "</p>";
  html += "<form method=\"POST\" action=\"/save\">";
  html += "<p>WiFi 最多 5 組，依順序嘗試連線，SSID 留空表示不用該組。"
          "類型選「手機熱點」時，media_control 改連手機本身（熱點 gateway）；"
          "選「一般」時用下方 media_control 位址。熱點需支援 2.4GHz。</p>";
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    String n = String(i);
    html += "<fieldset><legend>WiFi #" + String(i + 1) + "</legend>";
    html += "<label>名稱 (SSID)</label><input name=\"ssid_" + n +
            "\" value=\"" + htmlEscape(cfg.wifi[i].ssid) + "\">";
    html += "<label>密碼</label><div class=\"pw\"><input name=\"pass_" + n +
            "\" type=\"password\" value=\"" +
            htmlEscape(cfg.wifi[i].pass) +
            "\"><button type=\"button\" onclick=\"togglePw(this)\">顯示</button></div>";
    html += "<label>類型</label><select name=\"type_" + n + "\">";
    html += String("<option value=\"0\"") +
            (cfg.wifi[i].hotspot ? "" : " selected") + ">一般（家裡等）</option>";
    html += String("<option value=\"1\"") +
            (cfg.wifi[i].hotspot ? " selected" : "") + ">手機熱點</option>";
    html += "</select></fieldset>";
  }
  html += "<label>media_control 位址</label><input name=\"media_url\" value=\"" + htmlEscape(cfg.mediaUrl) + "\">";
  html += "<label>media_control 金鑰（選填）</label><div class=\"pw\">"
          "<input name=\"media_key\" type=\"password\" value=\"" +
          htmlEscape(cfg.mediaKey) +
          "\"><button type=\"button\" onclick=\"togglePw(this)\">顯示</button></div>";
  html += "<label>亮度 %（10-100，每 10% 一檔）</label><input name=\"brightness\" type=\"number\" min=\"10\" max=\"100\" step=\"10\" value=\"" + String(brightnessPct()) + "\">";
  html += "<label>熄屏時間（無操作後自動熄屏，按任意鍵喚醒）</label>"
          "<select name=\"screen_timeout\">";
  {
    static const uint16_t kTimeouts[] = {0, 30, 60, 180, 300};
    static const char* kTimeoutNames[] = {"關（預設）", "30 秒", "1 分鐘",
                                          "3 分鐘", "5 分鐘"};
    for (int i = 0; i < 5; i++) {
      html += String("<option value=\"") + String(kTimeouts[i]) + "\"" +
              (cfg.screenTimeoutSec == kTimeouts[i] ? " selected" : "") +
              ">" + kTimeoutNames[i] + "</option>";
    }
  }
  html += "</select>";
  html += "<label>螢幕方向</label><select name=\"rotation\">";
  html += String("<option value=\"1\"") +
          (cfg.rotation == 3 ? "" : " selected") + ">正常</option>";
  html += String("<option value=\"3\"") +
          (cfg.rotation == 3 ? " selected" : "") + ">翻轉 180°</option>";
  html += "</select>";
  html += "<label>天氣縣市（時鐘選單「天氣」，資料來源中央氣象署）</label>"
          "<select name=\"weather_county\">";
  for (int i = 0; i < kCountyCount; i++) {
    html += String("<option value=\"") + String(i) + "\"" +
            (cfg.weatherCounty == i ? " selected" : "") + ">" +
            kCounties[i].name + "</option>";
  }
  html += "</select>";
  html += "<label>WebUI 密碼（留空 = 不設密碼；帳號固定 admin）</label>"
          "<div class=\"pw\"><input name=\"web_pass\" type=\"password\" value=\"" +
          htmlEscape(cfg.webPassword) +
          "\"><button type=\"button\" onclick=\"togglePw(this)\">顯示</button></div>";
  html += "<button type=\"submit\">儲存並重新開機</button></form>";
  html += "<h2>裝置時間</h2><p>目前時間：" +
          (clockValid() ? clockLabel() + "（台灣時間）"
                        : String("尚未同步")) +
          "。連上 WiFi 後會以 NTP 自動同步；離線或設定熱點時可手動設定，"
          "之後連上網路 NTP 會覆寫。時間會寫入硬體 RTC（BM8563），"
          "電池有電時關機也保留，開機立即有時間。</p>"
          "<form method=\"POST\" action=\"/time\">"
          "<label>手動設定時間</label>"
          "<input name=\"datetime\" type=\"datetime-local\" step=\"1\">"
          "<button type=\"button\" onclick=\"fillNow(this)\">帶入瀏覽器時間</button> "
          "<button type=\"submit\">設定時間</button></form>"
          "<script>function fillNow(b){var d=new Date();"
          "d.setMinutes(d.getMinutes()-d.getTimezoneOffset());"
          "b.form.datetime.value=d.toISOString().slice(0,19);}</script>";
  // TOTP management: labels only, secrets are never echoed back.
  html += "<h2>TOTP 驗證碼</h2>"
          "<p>時鐘選單「TOTP」顯示 6 位驗證碼（30 秒更新），最多 5 組。"
          "金鑰只存在裝置 NVS（明文），裝置遺失等於驗證碼外洩；"
          "清除裝置前請先自行備份金鑰。</p><ul>";
  if (totpCount == 0) html += "<li>（尚未設定）</li>";
  for (int i = 0; i < totpCount; i++) {
    html += "<li>" + htmlEscape(totpEntries[i].label) +
            "（已設定） <a href=\"/totp/delete?i=" + String(i) +
            "\">刪除</a></li>";
  }
  html += "</ul>";
  if (totpCount < MAX_TOTP) {
    html += "<form method=\"POST\" action=\"/totp/add\">"
            "<label>名稱</label><input name=\"totp_label\">"
            "<label>金鑰（base32）</label><div class=\"pw\">"
            "<input name=\"totp_secret\" type=\"password\">"
            "<button type=\"button\" onclick=\"togglePw(this)\">顯示</button></div>"
            "<button type=\"submit\">新增 TOTP</button></form>";
  }
  html += "<h2>上傳 GIF / 照片</h2>"
          "<form id=\"upform\" method=\"POST\" action=\"/upload\" enctype=\"multipart/form-data\">"
          "<input type=\"file\" id=\"upfile\" name=\"file\" accept=\".gif,.jpg,.jpeg,.png,.webp\">"
          "<button type=\"submit\">直接上傳原檔</button></form>"
          "<div id=\"editor\" style=\"display:none\">"
          "<p id=\"cropinfo\"></p><p id=\"pvmsg\"></p><p id=\"estsize\"></p>"
          "<div id=\"cropwrap\" style=\"position:relative;line-height:0;touch-action:none\">"
          "<canvas id=\"preview\" style=\"width:100%;background:#000;image-rendering:pixelated\"></canvas>"
          "<div id=\"cropbox\" style=\"position:absolute;border:2px solid #faea4e;box-sizing:border-box;cursor:move\">"
          "<span class=\"hdl\" data-h=\"nw\" style=\"left:-9px;top:-9px;cursor:nwse-resize\"></span>"
          "<span class=\"hdl\" data-h=\"ne\" style=\"right:-9px;top:-9px;cursor:nesw-resize\"></span>"
          "<span class=\"hdl\" data-h=\"sw\" style=\"left:-9px;bottom:-9px;cursor:nesw-resize\"></span>"
          "<span class=\"hdl\" data-h=\"se\" style=\"right:-9px;bottom:-9px;cursor:nwse-resize\"></span>"
          "</div></div>"
          "<label>輸出寬度 (120-240)</label>"
          "<input type=\"range\" id=\"outw\" min=\"120\" max=\"240\" step=\"8\" value=\"240\">"
          "<div id=\"imgopts\" style=\"display:none\">"
          "<p id=\"imgnotice\"></p>"
          "<label>JPEG 品質 (50-95)</label>"
          "<input type=\"range\" id=\"jpgquality\" min=\"50\" max=\"95\" step=\"1\" value=\"85\">"
          "</div>"
          "<div id=\"gifopts\">"
          "<label>顏色數</label><select id=\"colors\">"
          "<option value=\"256\">256（畫質最好）</option>"
          "<option value=\"128\" selected>128</option>"
          "<option value=\"64\">64</option><option value=\"32\">32（最小）</option></select>"
          "<label>幀率上限</label><select id=\"fpscap\">"
          "<option value=\"0\">原幀率</option><option value=\"30\">30 fps</option>"
          "<option value=\"20\" selected>20 fps</option><option value=\"15\">15 fps</option>"
          "<option value=\"10\">10 fps</option></select>"
          "<label><input type=\"checkbox\" id=\"dither\" style=\"width:auto\"> 抖動（漸層較平滑，檔案較大）</label>"
          "</div>"
          "<label><input type=\"checkbox\" id=\"lockratio\" checked style=\"width:auto\"> 鎖定 240:135 比例</label>"
          "<button type=\"button\" id=\"rotleft\">左轉 90°</button> "
          "<button type=\"button\" id=\"rotright\">右轉 90°</button> "
          "<button type=\"button\" id=\"crop169\">置中 240:135 裁切</button> "
          "<button type=\"button\" id=\"cropfull\">全圖（不裁切）</button> "
          "<button type=\"button\" id=\"cropupload\">裁切壓縮後上傳</button>"
          "</div>"
          "<progress id=\"upbar\" value=\"0\" max=\"100\" style=\"width:100%;display:none\"></progress>"
          "<p id=\"upmsg\"></p>"
          "<script>";
  html += GIF_EDITOR_JS;
  html += "</script>";
  html += "<h2>媒體檔案</h2><ul>";
  if (mediaFiles.empty()) html += "<li>（沒有檔案）</li>";
  for (auto& name : mediaFiles) {
    File f = LittleFS.open(String(MEDIA_DIR) + "/" + name, "r");
    size_t sz = f ? f.size() : 0;
    if (f) f.close();
    char szBuf[24];
    if (sz < 1024) {
      snprintf(szBuf, sizeof(szBuf), "%u B", (unsigned)sz);
    } else if (sz < 1024 * 1024) {
      snprintf(szBuf, sizeof(szBuf), "%.1f KB", sz / 1024.0);
    } else {
      snprintf(szBuf, sizeof(szBuf), "%.2f MB", sz / 1024.0 / 1024.0);
    }
    html += "<li>" + htmlEscape(name) + " (" + szBuf + ")" +
            " <a href=\"/delete?name=" + urlEncode(name) + "\">刪除</a></li>";
  }
  html += "</ul>";
  html += "<p>LittleFS 已用 " + String(LittleFS.usedBytes() / 1024) + " / " +
          String(LittleFS.totalBytes() / 1024) + " KB</p>";
  html += "</body></html>";
  server.send(200, "text/html; charset=utf-8", html);
}

static void handleSave() {
  if (!requireAuth()) return;
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    String n = String(i);
    cfg.wifi[i].ssid = server.arg("ssid_" + n);
    cfg.wifi[i].pass = server.arg("pass_" + n);
    cfg.wifi[i].hotspot = server.arg("type_" + n) == "1";
  }
  cfg.webPassword = server.arg("web_pass");
  cfg.mediaUrl = server.arg("media_url");
  while (cfg.mediaUrl.endsWith("/")) cfg.mediaUrl.remove(cfg.mediaUrl.length() - 1);
  cfg.mediaKey = server.arg("media_key");
  int b = server.arg("brightness").toInt();
  if (b >= 10 && b <= 100) setBrightnessPct(((b + 5) / 10) * 10);
  {
    int t = server.arg("screen_timeout").toInt();
    cfg.screenTimeoutSec =
        (t == 30 || t == 60 || t == 180 || t == 300) ? t : 0;
  }
  cfg.rotation = server.arg("rotation") == "3" ? 3 : 1;
  {
    int c = server.arg("weather_county").toInt();
    if (c >= 0 && c < kCountyCount) cfg.weatherCounty = (uint8_t)c;
  }
  saveConfig();
  server.send(200, "text/html; charset=utf-8",
              "<meta charset=\"utf-8\"><p>已儲存，重新開機中…</p>");
  delay(500);
  ESP.restart();
}

static File uploadFile;
static String uploadName;
static uint32_t uploadShownAt = 0;
static bool uploadRejected = false;
static void handleUploadData() {
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    uploadRejected = !cfg.webPassword.isEmpty() &&
                     !server.authenticate("admin", cfg.webPassword.c_str());
    if (uploadRejected) return;
    uploadActive = true;
    closeGif();
    uploadName = sanitizeFilename(up.filename);
    if (uploadName.length() &&
        (hasExt(uploadName, ".gif") || hasExt(uploadName, ".jpg") ||
         hasExt(uploadName, ".jpeg"))) {
      uploadFile = LittleFS.open(String(MEDIA_DIR) + "/" + uploadName, "w");
    }
    drawStatus("上傳中…", uploadName);
    uploadShownAt = millis();
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (uploadRejected) return;
    if (uploadFile) uploadFile.write(up.buf, up.currentSize);
    if (millis() - uploadShownAt > 500) {
      uploadShownAt = millis();
      drawStatus("上傳中…",
                 uploadName + "\n" + String(up.totalSize / 1024) + " KB");
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (uploadRejected) return;
    if (uploadFile) uploadFile.close();
    uploadActive = false;
    mediaDirty = true;
    musicDirty = true;
    drawStatus("上傳完成", uploadName);
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    if (uploadRejected) return;
    if (uploadFile) uploadFile.close();
    if (uploadName.length()) {
      LittleFS.remove(String(MEDIA_DIR) + "/" + uploadName);
    }
    uploadActive = false;
    mediaDirty = true;
    musicDirty = true;
  }
}

// Manual clock set from the WebUI (offline/AP use). The value is
// local Taiwan time from a datetime-local input; NTP overwrites it
// once the device is back online.
static void handleSetTime() {
  if (!requireAuth()) return;
  String v = server.arg("datetime");
  int year, mon, day, hour, min, sec = 0;
  int n = sscanf(v.c_str(), "%d-%d-%dT%d:%d:%d", &year, &mon, &day,
                 &hour, &min, &sec);
  bool ok = n >= 5 && year >= 2024 && year <= 2100 && mon >= 1 &&
            mon <= 12 && day >= 1 && day <= 31 && hour >= 0 &&
            hour <= 23 && min >= 0 && min <= 59 && sec >= 0 && sec <= 59;
  if (ok) {
    struct tm tmv = {};
    tmv.tm_year = year - 1900;
    tmv.tm_mon = mon - 1;
    tmv.tm_mday = day;
    tmv.tm_hour = hour;
    tmv.tm_min = min;
    tmv.tm_sec = sec;
    tmv.tm_isdst = -1;
    time_t epoch = mktime(&tmv);
    // Reject normalised dates (e.g. Feb 30 rolling into March).
    ok = epoch > 0 && tmv.tm_year == year - 1900 &&
         tmv.tm_mon == mon - 1 && tmv.tm_mday == day;
    if (ok) {
      struct timeval tv = {epoch, 0};
      settimeofday(&tv, nullptr);
      Serial.printf("clock: manually set %04d-%02d-%02d %02d:%02d:%02d\n",
                    year, mon, day, hour, min, sec);
      writeRtc();
    }
  }
  if (!ok) {
    server.send(400, "text/html; charset=utf-8",
                "<meta charset=\"utf-8\"><p>時間格式不正確。</p>"
                "<p><a href=\"/\">回設定頁</a></p>");
    return;
  }
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

// TOTP add/delete. The secret is validated (base32, >= 8 bytes
// decoded) and stored normalised; it is never sent back to the
// browser - the settings page lists labels + 已設定 only.
static void handleTotpAdd() {
  if (!requireAuth()) return;
  String label = server.arg("totp_label");
  label.trim();
  String secret = normalizeTotpSecret(server.arg("totp_secret"));
  if (label.isEmpty() || secret.isEmpty() || totpCount >= MAX_TOTP) {
    server.send(400, "text/html; charset=utf-8",
                "<meta charset=\"utf-8\"><p>名稱或金鑰格式不正確"
                "（金鑰需為 base32），或已達 5 組上限。</p>"
                "<p><a href=\"/\">回設定頁</a></p>");
    return;
  }
  totpEntries[totpCount].label = label;
  totpEntries[totpCount].secret = secret;
  totpCount++;
  saveTotpEntries();
  Serial.printf("totp: added account (%d total)\n", totpCount);
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

static void handleTotpDelete() {
  if (!requireAuth()) return;
  int i = server.arg("i").toInt();
  if (i >= 0 && i < totpCount) {
    for (int j = i; j + 1 < totpCount; j++) totpEntries[j] = totpEntries[j + 1];
    totpCount--;
    totpEntries[totpCount].label = "";
    totpEntries[totpCount].secret = "";
    saveTotpEntries();
    Serial.printf("totp: deleted account (%d left)\n", totpCount);
  }
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

static void handleDelete() {
  if (!requireAuth()) return;
  String name = sanitizeFilename(server.arg("name"));
  if (name.length()) LittleFS.remove(String(MEDIA_DIR) + "/" + name);
  mediaDirty = true;
  server.sendHeader("Location", "/");
  server.send(303, "text/plain", "");
}

// Only call once the network stack exists (STA attempt or AP):
// socket() before WiFi low-level init asserts in lwIP and reboot-
// loops the device. That was the wifiOff boot loop: setup skipped
// connectSta, then unconditionally started the WebServer.
static void startWebServer() {
  if (serverStarted) return;
  serverStarted = true;
  Serial.println("web: server started");
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/upload", HTTP_POST,
            []() {
              if (!requireAuth()) return;
              server.send(200, "text/plain", "ok");
            },
            handleUploadData);
  server.on("/delete", HTTP_GET, handleDelete);
  server.on("/time", HTTP_POST, handleSetTime);
  server.on("/totp/add", HTTP_POST, handleTotpAdd);
  server.on("/totp/delete", HTTP_GET, handleTotpDelete);
  server.onNotFound([]() {
    if (!requireAuth()) return;
    server.sendHeader("Location", "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

// ---------------------------------------------------------------- network

// mDNS: reachable as aiixi-clip.local on the LAN / hotspot.
static void startMdns() {
  MDNS.end();
  if (MDNS.begin("aiixi-clip")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("mdns: aiixi-clip.local");
  } else {
    Serial.println("mdns: begin failed");
  }
}

static bool tryConnectProfile(int profile, uint32_t timeoutMs) {
  if (profile < 0 || profile >= MAX_WIFI_PROFILES) return false;
  const String& ssid = cfg.wifi[profile].ssid;
  const String& pass = cfg.wifi[profile].pass;
  if (ssid.isEmpty()) return false;
  Serial.printf("wifi: trying profile %d (%s)\n", profile, ssid.c_str());
  WiFi.disconnect();
  WiFi.setHostname("aiixi-clip");
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
  }
  if (WiFi.status() != WL_CONNECTED) return false;
  connectedProfile = profile;
  Serial.printf("wifi: connected profile %d (%s), IP %s, media %s\n",
                profile, WiFi.SSID().c_str(),
                WiFi.localIP().toString().c_str(),
                effectiveMediaUrl().c_str());
  startMdns();
  startNtp();
  return true;
}

static bool connectSta() {
  bool any = false;
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    if (cfg.wifi[i].ssid.length()) any = true;
  }
  if (!any) return false;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(true);  // modem sleep: poll payload is tiny now (artwork=0)
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    if (tryConnectProfile(i, 15000)) return true;
  }
  connectedProfile = -1;
  return false;
}

// Runtime reconnect: if WiFi drops (left home, hotspot toggled),
// cycle through the configured profiles without blocking the loop.
static void wifiReconnectLoop() {
  if (apMode || cfg.wifiOff) return;
  static uint32_t lastAttemptAt = 0;
  static int nextProfile = 0;
  if (WiFi.status() == WL_CONNECTED) {
    // Keep connectedProfile in sync (e.g. ESP32 auto-reconnected).
    int profile = -1;
    for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
      if (cfg.wifi[i].ssid.length() && WiFi.SSID() == cfg.wifi[i].ssid) {
        profile = i;
        break;
      }
    }
    if (profile != connectedProfile) {
      connectedProfile = profile;
      Serial.printf("wifi: connected profile %d (%s), IP %s, media %s\n",
                    profile, WiFi.SSID().c_str(),
                    WiFi.localIP().toString().c_str(),
                    effectiveMediaUrl().c_str());
      musicDirty = true;
      startWebServer();  // deferred offline boot (wifiOff/BLE)
      startMdns();
      startNtp();
    }
    return;
  }
  if (millis() - lastAttemptAt < 15000) return;
  // Advance to the next non-empty profile.
  int profile = -1;
  for (int k = 0; k < MAX_WIFI_PROFILES; k++) {
    int cand = (nextProfile + k) % MAX_WIFI_PROFILES;
    if (cfg.wifi[cand].ssid.length()) { profile = cand; break; }
  }
  if (profile < 0) return;
  lastAttemptAt = millis();
  nextProfile = (profile + 1) % MAX_WIFI_PROFILES;
  const String& ssid = cfg.wifi[profile].ssid;
  const String& pass = cfg.wifi[profile].pass;
  Serial.printf("wifi: reconnect trying profile %d (%s)\n", profile,
                ssid.c_str());
  WiFi.disconnect();
  WiFi.setHostname("aiixi-clip");
  WiFi.begin(ssid.c_str(), pass.c_str());
}

static void startAp() {
  apMode = true;
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASSWORD);
}

// WiFi on/off toggle. Off: radio fully off, no reconnect, no AP,
// mDNS/SSE stopped; GIF/BLE/clock/TOTP keep working, weather shows
// its cache. On: normal profile connect flow, AP fallback if all
// profiles fail. Persisted; boot respects it (BtnB held at boot
// forces the config AP and clears it - the recovery path).
static void setWifiOff(bool off) {
  if (off == cfg.wifiOff && (off || WiFi.status() == WL_CONNECTED ||
                             apMode)) {
    // Still allow re-running "on" while disconnected below.
    if (off) return;
  }
  cfg.wifiOff = off;
  prefs.begin("aiixi-clip", false);
  prefs.putBool("wifi_off", off);
  prefs.end();
  mediaDirty = true;
  musicDirty = true;
  bleDirty = true;
  clockDirty = true;
  subPageDirty = true;
  drawnTrackKey = "";
  if (off) {
    sseDisconnect("wifi off", false);
    MDNS.end();
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    apMode = false;
    connectedProfile = -1;
    Serial.println("wifi: off (menu toggle)");
    return;
  }
  Serial.println("wifi: on (menu toggle), connecting");
  drawStatus("WiFi 連線中…", "");
  if (connectSta()) {
    apMode = false;
    startWebServer();
  } else {
    startAp();
    startWebServer();
    drawStatus("設定模式",
               String("連上 WiFi 熱點 ") + AP_SSID + "，開 http://192.168.4.1");
    delay(800);
  }
}

// --------------------------------------------------------- WiFi menu
// BtnA long press opens this overlay in either mode: BtnB cycles,
// BtnA confirms, 5s idle auto-closes. Lists configured profiles.

static bool wifiMenuOpen = false;
static int wifiMenuSel = 0;        // index into wifiMenuItems
static int wifiMenuItems[MAX_WIFI_PROFILES + 1];  // profile idx, -1 = close
static int wifiMenuCount = 0;
static uint32_t wifiMenuAt = 0;

static void drawWifiMenu() {
  auto& d = M5.Display;
  const int boxW = 216;
  const int boxH = 26 + wifiMenuCount * 18 + 4;
  const int boxX = (SCREEN_W - boxW) / 2, boxY = (SCREEN_H - boxH) / 2;
  d.fillRect(boxX, boxY, boxW, boxH, 0x2104);
  d.drawRect(boxX, boxY, boxW, boxH, 0x8410);
  d.setFont(&lgfx::fonts::efontTW_14);
  d.setTextColor(0xBDF7, 0x2104);
  d.setTextDatum(top_center);
  d.drawString("WiFi 選擇", SCREEN_W / 2, boxY + 4);
  d.setTextDatum(top_left);
  for (int i = 0; i < wifiMenuCount; i++) {
    int profile = wifiMenuItems[i];
    String label;
    if (profile < 0) {
      label = "關閉";
    } else {
      label = cfg.wifi[profile].ssid;
      if (cfg.wifi[profile].hotspot) label += "（熱點）";
      if (profile == connectedProfile &&
          WiFi.status() == WL_CONNECTED) {
        label += " ●";
      }
    }
    int y = boxY + 24 + i * 18;
    d.setFont(pickFont(label, 14));
    label = truncateToWidth(label, boxW - 16);
    if (i == wifiMenuSel) {
      d.fillRect(boxX + 4, y - 1, boxW - 8, 17, 0xFEA0);
      d.setTextColor(TFT_BLACK, 0xFEA0);
    } else {
      d.setTextColor(TFT_WHITE, 0x2104);
    }
    d.drawString(label, boxX + 8, y);
  }
}

static void closeWifiMenu() {
  wifiMenuOpen = false;
  mediaDirty = true;
  musicDirty = true;
  bleDirty = true;
  clockDirty = true;
  subPageDirty = true;
  drawnTrackKey = "";
}

static void openWifiMenu() {
  wifiMenuCount = 0;
  for (int i = 0; i < MAX_WIFI_PROFILES; i++) {
    if (cfg.wifi[i].ssid.length()) wifiMenuItems[wifiMenuCount++] = i;
  }
  wifiMenuItems[wifiMenuCount++] = -1;  // 關閉
  wifiMenuSel = 0;
  for (int i = 0; i < wifiMenuCount; i++) {
    if (wifiMenuItems[i] == connectedProfile) wifiMenuSel = i;
  }
  wifiMenuOpen = true;
  wifiMenuAt = millis();
  drawWifiMenu();
}

static void executeWifiMenu() {
  int profile = wifiMenuItems[wifiMenuSel];
  wifiMenuOpen = false;
  if (profile < 0 ||
      (profile == connectedProfile && WiFi.status() == WL_CONNECTED)) {
    closeWifiMenu();
    return;
  }
  int previous = connectedProfile;
  bool wasAp = apMode;
  if (cfg.wifiOff) {  // picking a profile re-enables WiFi
    cfg.wifiOff = false;
    prefs.begin("aiixi-clip", false);
    prefs.putBool("wifi_off", false);
    prefs.end();
  }
  drawStatus("WiFi 連線中…", cfg.wifi[profile].ssid);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(true);
  if (tryConnectProfile(profile, 15000)) {
    apMode = false;
    startWebServer();
    drawStatus("已連線", cfg.wifi[profile].ssid + "\n" +
                             WiFi.localIP().toString());
    delay(800);
  } else {
    drawStatus("連線失敗", cfg.wifi[profile].ssid);
    delay(800);
    if (wasAp) {
      startAp();
      startWebServer();
      drawStatus("設定模式",
                 String("連上 WiFi 熱點 ") + AP_SSID + "，開 http://192.168.4.1");
      mediaDirty = true;
      musicDirty = true;
      clockDirty = true;
      return;
    }
    if (previous >= 0 && previous != profile) {
      drawStatus("WiFi 連線中…", cfg.wifi[previous].ssid);
      if (!tryConnectProfile(previous, 15000)) connectedProfile = -1;
    } else {
      connectedProfile = -1;  // reconnect loop keeps cycling
    }
  }
  closeWifiMenu();
}

// ---------------------------------------------------------------- main

void setup() {
  auto m5cfg = M5.config();
  M5.begin(m5cfg);
  Serial.begin(115200);

  setenv("TZ", "CST-8", 1);  // Taiwan time, also for manual clock set
  tzset();
  loadRtc();  // BM8563: clock works offline from boot
  loadConfig();
  M5.Display.setRotation(cfg.rotation);  // landscape 240x135, maybe flipped
  M5.Display.setBrightness(cfg.brightness);

  if (!LittleFS.begin(true)) {
    drawStatus("LittleFS 掛載失敗", "請重新刷韌體");
  }
  if (!LittleFS.exists(MEDIA_DIR)) LittleFS.mkdir(MEDIA_DIR);

  M5.update();
  bool forceAp = M5.BtnB.isPressed();

  if (forceAp && cfg.wifiOff) {
    // Recovery path: forced config AP also clears the WiFi-off
    // toggle, so the device can never be locked out of its WebUI.
    cfg.wifiOff = false;
    prefs.begin("aiixi-clip", false);
    prefs.putBool("wifi_off", false);
    prefs.end();
    Serial.println("wifi: off cleared by forced config AP");
  }
  drawStatus("Aiixi-clip",
             forceAp ? "設定模式" : cfg.wifiOff ? "WiFi 已關閉" : "連線中…");
  // Booting into BLE mode stays fully offline: no WiFi attempt, no
  // config AP. BtnB held at boot still forces the config AP.
  // WiFi toggled off also boots offline with the radio off.
  Serial.printf("boot: mode %u wifiOff %d forceAp %d\n", cfg.mode,
                cfg.wifiOff ? 1 : 0, forceAp ? 1 : 0);
  if (forceAp || (!cfg.wifiOff && cfg.mode != 2 && !connectSta())) {
    startAp();
    drawStatus("設定模式",
               String("連上 WiFi 熱點 ") + AP_SSID + "，開 http://192.168.4.1");
    startWebServer();
  } else if (cfg.wifiOff) {
    // Radio never initialised this boot; do not touch WiFi.mode or
    // the WebServer until the user turns WiFi back on in a menu.
    Serial.println("boot: wifi off, offline, web server deferred");
  } else if (cfg.mode == 2) {
    Serial.println("boot: BLE mode, offline, web server deferred");
  } else {
    startWebServer();  // STA connected
  }
  mediaDirty = true;
  musicDirty = true;
  bleDirty = true;
  clockDirty = true;
  lastActivityAt = millis();
}

// BtnB long press: flip the screen 180 degrees so the device can be
// clipped either way up. Layout coords stay 240x135; the display
// rotation handles the mapping. Force a full redraw of both modes.
static void toggleRotation() {
  cfg.rotation = cfg.rotation == 3 ? 1 : 3;
  saveRotation();
  M5.Display.setRotation(cfg.rotation);
  M5.Display.fillScreen(TFT_BLACK);
  wifiMenuOpen = false;
  controlMenuOpen = false;
  bleMenuOpen = false;
  clockMenuOpen = false;
  bleDirty = true;
  clockDirty = true;
  subPageDirty = true;
  closeGif();
  mediaDirty = true;
  musicDirty = true;
  drawnTrackKey = "";
  if (apMode && cfg.mode != 2) {
    drawStatus("設定模式",
               String("連上 WiFi 熱點 ") + AP_SSID + "，開 http://192.168.4.1");
  }
  Serial.printf("display: rotation %u\n", cfg.rotation);
}

static void wakeScreen() {
  screenOff = false;
  suppressButtons = true;  // the wake press must not trigger an action
  M5.Display.wakeup();
  M5.Display.setBrightness(cfg.brightness);
  closeGif();
  mediaDirty = true;
  musicDirty = true;
  bleDirty = true;
  clockDirty = true;
  subPageDirty = true;
  drawnTrackKey = "";
  lastActivityAt = millis();
  Serial.println("display: wake");
}

void loop() {
  M5.update();
  if (serverStarted) server.handleClient();
  clockService();
  // Screen timeout: any button press counts as activity; while off,
  // a press only wakes (consumed, no action).
  if (screenOff) {
    if (M5.BtnA.isPressed() || M5.BtnB.isPressed()) wakeScreen();
  } else if (M5.BtnA.isPressed() || M5.BtnB.isPressed()) {
    lastActivityAt = millis();
  }
  if (suppressButtons) {
    if (!M5.BtnA.isPressed() && !M5.BtnB.isPressed()) {
      suppressButtons = false;
    }
    delay(1);
    return;  // swallow click/hold events from the wake press
  }
  if (!screenOff && cfg.screenTimeoutSec > 0 && !uploadActive &&
      millis() - lastActivityAt >= (uint32_t)cfg.screenTimeoutSec * 1000) {
    screenOff = true;
    controlMenuOpen = false;
    bleMenuOpen = false;
    clockMenuOpen = false;
    wifiMenuOpen = false;
    M5.Display.sleep();
    Serial.println("display: screen off (timeout)");
  }
  // BLE mode is offline-first: no WiFi reconnect attempts (an
  // already-connected WiFi stays up for the WebUI).
  if (cfg.mode != 2) wifiReconnectLoop();

  if (M5.BtnB.wasHold()) {
    toggleRotation();
  } else if (wifiMenuOpen) {
    if (millis() - wifiMenuAt >= 5000) {
      closeWifiMenu();
    } else if (M5.BtnB.wasClicked()) {
      wifiMenuSel = (wifiMenuSel + 1) % wifiMenuCount;
      wifiMenuAt = millis();
      drawWifiMenu();
    } else if (M5.BtnA.wasClicked()) {
      executeWifiMenu();
    }
  } else if (controlMenuOpen) {
    if (M5.BtnB.wasClicked()) {
      controlMenuSel = (controlMenuSel + 1) % 10;
      controlMenuAt = millis();
      drawControlMenu();
    } else if (M5.BtnA.wasClicked()) {
      executeControlMenu();
    }
  } else if (bleMenuOpen) {
    if (M5.BtnB.wasClicked()) {
      bleMenuSel = (bleMenuSel + 1) % 9;
      bleMenuAt = millis();
      drawBleMenu();
    } else if (M5.BtnA.wasClicked()) {
      executeBleMenu();
    }
  } else if (clockMenuOpen) {
    if (M5.BtnB.wasClicked()) {
      clockMenuSel = (clockMenuSel + 1) % 6;
      clockMenuAt = millis();
      drawClockMenu();
    } else if (M5.BtnA.wasClicked()) {
      executeClockMenu();
    }
  } else if (clockSubPage != 0 && cfg.mode == 3) {
    // Sub-page: BtnA short returns to the clock (never cycles the
    // mode); BtnB short is the page action. Long presses above
    // (BtnB flip) and below (BtnA WiFi menu) are unchanged.
    if (M5.BtnA.wasClicked()) {
      clockSubPage = 0;
      clockDirty = true;
    } else if (M5.BtnB.wasClicked()) {
      if (clockSubPage == 1 && totpCount > 1) {
        totpSel = (totpSel + 1) % totpCount;
        subPageDirty = true;
      } else if (clockSubPage == 2) {
        weatherRefreshRequested = true;
      }
    } else if (M5.BtnA.wasHold()) {
      openWifiMenu();
    }
  } else if (M5.BtnA.wasHold()) {
    openWifiMenu();
  } else if (M5.BtnA.wasClicked()) {
    cfg.mode = (cfg.mode + 1) % 4;  // GIF -> music -> BLE -> clock -> GIF
    clockSubPage = 0;
    saveMode();
    closeGif();
    mediaDirty = true;
    musicDirty = true;
    bleDirty = true;
    clockDirty = true;
    drawnTrackKey = "";
    if (cfg.mode != 2) bleStop();  // BLE stack only lives in BLE mode
    if (cfg.mode != 1) sseDisconnect("mode switch", false);
    if (cfg.mode == 1 && sseDisabled) {
      // Oversized-event disable lasts one music-mode session, not
      // the whole boot: re-entering retries SSE once (it will
      // re-disable itself if events are still oversized).
      Serial.println("sse: re-enabled on music mode entry");
      sseDisabled = false;
      sseOversizedBytes = 0;
      sseDownSince = 0;
      sseNextAttemptAt = 0;
      sseBackoffIdx = 0;
      sseFallbackLogged = false;
      sseBackoffLogged = false;
    }
  } else if (M5.BtnB.wasClicked()) {
    if (cfg.mode == 0) mediaNext();
    else if (cfg.mode == 1) openControlMenu();
    else if (cfg.mode == 2) openBleMenu();
    else openClockMenu();
  }

  if (!wifiMenuOpen) {
    if (cfg.mode == 0) mediaLoop();
    else if (cfg.mode == 1) musicLoop();
    else if (cfg.mode == 2) bleLoop();
    else clockLoop();
  }
  delay(1);  // 5ms here added jitter to GIF frame deadlines
}
