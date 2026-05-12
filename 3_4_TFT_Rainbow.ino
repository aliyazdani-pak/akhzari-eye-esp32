/*************************************************
 * ESP32 + TFT_eSPI  —  ONLY built-in bitmap fonts (+ FreeSans via setFreeFont)
 * Flow:
 *   1) Show logo for 5 seconds
 *   2) Pages: StartupPrompt (SelfTest? YES/NO)
 *      YES -> Welcome -> SelfTest -> Result
 *      NO  -> ModeSelect (CONTINUOUS/PULSE)
 *      -> CalibInput (8.1..9.9)
 *      -> TimePicker -> Review -> Countdown -> UV Ready -> UV Run
 *************************************************/
#include <TFT_eSPI.h>
#include <SPI.h>
#include <math.h>        // برای آیکون بلندگو (قوس‌ها)
#include <Preferences.h> // <-- برای ذخیره تنظیمات
#include "logo.h"
#include <WiFi.h>
#include <WebServer.h>

/******** WIFI / WEB ********/
const char* AP_SSID = "lconf";
const char* AP_PASS = "a1b2c3d4";
WebServer server(80);

// --- باید قبل از هر تابعی باشد ---
struct Rect { int16_t x, y, w, h; };
// فرمت کردن زمان به MM:SS
inline void formatMMSS(uint32_t sec, char* out, size_t n) {
  uint32_t m = sec / 60, s = sec % 60;
  snprintf(out, n, "%02u:%02u", (unsigned)m, (unsigned)s);
}

inline bool hit(const Rect &r, int x, int y) {
  return (x > r.x && x < r.x + r.w && y > r.y && y < r.y + r.h);
}
TFT_eSPI tft;

/*************************************************
 *  IO PINS
 *************************************************/
#define UV_TEST_PIN   32
#define BUZZER_PIN    26

// RGB LED - از روی نمونه‌ی ارسالی شما (Common-ANODE)
#define PIN_R 4
#define PIN_G 17
#define PIN_B 16
#define PRESET_BTN_W  260
#define PRESET_BTN_H  72
// Common-ANODE helpers: HIGH = off, LOW = on
inline void rgbOff()  { digitalWrite(PIN_R, HIGH); digitalWrite(PIN_G, HIGH); digitalWrite(PIN_B, HIGH); }
inline void rgbRed()  { digitalWrite(PIN_R, LOW ); digitalWrite(PIN_G, HIGH); digitalWrite(PIN_B, HIGH); }
inline void rgbGreen(){ digitalWrite(PIN_R, HIGH); digitalWrite(PIN_G, LOW ); digitalWrite(PIN_B, HIGH); }
inline void rgbBlue() { digitalWrite(PIN_R, HIGH); digitalWrite(PIN_G, HIGH); digitalWrite(PIN_B, LOW ); }

/*************************************************
 *  LEDC (PWM) for buzzer on ESP32
 *************************************************/
#define BEEP_FREQ     1000
#define LEDC_CH       1
#define LEDC_RES_BITS 8
#define LEDC_DUTY     128

/************ NEW: PWM روی GPIO22 طبق پریست ************/
#define LED_PWM_PIN   22
#define LED_PWM_CH    2
#define LED_PWM_FREQ  5000
#define LED_PWM_RES   8  // 0..255
int          ledPwmDutyTarget = 0;    // هدف 8بیت
bool         pwmBlinkState    = false; // برای چشمک در Pause mode
unsigned long pwmLastBlink    = 0;     // تایمر چشمک PWM

// --------- NEW: تنظیمات قابل تغییر توسط کاربر (PWM duty 8-bit: 0..255) ---------
Preferences prefs;
uint8_t cfgDuty10 = 128;  // duty (0..255) برای preset 10min  ~50%
uint8_t cfgDuty30 = 26;   // duty (0..255) برای preset 30min  ~10%

inline int percentToDuty8bit(uint8_t percent) {
  if (percent > 100) percent = 100;
  int maxv = (1 << LED_PWM_RES) - 1; // 255
  return (int)round((percent / 100.0) * maxv);
}

inline uint8_t duty8bitToPercent(uint8_t duty) {
  int maxv = (1 << LED_PWM_RES) - 1; // 255
  return (uint8_t)round((duty * 100.0) / maxv);
}

// با توجه به پریست انتخابی، هدف PWM را از تنظیمات قابل‌تغییر محاسبه می‌کند
inline int presetToDuty8bit_fromConfig(int minutes) {
  switch (minutes) {
    case 10: return (int)cfgDuty10;
    case 30: return (int)cfgDuty30;
    default: return (int)cfgDuty30; // اگر چیزی انتخاب نشده بود: 30 را مبنا بگیر
  }
}
static bool soundMuted = false;
const int TIMEPICKER_Y_SHIFT = -20;  // منفی یعنی به سمت بالا

inline void buzzerBegin() {
  ledcSetup(LEDC_CH, 1000, LEDC_RES_BITS);
  ledcAttachPin(BUZZER_PIN, LEDC_CH);
}
inline void beepMs(uint16_t ms, uint32_t freq=BEEP_FREQ) {
  if (soundMuted) return;
  ledcWriteTone(LEDC_CH, freq);
  ledcWrite(LEDC_CH, LEDC_DUTY);
  delay(ms);
  ledcWrite(LEDC_CH, 0);
  ledcWriteTone(LEDC_CH, 0);
}
inline void beepHeart(){ beepMs(100, BEEP_FREQ); }
inline void beeplong(){ beepMs(500, BEEP_FREQ); }

/*************************************************
 *  COLORS (TFT_eSPI constants)
 *************************************************/
#define BLACK      TFT_BLACK
#define BLUE       TFT_BLUE
#define RED        TFT_RED
#undef GREEN
#define GREEN      0x03E0  // سبز تیره‌تر از پیش‌فرض برای خوانایی بهتر روی سفید
#define CYAN       TFT_CYAN
#define MAGENTA    TFT_MAGENTA
#define YELLOW     TFT_YELLOW
#define WHITE      TFT_WHITE
#define GREY       0xC618
#define LIGHTGREY  0xDEFB
uint16_t LIGHT_BLUE;

/*************************************************
 *  UI CONSTANTS
 *************************************************/
const uint8_t BORDER_W = 8;
const uint8_t TITLE_H  = 25;
#define BUTTON_W 180
#define BUTTON_H 60

/*************************************************
 *  PAGES & GLOBALS
 *************************************************/
enum Page {
  PAGE_SELFTEST_PROMPT = 0,
  PAGE_WELCOME,
  PAGE_SELFTEST,
  PAGE_RESULT,
  PAGE_CALIB_INPUT,
  PAGE_MODESELECT,
  PAGE_PRESETSELECT,
  PAGE_TIMEPICKER,
  PAGE_REVIEW,        // NEW: صفحه‌ی تأیید تنظیمات
  PAGE_COUNTDOWN,
  PAGE_UV_READY,
  PAGE_UV_RUN,
    PAGE_REPEAT_PROMPT,
  PAGE_CALLSERVICE
};
Page page = PAGE_WELCOME;

// انتخاب حالت درمان (برای ذخیره؛ تاثیر روی UV LED دارد)
// NOTE: در UI اسم حالت دوم را PULSE نشان می‌دهیم، اما در نسخه‌های قبلی نامش MODE_PAUSE بوده.
enum TreatMode { MODE_CONTINUOUS = 0, MODE_PAUSE = 1 };
// برای سازگاری با بخش‌هایی که MODE_PULSE را صدا می‌زنند:
#define MODE_PULSE MODE_PAUSE
TreatMode gMode = MODE_CONTINUOUS;

// وضعیت سلف‌تست (برای نمایش و منطق پرش)
enum SelfTestStatus { ST_UNKNOWN = 0, ST_OK = 1, ST_FAIL = 2, ST_SKIPPED = 3 };
SelfTestStatus gSelfTestStatus = ST_UNKNOWN;

// انتخاب پریست (برای ذخیره؛ تاثیر روی UV Run دارد)
int gPresetMin = 10;  // fixed: power preset (10 min preset)

// مقدار کالیبراسیون (mW/cm^2) که کاربر وارد می‌کند
float gCalibValue = 9.0f;       // range: 8.1 .. 9.9
// زمان تابش UV (دقیقه) که از روی کالیبراسیون محاسبه می‌شود
float gRadiationMin = 10.0f;    // computed from gCalibValue

// Time picker
int tpMin = 0, tpSec = 0;

// Common rectangles
Rect backBtn;
Rect yesBtn, noBtn, okBtn;
Rect rMinUp, rMinDn, rSecUp, rSecDn;
Rect calUpBtn, calDnBtn;
Rect rMinBox, rSecBox;
Rect progressBar;
Rect uvSoundBtn;
Rect uvStartBtn, uvPauseBtn;

// NEW: دکمه‌های ModeSelect
Rect btnContinuous, btnPause;

// NEW: دکمه‌های PresetSelect (عمودی زیر هم)
Rect btn10min, btn30min;
// Countdown
uint16_t      cdRemainSec = 0;
uint16_t      cdTotalSec  = 0;
unsigned long cdLastTick  = 0;
Rect          cdNumBox;
bool          cdDone      = false;

// UV stage
uint16_t      uvRemainSec = 0;
unsigned long uvLastTick  = 0;
Rect          uvNumBox;
bool          uvDone      = false;
bool          uvPaused    = false;

// --- کنترل LED هنگام UV_RUN ---
bool          ledBlueState = false;      // وضعیت فعلی LED آبی
unsigned long ledLastBlink = 0;          // زمان آخرین تغییر برای چشمک


String htmlPage() {
  String html =
    "<!DOCTYPE html><html><head>"
    "<meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>"
    "body{font-family:Arial;padding:20px;background:#f5f5f5;}"
    "input{width:100px;font-size:18px;}"
    "button{font-size:18px;padding:6px 12px;}"
    "</style></head><body>"
    "<h2>UV PWM Configuration</h2>"
    "<form action='/set'>"
    "<p>10 min PWM (0..255):<br>"
    "<input name='d10' type='number' min='0' max='255' value='" + String(cfgDuty10) + "'></p>"
    "<p>30 min PWM (0..255):<br>"
    "<input name='d30' type='number' min='0' max='255' value='" + String(cfgDuty30) + "'></p>"
    "<button type='submit'>Save</button>"
    "</form>"
    "<hr>"
    "<p>Same values as Serial SET / SETP</p>"
    "</body></html>";
  return html;
}

void handleRoot() {
  server.send(200, "text/html", htmlPage());
}

void handleSet() {
  if (server.hasArg("d10")) {
    cfgDuty10 = constrain(server.arg("d10").toInt(), 0, 255);
  }
  if (server.hasArg("d30")) {
    cfgDuty30 = constrain(server.arg("d30").toInt(), 0, 255);
  }
  saveConfig();          // ✅ همان تابع خودت
  printConfig();         // ✅ برای دیباگ
  server.sendHeader("Location", "/");
  server.send(303);
}

/*************************************************
 *  TOUCH HELPERS (TFT_eSPI)
 *************************************************/
#define TOUCH_SWAP_XY   false
#define TOUCH_FLIP_X    false
#define TOUCH_FLIP_Y    false

bool getTouchPoint(int &x, int &y) {
  uint16_t tx, ty;
  bool pressed = tft.getTouch(&tx, &ty);  // نیازمند تنظیم Touch در TFT_eSPI
  if (!pressed) return false;
  x = (int)tx;  y = (int)ty;
  if (TOUCH_SWAP_XY) { int t=x; x=y; y=t; }
  if (TOUCH_FLIP_X)  x = tft.width()  - 1 - x;
  if (TOUCH_FLIP_Y)  y = tft.height() - 1 - y;
  return true;
}

/*************************************************
 *  TEXT HELPERS (FreeSans)
 *************************************************/
inline void setFontSmall()    { tft.setTextFont(0); tft.setFreeFont(&FreeSans9pt7b); }
inline void setFontLarge()    { tft.setTextFont(0); tft.setFreeFont(&FreeSans12pt7b); }
inline void setFontexLarge()  { tft.setTextFont(0); tft.setFreeFont(&FreeSans18pt7b); }

void drawStringCenteredInBox(const char* s, const Rect& r, uint16_t fg, uint16_t bg) {
  tft.setTextColor(fg, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(s, r.x + r.w/2, r.y + r.h/2);
}

void drawPresetButton(Rect &r, int x, int y, int w, int h, int minutes, int mwPerCm2) {
  // بدنه‌ی دکمه
  r = {x, y, w, h};
  tft.fillRoundRect(x, y, w, h, 10, LIGHTGREY);
  tft.drawRoundRect(x, y, w, h, 10, GREY);

  // متن: "10 min - 9 mW/cm"
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(BLACK, LIGHTGREY);
  setFontLarge();

  String base = String(minutes) + " min - " + String(mwPerCm2) + " mW/cm";
  int tx = x + 14;
  int ty = y + (h - 24) / 2;

  tft.drawString(base, tx, ty);

  // سوپرسکریپت «2» با فونت کوچک‌تر و کمی بالاتر
  int baseW = tft.textWidth(base);
  setFontSmall();
  tft.drawString("2", tx + baseW, ty - 6);
}

void drawTitleCentered(const char* s) {
  // نوار عنوان
  tft.fillRect(BORDER_W, BORDER_W, tft.width() - 2*BORDER_W, TITLE_H, LIGHT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(BLACK, LIGHT_BLUE);
  setFontSmall();
  tft.drawString(s, tft.width()/2, BORDER_W + TITLE_H/2);
}

/*************************************************
 *  FRAME + TITLE + BACK BUTTON
 *************************************************/
void drawBackButton() {
  const int bw = 72;  const int bh = 26;  const int pad = 6;
  backBtn.w = bw; backBtn.h = bh;
  backBtn.x = tft.width() - BORDER_W - pad - bw;
  backBtn.y = BORDER_W + (TITLE_H - bh) / 2;

  tft.fillRoundRect(backBtn.x, backBtn.y, backBtn.w, backBtn.h, 6, LIGHTGREY);
  tft.drawRoundRect(backBtn.x, backBtn.y, backBtn.w, backBtn.h, 6, GREY);
  setFontSmall();
  drawStringCenteredInBox("BACK", backBtn, BLACK, LIGHTGREY);
}

void drawFrameAndTitle(const char *title, bool showBack = true) {
  tft.fillScreen(WHITE);
  for (uint8_t i = 0; i < BORDER_W; i++) {
    tft.drawRect(i, i, tft.width() - 1 - 2 * i, tft.height() - 1 - 2 * i, LIGHT_BLUE);
  }
  drawTitleCentered(title);
  if (showBack) drawBackButton();
  else backBtn = {0,0,0,0};
}

/*************************************************
 *  GENERIC BUTTONS
 *************************************************/
void drawButton(Rect &r, int x, int y, int w, int h, const char *cap, uint16_t txtCol) {
  r = {x, y, w, h};
  tft.fillRoundRect(x, y, w, h, 8, LIGHTGREY);
  tft.drawRoundRect(x, y, w, h, 8, GREY);
  setFontLarge();
  drawStringCenteredInBox(cap, r, txtCol, LIGHTGREY);
}

/*************************************************
 *  SPEAKER ICON (MUTE)
 *************************************************/
void drawArcApprox(int cx, int cy, int r, float a0, float a1, uint16_t col) {
  const int segments = max(10, r * 2);
  float dt = (a1 - a0) / segments;
  float t  = a0;
  int x0 = cx + (int)roundf(r * cosf(t));
  int y0 = cy + (int)roundf(r * sinf(t));
  for (int i = 1; i <= segments; ++i) {
    t += dt;
    int x1 = cx + (int)roundf(r * cosf(t));
    int y1 = cy + (int)roundf(r * sinf(t));
    tft.drawLine(x0, y0, x1, y1, col);
    x0 = x1; y0 = y1;
  }
}
void drawSpeakerIcon(const Rect& r, bool muted, uint16_t col = BLACK) {
  const int iconW = 26, iconH = 20;
  int ix = r.x + 10;
  int iy = r.y + (r.h - iconH) / 2;

  tft.fillRoundRect(ix, iy + 5, 7, 10, 2, col);
  int tipX = ix + 7 + 9;
  int midY = iy + iconH/2;
  tft.fillTriangle(ix + 7, iy + 1, ix + 7, iy + iconH - 1, tipX, midY, col);

  if (!muted) {
    int cx = tipX + 2;
    int cy = midY;
    float a0 = -0.7f, a1 = 0.7f;
    drawArcApprox(cx, cy, 6,  a0, a1, col);
    drawArcApprox(cx, cy, 10, a0, a1, col);
  } else {
    tft.drawLine(ix - 2, iy - 2, ix + iconW + 2, iy + iconH + 2, RED);
  }
}

/*************************************************
 *  ARROWS + TIME BOXES
 *************************************************/
void drawArrow(bool up, int cx, int cy, int w, int h, uint16_t col) {
  int hw = w / 2, hh = h / 2;
  if (up)  tft.fillTriangle(cx, cy - hh, cx - hw, cy + hh, cx + hw, cy + hh, col);
  else     tft.fillTriangle(cx, cy + hh, cx - hw, cy - hh, cx + hw, cy - hh, col);
}

void drawTimeBox(Rect &box, int x, int y, int w, int h, int value) {
  box = {x, y, w, h};
  uint16_t cBg = tft.color565(210,230,255);
  tft.fillRoundRect(x, y, w, h, 6, cBg);
  tft.drawRoundRect(x, y, w, h, 6, GREY);

  char buf[8]; snprintf(buf, sizeof(buf), "%02d", value);
  tft.setTextColor(BLACK, cBg);
  tft.setTextDatum(MC_DATUM);
  setFontexLarge();
  tft.drawString(buf, x + w/2, y + h/2);
}

void refreshTimeBoxes() {
  drawTimeBox(rMinBox, rMinBox.x, rMinBox.y, rMinBox.w, rMinBox.h, tpMin);
  drawTimeBox(rSecBox, rSecBox.x, rSecBox.y, rSecBox.w, rSecBox.h, tpSec);
  tft.fillRect(rMinBox.x + rMinBox.w + 3, rMinBox.y, 12, rMinBox.h, WHITE);
  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontexLarge();
  tft.drawString(":", rMinBox.x + rMinBox.w + 3 + 6, rMinBox.y + rMinBox.h/2);
}

/*************************************************
 *  HELPER: map preset minutes to power (mW/cm²) – فقط برای نمایش
 *************************************************/
int presetToPower(int minutes) {  if (minutes == 10) return 9;
  if (minutes == 30) return 3;
  return 0;
}

/*************************************************
 *  COUNTDOWN (RIBOFLAVIN)
 *************************************************/
void drawCountdownPage() {
  page        = PAGE_COUNTDOWN;
  cdLastTick  = millis();
  cdDone      = false;

  drawFrameAndTitle("3: Riboflavin Period");

  cdNumBox = { (int16_t)((tft.width() - 160) / 2), (int16_t)(BORDER_W + TITLE_H + 40), 160, 60 };

  tft.fillRect(cdNumBox.x, cdNumBox.y, cdNumBox.w, cdNumBox.h, WHITE);
  char buf[16]; snprintf(buf, sizeof(buf), "%02d:%02d", cdRemainSec/60, cdRemainSec%60);
  tft.setTextColor(RED, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontexLarge();
  tft.drawString(buf, cdNumBox.x + cdNumBox.w/2, cdNumBox.y + cdNumBox.h/2);

  drawBackButton();
}

void updateCountdownPage();  // فوروارد پروتوتایپ

/*************************************************
 *  UV STAGE PAGES
 *************************************************/
void redrawUvPauseBtn() {
  drawButton(uvPauseBtn, uvPauseBtn.x, uvPauseBtn.y, uvPauseBtn.w, uvPauseBtn.h,
             uvPaused ? "RESUME" : "PAUSE", BLACK);
}
void redrawUvSoundBtn() {
  drawButton(uvSoundBtn, uvSoundBtn.x, uvSoundBtn.y, uvSoundBtn.w, uvSoundBtn.h,
             soundMuted ? "UNMUTE" : "MUTE", BLACK);
  drawSpeakerIcon(uvSoundBtn, soundMuted, BLACK);
}

void drawUVReadyPage() {
  page = PAGE_UV_READY;
  beeplong();
  drawFrameAndTitle("4: UV Ready");

  // آماده‌سازی متن‌ها
  const char* modeTxt = (gMode == MODE_CONTINUOUS) ? "CONTINUOUS" : "PULSE";

  char presetTxt[16];
  if (gPresetMin > 0) snprintf(presetTxt, sizeof(presetTxt), "%d min", gPresetMin);
  else                snprintf(presetTxt, sizeof(presetTxt), "-");

  char riboTxt[16];
  formatMMSS(cdTotalSec, riboTxt, sizeof(riboTxt));   // مدت القا

  // رسم آیتم‌های اطلاعاتی بالای دکمه
  int x = 24;
  int y = BORDER_W + TITLE_H + 18;
  int lh = 24;

  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(BLACK, WHITE);
  setFontSmall();


  // UV radiation time (computed)
  char radTxt[16];
  formatMMSS((uint32_t)(gRadiationMin * 60.0f + 0.5f), radTxt, sizeof(radTxt));
  const char* stTxt = (gSelfTestStatus == ST_OK) ? "OK" : (gSelfTestStatus == ST_SKIPPED) ? "SKIPPED" : (gSelfTestStatus == ST_FAIL) ? "FAIL" : "-";
  tft.drawString(String("self test: ") + stTxt, x, y);                  y += lh;
  tft.drawString(String("radiation type: ") + modeTxt, x, y);    y += lh;
  tft.drawString(String("apply radiation time: ") + presetTxt, x, y); y += lh;
  tft.drawString(String("ribo timer: ") + riboTxt, x, y);        y += lh;

  // power apply: N mW/cm² (با سوپرسکریپت)
  int power = presetToPower(gPresetMin);
  String pfx = "power apply: " + String(power) + " mW/cm";
  tft.drawString(pfx, x, y);
  int pfxW = tft.textWidth(pfx);
  setFontSmall(); // همان فونت کوچک
  tft.drawString("2", x + pfxW, y - 6);
  y += lh;

  // دکمه START UV
  int btnY = y + 18;
  drawButton(uvStartBtn, (tft.width()-BUTTON_W)/2, btnY, BUTTON_W, BUTTON_H, "START UV", BLACK);

  drawBackButton();
}

/*************************************************
 *  NEW: REVIEW PAGE (summary before countdown)
 *************************************************/
void drawReviewPage() {
  page = PAGE_REVIEW;
  drawFrameAndTitle("Confirm Settings");

  const char* modeTxt = (gMode == MODE_CONTINUOUS) ? "CONTINUOUS" : "PULSE";

  char presetTxt[16];
  if (gPresetMin > 0) snprintf(presetTxt, sizeof(presetTxt), "%d min", gPresetMin);
  else                snprintf(presetTxt, sizeof(presetTxt), "-");

  char riboTxt[16];
  formatMMSS(cdTotalSec, riboTxt, sizeof(riboTxt));   // همان زمانی که کاربر ست کرده

  // UV radiation time (computed from calibration + mode)
  // Base formula: 10 min @ 9 => target dose = 90 (relative). New time = 90 / calib
  float uvMin = (gCalibValue > 0.0f) ? (90.0f / gCalibValue) : 0.0f;
  if (gMode == MODE_PULSE) uvMin *= 2.0f; // PULSE => double radiation time
  char radTxt[16];
  int uvSec = (int)lroundf(uvMin * 60.0f);
  formatMMSS(uvSec, radTxt, sizeof(radTxt));

  int x = 24;
  int y = BORDER_W + TITLE_H + 18;
  int lh = 24;

  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(GREEN, WHITE);   // ← انتخاب‌ها با رنگ سبز
  setFontSmall();

  const char* stTxt = (gSelfTestStatus == ST_OK) ? "OK" : (gSelfTestStatus == ST_SKIPPED) ? "SKIPPED" : (gSelfTestStatus == ST_FAIL) ? "FAIL" : "-";
  tft.drawString(String("self test: ") + stTxt, x, y);                      y += lh;
  tft.drawString(String("calibration: ") + String(gCalibValue, 1) + " mW/cm^2", x, y); y += lh;
  tft.drawString(String("UV radiation time: ") + radTxt, x, y); y += lh;
  tft.drawString(String("ribo timer: ") + riboTxt, x, y);     y += lh;

  // power apply با cm² (سوپرسکریپت)
  int power = presetToPower(gPresetMin);
  String pfx = "power apply: " + String(power) + " mW/cm";
  tft.drawString(pfx, x, y);
  int pfxW = tft.textWidth(pfx);
  setFontSmall();
  tft.drawString("2", x + pfxW, y - 6);
  y += lh;

  // دکمه تأیید
  int btnY = y + 18;
  drawButton(okBtn, (tft.width()-BUTTON_W)/2, btnY, BUTTON_W, BUTTON_H, "CONFIRM", BLACK);

  drawBackButton();
}

/*************************************************
 *  OTHER PAGES
 *************************************************/

/*************************************************
 *  STARTUP PROMPT (ask for self test)
 *************************************************/
void drawSelfTestPromptPage() {
  // در روشن شدن دستگاه یا بازگشت به خانه، از کاربر می‌پرسیم سلف تست انجام شود یا خیر
  digitalWrite(UV_TEST_PIN, HIGH);
  rgbOff();
  ledcWrite(LED_PWM_CH, 0);

  page = PAGE_SELFTEST_PROMPT;
  drawFrameAndTitle("Startup", false);

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();
  tft.drawString("Run SELF TEST now?", tft.width()/2, BORDER_W + TITLE_H + 60);

  // دکمه‌ها
  drawButton(yesBtn, 50,  200, BUTTON_W, BUTTON_H, "YES", GREEN);
  drawButton(noBtn , 260, 200, BUTTON_W, BUTTON_H, "NO" , RED);
}

void drawWelcomePage() {
  digitalWrite(UV_TEST_PIN, HIGH);
  rgbOff();
  page = PAGE_WELCOME;
  gSelfTestStatus = ST_UNKNOWN;
  drawFrameAndTitle("Device Power Test", true);

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();

  tft.drawString("please adjust the beam size to Maximum Diameter", tft.width()/2, BORDER_W + TITLE_H + 40);
  tft.drawString("Power set : 10 min preset",     tft.width()/2,     BORDER_W + TITLE_H + 40 + 28);

  drawButton(yesBtn, 150, 180, BUTTON_W, BUTTON_H, "START", BLACK);
}

void drawSelfTestPage() {
  page = PAGE_SELFTEST;
  drawFrameAndTitle("STEP 1: SELF TEST");

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontLarge();
  tft.drawString("RUNNING...", tft.width()/2, BORDER_W + TITLE_H + 40);

  // progress bar
  progressBar = { (int16_t)(BORDER_W + 10), (int16_t)(BORDER_W + TITLE_H + 40 + 30),
                  (int16_t)(tft.width() - 2 * (BORDER_W + 10)), 12 };
  tft.drawRect(progressBar.x, progressBar.y, progressBar.w, progressBar.h, BLACK);

  // num box
  Rect numBox = { (int16_t)((tft.width() - 30) / 2),
                  (int16_t)(progressBar.y + progressBar.h + 8), 30, 24 };

  // --- PWM GPIO22 در SelfTest ---
  int dutySelf = (int)cfgDuty10;  // Calibration uses 10-min preset duty
  ledcWrite(LED_PWM_CH, dutySelf);

  // شروع تست: LED آبی
  rgbBlue();

  const uint8_t TOTAL_SEC = 15;
  digitalWrite(UV_TEST_PIN, LOW);
  for (int i = TOTAL_SEC; i >= 1; i--) {
    tft.fillRect(numBox.x, numBox.y, numBox.w, numBox.h, WHITE);
    tft.setTextColor(BLACK, WHITE);
    tft.setTextDatum(TL_DATUM);
    setFontLarge();
    char nb[8]; snprintf(nb, sizeof(nb), "%d", i);
    tft.drawString(nb, numBox.x + 5, numBox.y - 2);

    uint16_t fillW = (uint32_t)(progressBar.w - 2) * (TOTAL_SEC - i + 1) / TOTAL_SEC;
    tft.fillRect(progressBar.x + 1, progressBar.y + 1, fillW, progressBar.h - 2, LIGHT_BLUE);
    beepHeart();
    delay(1000);
  }
  digitalWrite(UV_TEST_PIN, HIGH);

  // پایان تست: LED و PWM خاموش
  rgbOff();
  ledcWrite(LED_PWM_CH, 0);   // ← خاموش کردن PWM 22 بعد از SelfTest

  drawResultPage();
}


void drawResultPage() {
  page = PAGE_RESULT;
  drawFrameAndTitle("1:  RESULT");

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();

  tft.drawString("Was the test successful?", tft.width()/2, BORDER_W + TITLE_H + 40);
  tft.drawString("Tolerance range of the Power 8.1 - 9.9 mW/cm^2",   tft.width()/2, BORDER_W + TITLE_H + 40 + 28);

  drawButton(yesBtn, 50,  200, BUTTON_W, BUTTON_H, "YES", BLACK);
  drawButton(noBtn , 260, 200, BUTTON_W, BUTTON_H, "NO" , BLACK);
  drawBackButton();
}


/************ CALIBRATION INPUT PAGE ************/
static void refreshCalibBox() {
  // نمایش مقدار کالیبراسیون با یک رقم اعشار
  int boxX = 120;
  int boxY = BORDER_W + TITLE_H + 86;
  int boxW = 200;
  int boxH = 56;

  // پاک کردن باکس
  tft.fillRoundRect(boxX, boxY, boxW, boxH, 10, WHITE);
  tft.drawRoundRect(boxX, boxY, boxW, boxH, 10, BLACK);

  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(BLACK, WHITE);
  setFontLarge();

  char buf[16];
  snprintf(buf, sizeof(buf), "%.1f", (double)gCalibValue);
  tft.drawString(buf, boxX + boxW/2, boxY + boxH/2);

  // واحد
  tft.setTextDatum(TL_DATUM);
  setFontSmall();
  tft.drawString("mW/cm", boxX + boxW + 8, boxY + 12);
  tft.drawString("2",     boxX + boxW + 8 + tft.textWidth("mW/cm"), boxY + 6);
}

static void computeRadiationTimeFromCalib() {
  // هدف: همان «انرژی» معادل 10 دقیقه در 9 (واحد: mW/cm^2) ارسال شود
  // انرژی نسبی ~ Power * Time  =>  Time = (10 * 9) / Calib
  const float target = 10.0f * 9.0f;     // 90 (minute * mW/cm^2)
  float tMin = target / gCalibValue;     // minutes
  // محدودسازی منطقی
  if (tMin < 1.0f)  tMin = 1.0f;
  if (tMin > 99.0f) tMin = 99.0f;
  gRadiationMin = tMin;
}

void drawCalibInputPage() {
  page = PAGE_CALIB_INPUT;
  drawFrameAndTitle("2: Calibration");

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();
  tft.drawString("Enter the calibrated power value", tft.width()/2, BORDER_W + TITLE_H + 32);
  tft.drawString("Allowed range: 8.1  to  9.9  (mW/cm^2)", tft.width()/2, BORDER_W + TITLE_H + 56);

  // دکمه‌های + و -
  int centerX = tft.width()/2;
  int yBtns   = BORDER_W + TITLE_H + 150;
  int btnW    = 90;
  int btnH    = 60;

  calDnBtn = { centerX - 120, yBtns, btnW, btnH };
  calUpBtn = { centerX + 30,  yBtns, btnW, btnH };

  drawButton(calDnBtn, calDnBtn.x, calDnBtn.y, calDnBtn.w, calDnBtn.h, "-0.1", BLACK);
  drawButton(calUpBtn, calUpBtn.x, calUpBtn.y, calUpBtn.w, calUpBtn.h, "+0.1", BLACK);

  // نمایش مقدار فعلی
  refreshCalibBox();

  // دکمه ادامه
  drawButton(okBtn, (tft.width()-BUTTON_W)/2, 250, BUTTON_W, BUTTON_H, "NEXT", BLACK);

  drawBackButton();
}
/************ MODE SELECT PAGE ************/
void drawModeSelectPage() {
  page = PAGE_MODESELECT;
  drawFrameAndTitle("Select Mode");

  int gap = 16;
  int totalW = BUTTON_W*2 + gap;
  int xLeft  = (tft.width() - totalW)/2;
  int yRow   = BORDER_W + TITLE_H + 60;
  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();
  tft.drawString("Select mode, then enter calibration", tft.width()/2, yRow );

  drawButton(btnContinuous, xLeft, yRow +30, BUTTON_W, BUTTON_H, "CONTINUOUS", GREEN);
  drawButton(btnPause,      xLeft + BUTTON_W + gap, yRow+30, BUTTON_W, BUTTON_H, "PULSE", RED);

  drawBackButton();
}

/************ PRESET SELECT PAGE — عمودی ************/
void drawPresetSelectPage() {
  page = PAGE_PRESETSELECT;
  drawFrameAndTitle("Select Preset");

  int x    = (tft.width() - PRESET_BTN_W) / 2;
  int y    = BORDER_W + TITLE_H + 40;
  int vgap = 12;

  // دقیقه ، mW/cm²
  drawPresetButton(btn10min, x, y,                       PRESET_BTN_W, PRESET_BTN_H, 10,  9);
  drawPresetButton(btn30min, x, y + PRESET_BTN_H + vgap, PRESET_BTN_W, PRESET_BTN_H, 30,  3);

  // راهنما
  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();
  tft.drawString("Preset will be stored only (won't change timer)",
                 tft.width()/2, y + (PRESET_BTN_H + vgap)*2 + 20);

  drawBackButton();
}

/************ CALL SERVICE PAGE ************/
void drawCallServicePage() {
  page = PAGE_CALLSERVICE;
  drawFrameAndTitle("STEP 1: CALL SERVICE", false);

  uint16_t warnRed = tft.color565(220,0,0);
  uint16_t darkRed = tft.color565(140,0,0);

  Rect box = { (int16_t)(BORDER_W + 10), (int16_t)(BORDER_W + TITLE_H + 30), (int16_t)(tft.width() - 2 * (BORDER_W + 10)), 110 };
  tft.fillRoundRect(box.x, box.y, box.w, box.h, 8, warnRed);
  tft.drawRoundRect(box.x, box.y, box.w, box.h, 8, darkRed);

  tft.setTextColor(WHITE, warnRed);
  tft.setTextDatum(MC_DATUM);
  setFontLarge();
  tft.drawString("Please contact service:", box.x + box.w/2, box.y + 30);
  tft.drawString("-",            box.x + box.w/2, box.y + 30 + 28);
}

/************ TIME PICKER PAGE ************/
void drawTimePickerPage() {
  page = PAGE_TIMEPICKER;
  drawFrameAndTitle("2: Induction Period");

  int boxW = 60, boxH = 55;
  int gap  = 10;

  // ۲۰ تا بالا
  int centerY = BORDER_W + TITLE_H + 90 + TIMEPICKER_Y_SHIFT;

  rMinBox = { (int16_t)(tft.width()/2 - boxW - 12), (int16_t)centerY, boxW, boxH };
  rSecBox = { (int16_t)(tft.width()/2 + 12),        (int16_t)centerY, boxW, boxH };

  int fW = 50, fH = 45;
  rMinUp = { rMinBox.x,                            (int16_t)(rMinBox.y - fH - gap), fW, fH };
  rMinDn = { rMinBox.x,                            (int16_t)(rMinBox.y + boxH + gap), fW, fH };
  rSecUp = { (int16_t)(rSecBox.x + rSecBox.w - fW),(int16_t)(rSecBox.y - fH - gap), fW, fH };
  rSecDn = { (int16_t)(rSecBox.x + rSecBox.w - fW),(int16_t)(rSecBox.y + boxH + gap), fW, fH };

  auto drawArrowBtn = [&](Rect r, bool up){
    tft.fillRoundRect(r.x, r.y, r.w, r.h, 8, LIGHTGREY);
    tft.drawRoundRect(r.x, r.y, r.w, r.h, 8, GREY);
    drawArrow(up, r.x + r.w/2, r.y + r.h/2, 24, 18, BLUE);
  };
  drawArrowBtn(rMinUp, true);  drawArrowBtn(rMinDn, false);
  drawArrowBtn(rSecUp, true);  drawArrowBtn(rSecDn, false);

  refreshTimeBoxes();

  drawButton(okBtn, (tft.width() - BUTTON_W) / 2, rSecDn.y + fH + 20, BUTTON_W, BUTTON_H, "OK", BLACK);

  drawBackButton();
}

/*************************************************
 *  UV PAGES (bodies)
 *************************************************/
void drawUVRunPage() {
  page        = PAGE_UV_RUN;

  float baseMin = gRadiationMin;
  if (gMode == MODE_PAUSE) baseMin *= 2.0f;          // در حالت Pause، دو برابر (برای همسان‌سازی انرژی)
  uvRemainSec = (uint16_t)(baseMin * 60.0f + 0.5f);

  uvLastTick  = millis();
  uvDone      = false;
  uvPaused    = false;

  // ---- PWM روی پایه 22 بر اساس تنظیمات کاربر ----
  ledPwmDutyTarget = presetToDuty8bit_fromConfig(gPresetMin > 0 ? gPresetMin : 30);

  // Continuous: همان لحظه روی duty هدف
  // Pause mode: از روشن شروع می‌کند، بعداً هر 1s خاموش/روشن
  pwmLastBlink = millis();
  pwmBlinkState = true;
  ledcWrite(LED_PWM_CH, ledPwmDutyTarget);

  // --- LED RGB آبی (برای وضعیت) ---
  ledLastBlink = millis();
  ledBlueState = true;
  rgbBlue();   // در Pause بعداً چشمک آبی نرم‌افزاری انجام می‌شود

  drawFrameAndTitle("4: UV RUN");


  // نمایش نوع پریست و نوع تابش (بالای صفحه)
  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(TL_DATUM);
  setFontSmall();
  // نمایش زمان تابش محاسبه‌شده (بالای صفحه)
  const char* dispMode = (gMode == MODE_PAUSE) ? "PULSE" : "CONTINUOUS";
  char radTxtTop[16];
  formatMMSS((uint32_t)(gRadiationMin * 60.0f + 0.5f), radTxtTop, sizeof(radTxtTop));
  char topInfo[56];
  snprintf(topInfo, sizeof(topInfo), "UV: %s   MODE: %s", radTxtTop, dispMode);
  tft.drawString(topInfo, 20, BORDER_W + TITLE_H + 2);

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(TL_DATUM);
  setFontLarge();
  tft.drawString("UV Timer:", 40, BORDER_W + TITLE_H + 40);

  uvNumBox = { (int16_t)((tft.width()-160)/2), (int16_t)(BORDER_W + TITLE_H + 60), 160, 60 };

  tft.fillRect(uvNumBox.x, uvNumBox.y, uvNumBox.w, uvNumBox.h, WHITE);
  char buf[16]; snprintf(buf, sizeof(buf), "%02d:%02d", uvRemainSec/60, uvRemainSec%60);
  tft.setTextColor(RED, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontexLarge();
  tft.drawString(buf, uvNumBox.x + uvNumBox.w/2, uvNumBox.y + uvNumBox.h/2);

  int btnY = uvNumBox.y + uvNumBox.h + 25;
  drawButton(uvPauseBtn, (tft.width()-BUTTON_W)/2, btnY, BUTTON_W, BUTTON_H, "PAUSE", BLACK);

  int sndY = btnY + BUTTON_H + 15;
  drawButton(uvSoundBtn, (tft.width()-BUTTON_W)/2, sndY, BUTTON_W, BUTTON_H, "MUTE", BLACK);
  drawSpeakerIcon(uvSoundBtn, soundMuted, BLACK);

  drawBackButton();
}


void drawRepeatPromptPage() {
  // بعد از پایان تابش UV از کاربر می‌پرسیم دوباره تابش انجام شود یا نه
  digitalWrite(UV_TEST_PIN, HIGH);
  rgbOff();
  ledcWrite(LED_PWM_CH, 0);

  page = PAGE_REPEAT_PROMPT;
  drawFrameAndTitle("UV Finished", false);

  tft.setTextColor(BLACK, WHITE);
  tft.setTextDatum(MC_DATUM);
  setFontSmall();
  tft.drawString("Perform another UV emission?", tft.width()/2, BORDER_W + TITLE_H + 70);

  // دکمه‌ها
  drawButton(yesBtn, 50,  200, BUTTON_W, BUTTON_H, "YES", GREEN);
  drawButton(noBtn , 260, 200, BUTTON_W, BUTTON_H, "NO" , RED);

  drawBackButton();
}

void updateUVRunPage() {
  unsigned long now = millis();

  // ---- اگر یوزر از سریال درصدها را تغییر دهد، هدف PWM را فوراً از تنظیمات باز-محاسبه کن
  ledPwmDutyTarget = presetToDuty8bit_fromConfig(gPresetMin > 0 ? gPresetMin : 30);

  // ----- کنترل PWM پایه 22 -----
  if (uvDone || uvPaused) {
    // در توقف یا پایان: 0%
    ledcWrite(LED_PWM_CH, 0);
  } else {
    if (gMode == MODE_CONTINUOUS) {
      // ثابت روی duty هدف
      ledcWrite(LED_PWM_CH, ledPwmDutyTarget);
    } else {
      // PAUSE MODE: هر 1s بین duty هدف و 0 جابه‌جا شود
      if (now - pwmLastBlink >= 1000) {
        pwmLastBlink += 1000;
        pwmBlinkState = !pwmBlinkState;
        ledcWrite(LED_PWM_CH, pwmBlinkState ? ledPwmDutyTarget : 0);
      }
    }
  }

  // --- LED آبی (همان منطق قبلی تو) ---
  if (uvDone || uvPaused) {
    if (ledBlueState) { rgbOff(); ledBlueState = false; }
  } else {
    if (gMode == MODE_CONTINUOUS) {
      if (!ledBlueState) { rgbBlue(); ledBlueState = true; }
    } else {
      if (now - ledLastBlink >= 1000) {
        ledLastBlink += 1000;
        ledBlueState = !ledBlueState;
        if (ledBlueState) rgbBlue(); else rgbOff();
      }
    }
  }

  // --- تایمر ---
  if (now - uvLastTick >= 1000) {
    uvLastTick += 1000;

    digitalWrite(UV_TEST_PIN, LOW);

    if (uvRemainSec > 0) {
      if (uvDone || uvPaused) {
        digitalWrite(UV_TEST_PIN, HIGH);
      } else {
        uvRemainSec--;
        beepHeart();
        digitalWrite(UV_TEST_PIN, LOW);
      }
      // refresh timer
      tft.fillRect(uvNumBox.x, uvNumBox.y, uvNumBox.w, uvNumBox.h, WHITE);
      char buf[16]; snprintf(buf, sizeof(buf), "%02d:%02d", uvRemainSec/60, uvRemainSec%60);
      tft.setTextColor(RED, WHITE);
      tft.setTextDatum(MC_DATUM);
      setFontexLarge();
      tft.drawString(buf, uvNumBox.x + uvNumBox.w/2, uvNumBox.y + uvNumBox.h/2);
    } else {
      // پایان تایمر UV
      uvDone = true;
      rgbOff();
      ledcWrite(LED_PWM_CH, 0);
      digitalWrite(UV_TEST_PIN, HIGH);

      drawRepeatPromptPage();
      return;
    }

  }
}

/*************************************************
 *  COUNTDOWN UPDATE
 *************************************************/
void updateCountdownPage() {
  if (cdDone) return;
  if (millis() - cdLastTick >= 1000) {
    cdLastTick += 1000;

    if (cdRemainSec > 0) {
      cdRemainSec--;
      tft.fillRect(cdNumBox.x, cdNumBox.y, cdNumBox.w, cdNumBox.h, WHITE);
      char buf[16]; snprintf(buf, sizeof(buf), "%02d:%02d", cdRemainSec/60, cdRemainSec%60);
      tft.setTextColor(RED, WHITE);
      tft.setTextDatum(MC_DATUM);
      setFontexLarge();
      tft.drawString(buf, cdNumBox.x + cdNumBox.w/2, cdNumBox.y + cdNumBox.h/2);
    } else {
      cdDone = true;
      drawUVReadyPage();
    }
  }
}

/*************************************************
 *  SERIAL CONFIG PARSER (NEW)
 *************************************************/
String serialLine;

void saveConfig() {
  prefs.putUChar("duty10", cfgDuty10);
  prefs.putUChar("duty30", cfgDuty30);
}
void printConfig() {
  Serial.printf("PWM duty8: 10min=%u/255 (%u%%), 30min=%u/255 (%u%%)",
                cfgDuty10, duty8bitToPercent(cfgDuty10),
                cfgDuty30, duty8bitToPercent(cfgDuty30));
}
void printHelp() {
  Serial.println("Commands:");
  Serial.println("  GET                 -> show current PWM duty (0..255)");
  Serial.println("  SET 10 <0..255>      -> set 10min PWM duty (8-bit)");
  Serial.println("  SET 30 <0..255>      -> set 30min PWM duty (8-bit)");
  Serial.println("  SETP 10 <0..100>     -> set 10min PWM percent (converted to duty)");
  Serial.println("  SETP 30 <0..100>     -> set 30min PWM percent (converted to duty)");
  Serial.println("  HELP                -> this help");
}

void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      // parse
      serialLine.trim();
      if (serialLine.length() > 0) {
        // tokenize
        int sp1 = serialLine.indexOf(' ');
        String cmd = (sp1 < 0) ? serialLine : serialLine.substring(0, sp1);
        cmd.toUpperCase();

        if (cmd == "GET") {
          printConfig();
        } else if (cmd == "HELP") {
          printHelp();
        } else if (cmd == "SET") {
          // expect: SET <10|30> <0..255>
          String rest = serialLine.substring(sp1 + 1);
          rest.trim();
          int sp2 = rest.indexOf(' ');
          if (sp2 > 0) {
            String which = rest.substring(0, sp2);
            String sval  = rest.substring(sp2 + 1);
            which.trim(); sval.trim();

            int v = sval.toInt();
            if (v < 0) v = 0;
            if (v > 255) v = 255;

            if (which == "10") {
              cfgDuty10 = (uint8_t)v;
              saveConfig();
              printConfig();
            } else if (which == "30") {
              cfgDuty30 = (uint8_t)v;
              saveConfig();
              printConfig();
            } else {
              Serial.println("ERR: which must be 10|30");
            }
          } else {
            Serial.println("ERR: usage: SET <10|30> <0..255>");
          }
        } else if (cmd == "SETP") {
          // expect: SETP <10|30> <0..100>
          String rest = serialLine.substring(sp1 + 1);
          rest.trim();
          int sp2 = rest.indexOf(' ');
          if (sp2 > 0) {
            String which = rest.substring(0, sp2);
            String sval  = rest.substring(sp2 + 1);
            which.trim(); sval.trim();

            int p = sval.toInt();
            if (p < 0) p = 0;
            if (p > 100) p = 100;

            uint8_t duty = (uint8_t)percentToDuty8bit((uint8_t)p);
            if (which == "10") {
              cfgDuty10 = duty;
              saveConfig();
              printConfig();
            } else if (which == "30") {
              cfgDuty30 = duty;
              saveConfig();
              printConfig();
            } else {
              Serial.println("ERR: which must be 10|30");
            }
          } else {
            Serial.println("ERR: usage: SETP <10|30> <0..100>");
          }
        } else {
          Serial.println("Unknown. Type HELP");
        }
      }
      serialLine = "";
    } else {
      serialLine += c;
      if (serialLine.length() > 100) serialLine = ""; // simple guard
    }
  }
}

/*************************************************
 *  BOOT: SHOW LOGO 5s THEN START
 *************************************************/
void drawLogo5sThenStart() {
  tft.fillScreen(WHITE);
  int x = (tft.width()  - LOGO_WIDTH)  / 2;
  int y = (tft.height() - LOGO_HEIGHT) / 2;
  tft.drawBitmap(x, y, logo_bits, LOGO_WIDTH, LOGO_HEIGHT, BLACK);
  delay(5000);
  gSelfTestStatus = ST_UNKNOWN;
  drawWelcomePage();
}

/*************************************************
 *  FORWARD DECLARATIONS
 *************************************************/
void updateUVRunPage();
void updateCountdownPage();
void drawUVRunPage();

/*************************************************
 *  SETUP & LOOP
 *************************************************/
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\r\nUV Controller starting...");
  printHelp();

  // لود تنظیمات (حالت جدید: duty 0..255) + مهاجرت از نسخه‌های قدیمی (percent)
  prefs.begin("uvcfg", false);
  const uint8_t defDuty10 = (uint8_t)percentToDuty8bit(50);
  const uint8_t defDuty30 = (uint8_t)percentToDuty8bit(10);

  if (prefs.isKey("duty10")) {
    cfgDuty10 = prefs.getUChar("duty10", defDuty10);
  } else if (prefs.isKey("pwm10")) {
    // نسخه‌های قبلی: pwm10 درصد بود
    cfgDuty10 = (uint8_t)percentToDuty8bit(prefs.getUChar("pwm10", 50));
    prefs.putUChar("duty10", cfgDuty10);
    prefs.remove("pwm10");
  } else {
    cfgDuty10 = defDuty10;
  }

  if (prefs.isKey("duty30")) {
    cfgDuty30 = prefs.getUChar("duty30", defDuty30);
  } else if (prefs.isKey("pwm30")) {
    // نسخه‌های قبلی: pwm30 درصد بود
    cfgDuty30 = (uint8_t)percentToDuty8bit(prefs.getUChar("pwm30", 10));
    prefs.putUChar("duty30", cfgDuty30);
    prefs.remove("pwm30");
  } else {
    cfgDuty30 = defDuty30;
  }

  printConfig();
pinMode(UV_TEST_PIN, OUTPUT);
  digitalWrite(UV_TEST_PIN, HIGH);

  pinMode(PIN_R, OUTPUT);
  pinMode(PIN_G, OUTPUT);
  pinMode(PIN_B, OUTPUT);
  rgbOff();  // start off

  // --- PWM GPIO22 ---
  ledcSetup(LED_PWM_CH, LED_PWM_FREQ, LED_PWM_RES);
  ledcAttachPin(LED_PWM_PIN, LED_PWM_CH);
  ledcWrite(LED_PWM_CH, 0); // خاموش

  tft.init();
  tft.setRotation(1);  // LANDSCAPE
  tft.fillScreen(WHITE);

  LIGHT_BLUE = tft.color565(173,216,230);

  // اگر از مثال Touch_calibrate داده دارید:
  // uint16_t calData[5] = {...};  tft.setTouch(calData);

  buzzerBegin();
  drawLogo5sThenStart();
  /******** WIFI AP (HIDDEN) ********/
WiFi.mode(WIFI_AP);
WiFi.softAP(AP_SSID, AP_PASS, 1, true); // hidden SSID

server.on("/", handleRoot);
server.on("/set", handleSet);
server.begin();

Serial.print("WiFi AP IP: ");
Serial.println(WiFi.softAPIP());

}

void loop() {
  handleSerial(); // ← NEW: پردازش دستورات سریال
server.handleClient();

  // periodic updates
  if (page == PAGE_COUNTDOWN) updateCountdownPage();
  if (page == PAGE_UV_RUN)    updateUVRunPage();

  // touch handling
  int x, y;
  if (getTouchPoint(x, y)) {
    // Global BACK
    if (page != PAGE_SELFTEST_PROMPT && hit(backBtn, x, y)) {
      rgbOff();                // خروج از هر صفحه: LED RGB خاموش
      ledcWrite(LED_PWM_CH, 0);// و PWM روی 22 هم خاموش
      gSelfTestStatus = ST_UNKNOWN;
  drawWelcomePage();
      delay(180);
      return;
    }

    switch (page) {
      case PAGE_SELFTEST_PROMPT:
        // دیگر استفاده نمی‌شود (سلف تست اجباری است)
        if (hit(yesBtn, x, y) || hit(noBtn, x, y)) {
          gSelfTestStatus = ST_UNKNOWN;
          drawWelcomePage();
        }
        break;

      case PAGE_WELCOME:
        if (hit(yesBtn, x, y)) { drawSelfTestPage(); }
        break;

      case PAGE_SELFTEST:
        // در پایان خودکار به Result می‌رویم (داخل drawSelfTestPage)
        break;

      case PAGE_RESULT:
        if      (hit(yesBtn, x, y)) { gSelfTestStatus = ST_OK;   drawModeSelectPage(); }
        else if (hit(noBtn,  x, y)) { gSelfTestStatus = ST_FAIL; drawCallServicePage(); }
        break;

      case PAGE_CALIB_INPUT:
        if (hit(calUpBtn, x, y)) {
          gCalibValue += 0.1f;
          if (gCalibValue > 9.9f) gCalibValue = 9.9f;
          refreshCalibBox();
        } else if (hit(calDnBtn, x, y)) {
          gCalibValue -= 0.1f;
          if (gCalibValue < 8.1f) gCalibValue = 8.1f;
          refreshCalibBox();
        } else if (hit(okBtn, x, y)) {
          computeRadiationTimeFromCalib();
          // بعد از وارد کردن کالیبراسیون، کاربر زمان ریبوفلاوین را تعیین می‌کند
          drawTimePickerPage();
        }
        break;


      case PAGE_MODESELECT:
        if      (hit(btnContinuous, x, y)) { gMode = MODE_CONTINUOUS; drawCalibInputPage(); }
        else if (hit(btnPause,      x, y)) { gMode = MODE_PAUSE;      drawCalibInputPage(); }
        break;

      case PAGE_PRESETSELECT:
        if      (hit(btn10min, x, y)) { gPresetMin = 10; drawTimePickerPage(); }
        else if (hit(btn30min, x, y)) { gPresetMin = 30; drawTimePickerPage(); }
        break;

      case PAGE_TIMEPICKER:
        if      (hit(rMinUp, x, y)) { if (++tpMin > 99) tpMin = 99; refreshTimeBoxes(); }
        else if (hit(rMinDn, x, y)) { if (--tpMin < 0)  tpMin = 0;  refreshTimeBoxes(); }
        else if (hit(rSecUp, x, y)) { if (++tpSec > 59) tpSec = 59; refreshTimeBoxes(); }
        else if (hit(rSecDn, x, y)) { if (--tpSec < 0)  tpSec = 0;  refreshTimeBoxes(); }
        else if (hit(okBtn,  x, y)) {
          // به‌جای شروع مستقیم شمارش، برو به صفحه‌ی Review
          cdRemainSec = (uint16_t)(tpMin * 60 + tpSec);
          cdTotalSec  = cdRemainSec;
          drawReviewPage();
        }
        break;

      case PAGE_REVIEW:
        if (hit(okBtn, x, y)) {
          // تأیید شد: حالا شمارش ریبوفلاوین شروع شود
          drawCountdownPage();
        }
        break;

      case PAGE_COUNTDOWN:
        // فقط BACK
        break;

      case PAGE_UV_READY:
        if (hit(uvStartBtn, x, y)) {
          drawUVRunPage();
        }
        break;

      case PAGE_UV_RUN:
        if (hit(uvPauseBtn, x, y)) {
          uvPaused = !uvPaused;

          // PWM روی 22 را هم‌اکنون همگام کن
          if (uvPaused) {
            ledcWrite(LED_PWM_CH, 0);
          } else {
            pwmLastBlink = millis();
            pwmBlinkState = true;
            ledPwmDutyTarget = presetToDuty8bit_fromConfig(gPresetMin > 0 ? gPresetMin : 30);
            if (gMode == MODE_CONTINUOUS) {
              ledcWrite(LED_PWM_CH, ledPwmDutyTarget);
            } else {
              ledcWrite(LED_PWM_CH, ledPwmDutyTarget); // از روشن شروع کن
            }
          }

          // همگام‌سازی LED آبی RGB
          if (uvPaused) {
            rgbOff();
            ledBlueState = false;
          } else {
            ledLastBlink = millis();
            if (gMode == MODE_CONTINUOUS) {
              rgbBlue(); ledBlueState = true;
            } else {
              rgbBlue(); ledBlueState = true;
            }
          }

          redrawUvPauseBtn();
        } else if (hit(uvSoundBtn, x, y)) {
          soundMuted = !soundMuted;
          redrawUvSoundBtn();
        }
        break;


      case PAGE_REPEAT_PROMPT:
        if (hit(yesBtn, x, y)) {
          // شروع مجدد از انتخاب نوع تابش
          gPresetMin = 0;
          tpMin = 0; tpSec = 0;
          drawModeSelectPage();
        } else if (hit(noBtn, x, y)) {
          // بازگشت به خانه / منو
          gPresetMin = 0;
          tpMin = 0; tpSec = 0;
          drawModeSelectPage();
        }
        break;


      case PAGE_CALLSERVICE:
      default:
        break;
    }

    delay(180); // debounce سبک
  }
}
