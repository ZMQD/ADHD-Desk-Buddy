#include <Arduino.h>
#include <TFT_eSPI.h>
#include <Preferences.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <WiFi.h>
#include <WebServer.h>
#include <time.h>
#include <pgmspace.h>
#include "ship_assets.h"

// ============================================================================
// DESK BUDDY
// ESP32 DevKit V1 + ILI9341 TFT (320x240) + XPT2046 touch + KY-040 encoder
// Practical productivity companion with a calendar, tasks, focus timer and a spacecraft companion.
// ============================================================================

TFT_eSPI tft = TFT_eSPI();
Preferences prefs;
WebServer buddyServer(80);
bool buddyApiStarted = false;

// ------------------------------ HARDWARE -----------------------------------
static constexpr int PIN_ENC_CLK = 32;
static constexpr int PIN_ENC_DT  = 33;
static constexpr int PIN_ENC_SW  = 25;
static constexpr int SCREEN_W = 320;

// --------------------------- WI-FI / NTP SETUP -----------------------------
// Enter your 2.4 GHz Wi-Fi credentials here. Do not include angle brackets.
// Example: "HomeWiFi" and "your-password"
static const char WIFI_SSID[] = "WIFI NAME";
static const char WIFI_PASSWORD[] = "WIFI PASSWORD";

// India Standard Time is UTC+05:30. POSIX TZ strings use the reversed sign.
static constexpr char WIFI_TIMEZONE[] = "IST-5:30";
static constexpr char NTP_SERVER_1[] = "pool.ntp.org";
static constexpr char NTP_SERVER_2[] = "time.google.com";
static constexpr char NTP_SERVER_3[] = "time.cloudflare.com";
static constexpr uint64_t NTP_VALID_AFTER = 1704067200ULL; // 2024-01-01 UTC
static constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 15000UL;
static constexpr uint32_t NTP_RESYNC_INTERVAL_MS = 21600000UL; // 6 hours

bool wifiStarted = false;
bool wifiWasConnected = false;
bool ntpConfigured = false;
bool ntpHasSynced = false;
uint32_t lastWifiRetryMillis = 0;
uint32_t lastNtpSyncMillis = 0;

// ------------------------------- THEME -------------------------------------
enum ThemeMode : uint8_t { THEME_DARK = 0, THEME_LIGHT = 1 };

struct ThemePalette {
  uint16_t bg;
  uint16_t panel;
  uint16_t panelAlt;
  uint16_t border;
  uint16_t text;
  uint16_t muted;
  uint16_t accent;
  uint16_t accentSoft;
  uint16_t success;
  uint16_t warning;
  uint16_t danger;
  uint16_t buttonText;
};

ThemeMode themeMode = THEME_DARK;
ThemePalette C;

void applyThemePalette() {
  if (themeMode == THEME_LIGHT) {
    C = {
      0xFF7B, // warm ivory background
      0xFFFF, // white card
      0xEF5D, // soft warm grey
      0xC618, // border
      0x2104, // deep ink
      0x6B4D, // secondary ink
      0x625F, // muted violet
      0xE73F, // pale violet
      0x35E7, // green
      0xD5A0, // amber
      0xD986, // red
      0xFFFF
    };
  } else {
    C = {
      0x1083, // deep navy
      0x2108, // panel
      0x294A, // elevated panel
      0x5B5B, // border
      0xFFDB, // warm white
      0xAD55, // muted lavender
      0xB19F, // lavender
      0x4210, // dark accent surface
      0x87EA, // mint
      0xFE40, // gold
      0xF249, // coral
      0xFFFF
    };
  }
}

// ------------------------------- APP STATE ---------------------------------
enum Screen : uint8_t {
  SCREEN_HOME = 0,
  SCREEN_CALENDAR,
  SCREEN_TASKS,
  SCREEN_FOCUS,
  SCREEN_SETTINGS,
  SCREEN_COUNT
};

const char *SCREEN_LABELS[SCREEN_COUNT] = {
  "HOME", "CAL", "TASKS", "FOCUS", "SETUP"
};

Screen currentScreen = SCREEN_HOME;
bool encoderNavMode = true; // true: choose screen; false: choose control
int selectedControl = 0;

const char *TASK_LABELS[3] = {
  "Review today's notes",
  "Solve practice questions",
  "Plan tomorrow"
};
bool taskDone[3] = {false, false, false};

// Desktop-synced task list. The desktop app is the editor; the ESP32 stores
// a compact copy and displays it with paging on the 320x240 screen.
static constexpr uint8_t MAX_SYNC_TASKS = 32;
static constexpr uint8_t TASK_VISIBLE_ROWS = 4;
static constexpr uint32_t TASK_STORE_MAGIC = 0x44425431UL; // "DBT1"
static constexpr uint16_t TASK_STORE_VERSION = 1;
struct __attribute__((packed)) BuddyTask {
  uint32_t id;
  int32_t dayNumber;
  char title[40];
  uint8_t completed;
  uint8_t priority; // 0 low, 1 normal, 2 high
};
struct __attribute__((packed)) BuddyTaskStore {
  uint32_t magic;
  uint16_t version;
  uint16_t count;
  BuddyTask tasks[MAX_SYNC_TASKS];
  uint32_t crc;
};
BuddyTaskStore buddyTaskStore;
bool tasksSyncedFromDesktop = false;
uint8_t taskScrollOffset = 0;

uint16_t focusMinutes = 25;
uint16_t completedSessions = 0;
bool timerRunning = false;
bool timerFinished = false;
uint32_t timerStartMillis = 0;
int pausedSeconds = 25 * 60;
// Cache each timer independently. Only glyphs whose characters changed are repainted.
char lastHomeTimerText[6] = "";
char lastFocusTimerText[6] = "";

// Focus-only starfield. Stars are drawn in reserved margins around the timer,
// never across the digits, status line or controls. Each frame erases only the
// previous 1-pixel trails and draws their new positions (no screen/sprite wipe).
static constexpr uint8_t FOCUS_STAR_COUNT = 24;
static constexpr uint32_t FOCUS_STAR_FRAME_MS = 25UL; // target: 40 FPS
struct FocusStarZone {
  int16_t minX, maxX, minY, maxY;
  int8_t direction; // -1 moves left, +1 moves right
};
struct FocusStar {
  int16_t x, y;
  uint8_t speed, trail, zone, tint;
};
static const FocusStarZone FOCUS_STAR_ZONES[] = {
  {18, 302, 82, 86, -1},   // narrow upper edge of the space window
  {110, 302, 87, 102, -1}, // open area to the right of the panel heading
  {18,  62, 103, 156, +1}, // left side lane beside the centred countdown
  {258, 302, 103, 156, -1},// right side lane beside the centred countdown
  {18,  54, 157, 175, +1}, // left of the status text
  {266, 302, 157, 175, -1},// right of the status text
  {18, 302, 198, 203, -1}  // narrow lower edge above navigation
};
FocusStar focusStars[FOCUS_STAR_COUNT];
bool focusStarfieldActive = false;
uint32_t lastFocusStarFrameAt = 0;

// A second, compact starfield runs vertically down the side gutters of the
// Home screen's YOUR SHIP card. Its X lanes are deliberately outside the
// spacecraft sprite's full dodge range, so trails never overwrite the craft.
static constexpr uint8_t HOME_SHIP_STAR_COUNT = 30;
static constexpr uint32_t HOME_SHIP_STAR_FRAME_MS = 25UL; // 40 FPS target
static constexpr int HOME_STAR_MIN_Y = 62;
static constexpr int HOME_STAR_MAX_Y = 155;
struct HomeShipStar {
  int16_t x, y;
  uint8_t speed, trail, tint;
};
HomeShipStar homeShipStars[HOME_SHIP_STAR_COUNT];
bool homeShipStarfieldActive = false;
uint32_t lastHomeShipStarFrameAt = 0;

bool touchDown = false;
uint16_t touchCal[5] = {0, 0, 0, 0, 0};

uint8_t encoderLastState = 0;
int8_t encoderAccumulator = 0;
bool encoderButtonWasDown = false;
bool encoderLongHandled = false;
uint32_t encoderButtonDownAt = 0;

// -------------------------- DATE / TIME MODEL ------------------------------
struct DateParts {
  int year;
  int month;
  int day;
};

uint64_t clockBaseEpoch = 0;  // seconds since 1970-01-01, local wall clock
uint32_t clockBaseMillis = 0;
uint32_t lastClockCheckpointMillis = 0;
uint32_t lastClockSaveMillis = 0;
bool clockConfigured = false;

int64_t daysFromCivil(int year, int monthValue, int dayValue) {
  unsigned month = (unsigned)monthValue;
  unsigned day = (unsigned)dayValue;
  year -= (month <= 2);
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yoe = (unsigned)(year - era * 400);
  const unsigned doy = (153U * (month + (month > 2 ? (unsigned)-3 : 9U)) + 2U) / 5U + day - 1U;
  const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
  return (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
}

DateParts civilFromDays(int64_t z) {
  z += 719468LL;
  const int64_t era = (z >= 0 ? z : z - 146096LL) / 146097LL;
  const unsigned doe = (unsigned)(z - era * 146097LL);
  const unsigned yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
  int year = (int)yoe + (int)(era * 400LL);
  const unsigned doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
  const unsigned mp = (5U * doy + 2U) / 153U;
  const unsigned day = doy - (153U * mp + 2U) / 5U + 1U;
  const unsigned month = mp + (mp < 10U ? 3U : (unsigned)-9);
  year += (month <= 2U);
  DateParts out = {year, (int)month, (int)day};
  return out;
}

bool isLeapYear(int year) {
  return ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
}

int daysInMonth(int year, int month) {
  static const uint8_t lengths[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  if (month < 1 || month > 12) return 30;
  if (month == 2 && isLeapYear(year)) return 29;
  return lengths[month - 1];
}

int weekdaySundayZero(int year, int month, int day) {
  int64_t value = (daysFromCivil(year, month, day) + 4LL) % 7LL;
  if (value < 0) value += 7;
  return (int)value;
}

uint64_t currentEpochSeconds() {
  return clockBaseEpoch + (uint64_t)((uint32_t)(millis() - clockBaseMillis) / 1000UL);
}

DateParts currentDate() {
  return civilFromDays((int64_t)(currentEpochSeconds() / 86400ULL));
}

int currentHour() { return (int)((currentEpochSeconds() % 86400ULL) / 3600ULL); }
int currentMinute() { return (int)((currentEpochSeconds() % 3600ULL) / 60ULL); }

uint64_t epochFromParts(int year, int month, int day, int hour, int minute) {
  int64_t days = daysFromCivil(year, month, day);
  return (uint64_t)(days * 86400LL + hour * 3600LL + minute * 60LL);
}

void setClock(int year, int month, int day, int hour, int minute) {
  if (year < 2000) year = 2000;
  if (year > 2099) year = 2099;
  if (month < 1) month = 1;
  if (month > 12) month = 12;
  if (day < 1) day = 1;
  int maxDay = daysInMonth(year, month);
  if (day > maxDay) day = maxDay;
  if (hour < 0) hour = 0;
  if (hour > 23) hour = 23;
  if (minute < 0) minute = 0;
  if (minute > 59) minute = 59;
  clockBaseEpoch = epochFromParts(year, month, day, hour, minute);
  clockBaseMillis = millis();
  lastClockCheckpointMillis = clockBaseMillis;
  lastClockSaveMillis = clockBaseMillis;
  clockConfigured = true;
  prefs.putULong64("clock", clockBaseEpoch);
  prefs.putBool("clockSet", true);
}

bool parseBuildTimestamp(uint64_t &result) {
  char monthName[4] = {0};
  int day = 1, year = 2026;
  int hour = 0, minute = 0, second = 0;
  if (sscanf(__DATE__, "%3s %d %d", monthName, &day, &year) != 3) return false;
  if (sscanf(__TIME__, "%d:%d:%d", &hour, &minute, &second) != 3) return false;
  const char *names = "JanFebMarAprMayJunJulAugSepOctNovDec";
  int month = 1;
  for (int i = 0; i < 12; ++i) {
    if (strncmp(monthName, names + i * 3, 3) == 0) { month = i + 1; break; }
  }
  result = epochFromParts(year, month, day, hour, minute) + (uint64_t)second;
  return true;
}

// ---------------------------- CALENDAR EVENTS ------------------------------
static constexpr uint8_t MAX_EVENTS = 12;
static constexpr uint32_t EVENT_STORE_MAGIC = 0x44424B31UL; // "DBK1"
static constexpr uint16_t EVENT_STORE_VERSION = 1;

struct __attribute__((packed)) CalendarEvent {
  int32_t dayNumber;
  uint16_t minuteOfDay;
  char title[20];
  uint8_t active;
};

struct __attribute__((packed)) EventStore {
  uint32_t magic;
  uint16_t version;
  uint16_t count;
  CalendarEvent events[MAX_EVENTS];
  uint32_t crc;
};

EventStore eventStore;
DateParts displayedMonth = {2026, 12, 1};
int selectedDayNumber = 0;
int selectedEventIndex = -1;
int editingEventIndex = -1;

const char *EVENT_PRESETS[] = {
  "Study", "Class", "Revision", "Assignment", "Break", "Personal"
};
static constexpr uint8_t EVENT_PRESET_COUNT = sizeof(EVENT_PRESETS) / sizeof(EVENT_PRESETS[0]);

bool eventEditorOpen = false;
uint8_t eventPreset = 0;
int eventHour = 9;
int eventMinute = 0;
int eventSelectedControl = 0; // title, hour, minute, save, cancel

// ---------------------------- CLOCK EDITOR ---------------------------------
bool clockEditorOpen = false;
int editYear = 2026;
int editMonth = 1;
int editDay = 1;
int editHour = 8;
int editMinute = 0;
int clockSelectedControl = 0; // day, month, year, hour, minute, save, cancel

// --------------------------- SPACE COMPANION --------------------------------
// The previous companion has been fully replaced with selectable spacecraft.
// A five-tap sequence on the ship opens the Space Hangar.
uint8_t selectedShipStyle = 0;
uint8_t hangarSelection = 0;
bool spaceHangarOpen = false;

// The vertical reference sprites fit the Home companion card without
// touching its labels or the adjacent Focus timer card.
static constexpr int SHIP_HOME_MIN_X = 18;
static constexpr int SHIP_HOME_MAX_X = 38;
static constexpr int SHIP_HOME_MIN_Y = 74;
static constexpr int SHIP_HOME_MAX_Y = 82;
int shipHomeX = 28;
int shipHomeY = 76;
int shipFromX = 28;
int shipFromY = 76;
int shipTargetX = 28;
int shipTargetY = 76;
bool shipDodgeActive = false;
uint32_t shipDodgeStartedAt = 0;
uint32_t lastShipFrameAt = 0;
uint32_t lastShipTapAt = 0;
uint32_t shipTapWindowStarted = 0;
uint8_t shipTapCount = 0;
uint8_t shipAnimationFrame = 0;
bool homeShipDrawn = false;

// -------------------------- FUNCTION DECLARATIONS --------------------------
void drawScreen();
void drawEncoderFocus();
void drawHomeShipCompanion(bool force = false);
void updateHomeShipCompanion();
static void redrawHomeShipStarsInRect(int left, int top, int width, int height);
void beginHomeShipStarfield();
void updateHomeShipStarfield();
void triggerShipTouch(uint16_t touchX, uint16_t touchY);
void renderSpaceHangar();
void openSpaceHangar();
void closeSpaceHangar();
void chooseHangarSelection();
void drawTimerDigits(bool force = false);
void drawFocusTimerDigits(bool force = false);
void drawFocusTimerControls();
void drawFocusTimerStatus();
void beginFocusStarfield();
void updateFocusStarfield();
void drawHomeTimerButton();
void drawHomeTimerFooter();
void refreshTimerUI();
void saveTasks();
void saveEvents();
void updateTimer();
void handleEncoder();
void handleTouch();
void openClockEditor();
void openEventEditor(int existingIndex = -1);
void renderCalendar();
void renderEventEditor();
void renderClockEditor();
void loadBuddyTasks();
void saveBuddyTasks();
void startBuddyApi();
void serviceBuddyApi();
int taskCountForDay(int32_t dayNumber);
int taskAtDayOrdinal(int32_t dayNumber, int ordinal);
void drawSyncedTaskRow(uint8_t index, int y);

// -------------------------- WI-FI CLOCK SYNC -------------------------------
bool wifiCredentialsConfigured() {
  return WIFI_SSID[0] != '\0' &&
         strcmp(WIFI_SSID, "YOUR_WIFI_NAME") != 0 &&
         strcmp(WIFI_PASSWORD, "YOUR_WIFI_PASSWORD") != 0;
}

void startWifiTimeSync() {
  if (!wifiCredentialsConfigured()) {
    Serial.println("[WiFi] Add your Wi-Fi name and password near the top of main.cpp.");
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  wifiStarted = true;
  lastWifiRetryMillis = millis();
  Serial.printf("[WiFi] Connecting to '%s'...\n", WIFI_SSID);
}

bool syncDeskClockFromNtp() {
  time_t utcNow = time(nullptr);
  if (utcNow < (time_t)NTP_VALID_AFTER) return false;

  struct tm localTimeInfo;
  if (localtime_r(&utcNow, &localTimeInfo) == nullptr) return false;

  const bool firstSync = !ntpHasSynced;
  setClock(localTimeInfo.tm_year + 1900,
           localTimeInfo.tm_mon + 1,
           localTimeInfo.tm_mday,
           localTimeInfo.tm_hour,
           localTimeInfo.tm_min);

  ntpHasSynced = true;
  lastNtpSyncMillis = millis();

  // On the first NTP sync, move the calendar to the actual current local date.
  // Later resyncs adjust the clock without disturbing a date the user is viewing.
  if (firstSync) {
    DateParts today = currentDate();
    displayedMonth = {today.year, today.month, 1};
    selectedDayNumber = (int)daysFromCivil(today.year, today.month, today.day);
  }

  Serial.printf("[NTP] Clock synchronized: %04d-%02d-%02d %02d:%02d IST\n",
                localTimeInfo.tm_year + 1900,
                localTimeInfo.tm_mon + 1,
                localTimeInfo.tm_mday,
                localTimeInfo.tm_hour,
                localTimeInfo.tm_min);

  if (!eventEditorOpen && !clockEditorOpen) drawScreen();
  return true;
}

void serviceWifiTimeSync() {
  if (!wifiStarted) return;

  if (WiFi.status() == WL_CONNECTED) {
    startBuddyApi();
    if (!ntpConfigured) {
      configTzTime(WIFI_TIMEZONE, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
      ntpConfigured = true;
      Serial.print("[WiFi] Connected. IP address: ");
      Serial.println(WiFi.localIP());
      Serial.println("[NTP] Requesting India Standard Time from internet time servers...");
    }
    wifiWasConnected = true;

    time_t utcNow = time(nullptr);
    bool firstSyncPending = !ntpHasSynced;
    bool resyncDue = ntpHasSynced &&
                     (uint32_t)(millis() - lastNtpSyncMillis) >= NTP_RESYNC_INTERVAL_MS;
    if ((firstSyncPending || resyncDue) && utcNow >= (time_t)NTP_VALID_AFTER) {
      syncDeskClockFromNtp();
    }
  } else {
    if (wifiWasConnected) {
      wifiWasConnected = false;
      ntpConfigured = false;
      // Force a fresh NTP correction as soon as the connection returns.
      lastNtpSyncMillis = millis() - NTP_RESYNC_INTERVAL_MS;
      Serial.println("[WiFi] Connection lost. The saved clock will run until Wi-Fi returns.");
    }
    if ((uint32_t)(millis() - lastWifiRetryMillis) >= WIFI_RETRY_INTERVAL_MS) {
      lastWifiRetryMillis = millis();
      Serial.println("[WiFi] Not connected yet; retrying...");
      WiFi.reconnect();
    }
  }
}

const char *wifiClockStatusText() {
  if (!wifiCredentialsConfigured()) return "Add Wi-Fi credentials in main.cpp";
  if (WiFi.status() == WL_CONNECTED && ntpHasSynced) return "Wi-Fi connected - clock synced";
  if (WiFi.status() == WL_CONNECTED) return "Wi-Fi connected - syncing clock...";
  if (ntpHasSynced) return "Wi-Fi offline - saved clock continues";
  return "Connecting to Wi-Fi for accurate time...";
}


// ------------------------------- DRAW HELPERS ------------------------------
void fillBackground() { tft.fillScreen(C.bg); }

void drawPanel(int x, int y, int w, int h, uint16_t color = 0) {
  if (color == 0) color = C.panel;
  tft.fillRoundRect(x, y, w, h, 7, color);
  tft.drawRoundRect(x, y, w, h, 7, C.border);
}

void drawText(const char *value, int x, int y, uint16_t color = 0, uint8_t font = 1, uint16_t bg = 0) {
  if (color == 0) color = C.text;
  if (bg == 0) bg = C.bg;
  tft.setTextFont(font);
  tft.setTextColor(color, bg);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(value, x, y, font);
}

// Draw a single-line label without allowing it to spill into neighbouring UI.
// The width is measured using the active TFT_eSPI font, then shortened with an
// ellipsis if needed. This is used by the compact calendar and settings views.
void drawTextFit(const char *value, int x, int y, int maxWidth,
                 uint16_t color = 0, uint8_t font = 1, uint16_t bg = 0) {
  if (value == nullptr || maxWidth <= 0) return;
  if (color == 0) color = C.text;
  if (bg == 0) bg = C.bg;

  char fitted[112];
  strncpy(fitted, value, sizeof(fitted) - 1);
  fitted[sizeof(fitted) - 1] = '\0';
  tft.setTextFont(font);
  bool shortened = false;
  while (fitted[0] != '\0' && tft.textWidth(fitted, font) > maxWidth) {
    size_t length = strlen(fitted);
    fitted[length - 1] = '\0';
    shortened = true;
  }
  if (shortened) {
    while (fitted[0] != '\0') {
      char withDots[116];
      snprintf(withDots, sizeof(withDots), "%s...", fitted);
      if (tft.textWidth(withDots, font) <= maxWidth) {
        strncpy(fitted, withDots, sizeof(fitted) - 1);
        fitted[sizeof(fitted) - 1] = '\0';
        break;
      }
      fitted[strlen(fitted) - 1] = '\0';
    }
  }
  tft.setTextColor(color, bg);
  tft.setTextDatum(TL_DATUM);
  tft.drawString(fitted, x, y, font);
}

void drawCentered(const char *value, int x, int y, uint16_t color = 0, uint8_t font = 1, uint16_t bg = 0) {
  if (color == 0) color = C.text;
  if (bg == 0) bg = C.bg;
  tft.setTextFont(font);
  tft.setTextColor(color, bg);
  tft.setTextDatum(MC_DATUM);
  tft.drawString(value, x, y, font);
  tft.setTextDatum(TL_DATUM);
}

void drawPageHeading(const char *title, const char *subtitle) {
  drawTextFit(title, 10, 36, 300, C.text, 2, C.bg);
  drawTextFit(subtitle, 10, 55, 300, C.muted, 1, C.bg);
}

const char *MONTH_NAMES[] = {
  "January", "February", "March", "April", "May", "June",
  "July", "August", "September", "October", "November", "December"
};
const char *MONTH_SHORT[] = {
  "JAN", "FEB", "MAR", "APR", "MAY", "JUN",
  "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"
};
const char *WEEKDAYS[] = {"M", "T", "W", "T", "F", "S", "S"};

// Compact connection indicators beside the clock.
// Wi-Fi is green only while the ESP32 is connected. The clock icon is green
// only after a valid NTP sync has completed during this boot; otherwise it is
// amber to show that the displayed time has not yet been verified online.
void drawWifiStatusIcon(int cx, int cy, bool connected) {
  const uint16_t color = connected ? C.success : C.muted;
  tft.fillRect(cx - 9, cy - 9, 18, 18, C.bg);

  // Three stepped arcs make a small, pixel-friendly Wi-Fi glyph.
  tft.drawLine(cx - 7, cy - 3, cx - 4, cy - 5, color);
  tft.drawLine(cx - 4, cy - 5, cx,     cy - 6, color);
  tft.drawLine(cx,     cy - 6, cx + 4, cy - 5, color);
  tft.drawLine(cx + 4, cy - 5, cx + 7, cy - 3, color);
  tft.drawLine(cx - 4, cy,     cx,     cy - 3, color);
  tft.drawLine(cx,     cy - 3, cx + 4, cy,     color);
  tft.drawLine(cx - 2, cy + 3, cx,     cy + 1, color);
  tft.drawLine(cx,     cy + 1, cx + 2, cy + 3, color);
  tft.fillCircle(cx, cy + 6, 1, color);
}

void drawClockSyncStatusIcon(int cx, int cy, bool synced) {
  const uint16_t color = synced ? C.success : C.warning;
  tft.fillRect(cx - 9, cy - 9, 19, 18, C.bg);

  // Clock face and hands.
  tft.drawCircle(cx - 1, cy - 1, 6, color);
  tft.drawLine(cx - 1, cy - 1, cx - 1, cy - 5, color);
  tft.drawLine(cx - 1, cy - 1, cx + 2, cy + 1, color);

  // A small check mark appears only after NTP has confirmed the clock.
  if (synced) {
    tft.fillRect(cx + 2, cy + 2, 8, 7, C.bg);
    tft.drawLine(cx + 2, cy + 5, cx + 4, cy + 7, C.success);
    tft.drawLine(cx + 4, cy + 7, cx + 9, cy + 1, C.success);
  }
}

void drawHeaderStatusIcons(bool force = false) {
  static bool lastWifiConnected = false;
  static bool lastClockSynced = false;
  static bool hasRendered = false;

  const bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  const bool clockSynced = ntpHasSynced;
  if (!force && hasRendered &&
      wifiConnected == lastWifiConnected && clockSynced == lastClockSynced) {
    return;
  }

  // The icons occupy x=207..248, leaving a clear gap before the right-aligned clock.
  drawWifiStatusIcon(216, 15, wifiConnected);
  drawClockSyncStatusIcon(238, 15, clockSynced);

  lastWifiConnected = wifiConnected;
  lastClockSynced = clockSynced;
  hasRendered = true;
}

void drawHeader() {
  tft.fillRect(0, 0, SCREEN_W, 31, C.bg);
  drawText("DESK BUDDY", 9, 6, C.accent, 2, C.bg);
  drawHeaderStatusIcons(true);
  char timeText[8];
  snprintf(timeText, sizeof(timeText), "%02d:%02d", currentHour(), currentMinute());
  tft.setTextFont(2);
  tft.setTextColor(C.text, C.bg);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(timeText, 311, 6, 2);
  tft.setTextDatum(TL_DATUM);
  tft.drawFastHLine(8, 30, 304, C.border);
}

void drawNavBar() {
  tft.fillRect(0, 213, SCREEN_W, 27, C.bg);
  tft.drawFastHLine(8, 213, 304, C.border);
  const int startX = 8;
  const int itemW = 59;
  const int gap = 3;
  for (int i = 0; i < SCREEN_COUNT; ++i) {
    int x = startX + i * (itemW + gap);
    bool active = ((int)currentScreen == i);
    uint16_t fill = active ? C.accent : C.bg;
    uint16_t outline = active ? C.accent : C.border;
    tft.fillRoundRect(x, 217, itemW, 19, 5, fill);
    tft.drawRoundRect(x, 217, itemW, 19, 5, outline);
    drawCentered(SCREEN_LABELS[i], x + itemW / 2, 226, active ? C.buttonText : C.muted, 1, fill);
    if (active && !encoderNavMode) {
      tft.drawRoundRect(x - 1, 216, itemW + 2, 21, 6, C.warning);
    }
  }
}

// -------------------------- SPACECRAFT SPRITE ART ---------------------------
// Assets are RGB565 arrays in PROGMEM. Do not use a magenta-filled sprite as
// an intermediate transparency buffer: some TFT_eSPI paths can expose the key
// colour on screen. Instead, read flash pixels and push only contiguous runs
// whose colour is not the transparent key. This guarantees that the card's
// existing theme background shows through every transparent pixel.
static void drawTransparentShipImage(int x, int y, int width, int height,
                                     const uint16_t *image) {
  if (!image || width <= 0 || height <= 0 || width > SHIP_SPRITE_W) return;

  uint16_t runPixels[SHIP_SPRITE_W];
  for (int row = 0; row < height; ++row) {
    int col = 0;
    while (col < width) {
      // Skip transparent pixels.
      while (col < width &&
             pgm_read_word(image + row * width + col) == SHIP_TRANSPARENT_KEY) {
        ++col;
      }
      if (col >= width) break;

      const int runStart = col;
      int runLength = 0;
      while (col < width) {
        const uint16_t pixel = pgm_read_word(image + row * width + col);
        if (pixel == SHIP_TRANSPARENT_KEY) break;
        runPixels[runLength++] = pixel;
        ++col;
      }
      if (runLength > 0) {
        tft.pushImage(x + runStart, y + row, runLength, 1, runPixels);
      }
    }
  }
}

void drawShipInHomeSprite(int x, int y) {
  const uint8_t style = selectedShipStyle % SHIP_STYLE_COUNT;
  drawTransparentShipImage(x, y, SHIP_SPRITE_W, SHIP_SPRITE_H,
                            SHIP_HOME_SPRITES[style]);
}

void drawHomeShipCompanion(bool force) {
  if (currentScreen != SCREEN_HOME || spaceHangarOpen) return;
  if (force) homeShipDrawn = false;
  if (!homeShipDrawn) {
    drawShipInHomeSprite(shipHomeX, shipHomeY);
    homeShipDrawn = true;
    lastShipFrameAt = millis();
  }
}

void updateHomeShipCompanion() {
  if (currentScreen != SCREEN_HOME || spaceHangarOpen || eventEditorOpen || clockEditorOpen) return;
  // Keep the idle ship completely still. Only redraw its own small sprite while
  // it is dodging a touch; this avoids a constant repaint shimmer on the Home UI.
  if (!shipDodgeActive) return;
  const uint32_t now = millis();
  if ((uint32_t)(now - lastShipFrameAt) < 25UL) return;
  lastShipFrameAt = now;
  shipAnimationFrame++;

  if (shipDodgeActive) {
    uint32_t elapsed = (uint32_t)(now - shipDodgeStartedAt);
    float t = (elapsed >= 220UL) ? 1.0f : ((float)elapsed / 220.0f);
    float eased = 1.0f - (1.0f - t) * (1.0f - t);
    int nextX = shipFromX + (int)((shipTargetX - shipFromX) * eased);
    int nextY = shipFromY + (int)((shipTargetY - shipFromY) * eased);

    const int oldShipX = shipHomeX;
    const int oldShipY = shipHomeY;
    if (homeShipDrawn) {
      tft.fillRect(oldShipX, oldShipY, SHIP_SPRITE_W, SHIP_SPRITE_H, C.panel);
    }
    shipHomeX = nextX;
    shipHomeY = nextY;
    // Restore any stars that were under transparent parts of the old sprite.
    if (homeShipStarfieldActive) {
      redrawHomeShipStarsInRect(oldShipX, oldShipY, SHIP_SPRITE_W, SHIP_SPRITE_H);
    }
    drawShipInHomeSprite(shipHomeX, shipHomeY);
    homeShipDrawn = true;

    if (elapsed >= 220UL) {
      shipDodgeActive = false;
      shipHomeX = shipTargetX;
      shipHomeY = shipTargetY;
    }
  }
}

void triggerShipTouch(uint16_t touchX, uint16_t touchY) {
  const uint32_t now = millis();
  if ((uint32_t)(now - lastShipTapAt) < 280UL) return;
  lastShipTapAt = now;

  if (shipTapCount == 0 || (uint32_t)(now - shipTapWindowStarted) > 6500UL) {
    shipTapCount = 1;
    shipTapWindowStarted = now;
  } else {
    shipTapCount++;
  }

  if (shipTapCount >= 5) {
    Serial.println("[SPACE] Space Hangar opened.");
    openSpaceHangar();
    return;
  }

  shipFromX = shipHomeX;
  shipFromY = shipHomeY;
  const int centerX = shipHomeX + SHIP_SPRITE_W / 2;
  const int centerY = shipHomeY + SHIP_SPRITE_H / 2;
  // Always dodge sideways, away from the finger, with a small diagonal bank.
  shipTargetX = ((int)touchX < centerX) ? SHIP_HOME_MAX_X : SHIP_HOME_MIN_X;
  shipTargetY = constrain(shipHomeY + (((int)touchY < centerY) ? 5 : -5),
                          SHIP_HOME_MIN_Y, SHIP_HOME_MAX_Y);

  shipDodgeActive = true;
  shipDodgeStartedAt = now;
  lastShipFrameAt = 0;
}

void renderSpaceHangar() {
  fillBackground();
  drawHeader();
  drawPageHeading("SPACE HANGAR", "Four spacecraft. Choose your favourite.");

  tft.fillRoundRect(286, 37, 24, 21, 5, C.panelAlt);
  tft.drawRoundRect(286, 37, 24, 21, 5, C.border);
  tft.drawLine(293, 43, 303, 52, C.text);
  tft.drawLine(303, 43, 293, 52, C.text);

  const int cardX[2] = {10, 162};
  const int cardY[2] = {68, 137};
  for (uint8_t i = 0; i < SHIP_STYLE_COUNT; ++i) {
    const int col = i % 2;
    const int row = i / 2;
    const int x = cardX[col];
    const int y = cardY[row];
    const bool selected = (i == hangarSelection);
    const bool equipped = (i == selectedShipStyle);
    const uint16_t fill = selected ? C.panelAlt : C.panel;
    const uint16_t outline = selected ? C.accent : C.border;

    tft.fillRoundRect(x, y, 148, 64, 6, fill);
    tft.drawRoundRect(x, y, 148, 64, 6, outline);
    if (selected) tft.drawRoundRect(x + 2, y + 2, 144, 60, 5, C.accent);

    // Flash-safe transparent blit: only opaque RGB565 pixels are sent to the
    // TFT, so no magenta colour-key rectangle can appear behind the thumbnail.
    drawTransparentShipImage(x + 5, y + 7, SHIP_THUMB_W, SHIP_THUMB_H,
                              SHIP_THUMB_SPRITES[i]);

    drawTextFit(SHIP_NAMES[i], x + 54, y + 16, 86,
                selected ? C.accent : C.text, 1, fill);
    drawTextFit(SHIP_DESCRIPTIONS[i], x + 54, y + 34, 84,
                C.muted, 1, fill);

    if (equipped) {
      tft.fillCircle(x + 139, y + 53, 3, C.success);
      tft.drawCircle(x + 139, y + 53, 4, C.success);
    }
  }
  drawNavBar();
}

void openSpaceHangar() {
  spaceHangarOpen = true;
  hangarSelection = selectedShipStyle;
  shipTapCount = 0;
  shipDodgeActive = false;
  encoderNavMode = true;
  selectedControl = 0;
  focusStarfieldActive = false;
  renderSpaceHangar();
}

void closeSpaceHangar() {
  spaceHangarOpen = false;
  encoderNavMode = true;
  selectedControl = 0;
  drawScreen();
}

void chooseHangarSelection() {
  selectedShipStyle = hangarSelection % SHIP_STYLE_COUNT;
  prefs.putUChar("shipStyle", selectedShipStyle);
  shipTapCount = 0;
  Serial.printf("[SPACE] Selected craft: %s\n", SHIP_NAMES[selectedShipStyle]);
  closeSpaceHangar();
}

// -------------------------------- STORAGE -----------------------------------
uint32_t crc32Bytes(const uint8_t *data, size_t length) {
  uint32_t crc = 0xFFFFFFFFUL;
  for (size_t i = 0; i < length; ++i) {
    crc ^= data[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      uint32_t mask = (uint32_t)-(int32_t)(crc & 1U);
      crc = (crc >> 1) ^ (0xEDB88320UL & mask);
    }
  }
  return ~crc;
}


void saveBuddyTasks() {
  buddyTaskStore.magic = TASK_STORE_MAGIC;
  buddyTaskStore.version = TASK_STORE_VERSION;
  buddyTaskStore.crc = crc32Bytes((const uint8_t *)&buddyTaskStore, offsetof(BuddyTaskStore, crc));
  prefs.putBytes("syncTasks", &buddyTaskStore, sizeof(buddyTaskStore));
  prefs.putBool("syncSeen", true);
  tasksSyncedFromDesktop = true;
}

void loadBuddyTasks() {
  memset(&buddyTaskStore, 0, sizeof(buddyTaskStore));
  buddyTaskStore.magic = TASK_STORE_MAGIC;
  buddyTaskStore.version = TASK_STORE_VERSION;
  tasksSyncedFromDesktop = prefs.getBool("syncSeen", false);
  if (prefs.getBytesLength("syncTasks") != sizeof(BuddyTaskStore)) return;
  BuddyTaskStore candidate;
  if (prefs.getBytes("syncTasks", &candidate, sizeof(candidate)) != sizeof(candidate)) return;
  uint32_t expected = crc32Bytes((const uint8_t *)&candidate, offsetof(BuddyTaskStore, crc));
  if (candidate.magic != TASK_STORE_MAGIC || candidate.version != TASK_STORE_VERSION ||
      candidate.count > MAX_SYNC_TASKS || candidate.crc != expected) {
    Serial.println("[Tasks] Stored desktop task list failed validation; using an empty list.");
    return;
  }
  const int32_t minDay = (int32_t)daysFromCivil(2000, 1, 1);
  const int32_t maxDay = (int32_t)daysFromCivil(2099, 12, 31);
  for (uint16_t i = 0; i < candidate.count; ++i) {
    const BuddyTask &task = candidate.tasks[i];
    if (task.id == 0 || task.dayNumber < minDay || task.dayNumber > maxDay ||
        task.completed > 1 || task.priority > 2 ||
        memchr(task.title, '\0', sizeof(task.title)) == nullptr || task.title[0] == '\0') {
      Serial.println("[Tasks] Invalid stored task; using an empty list.");
      return;
    }
  }
  buddyTaskStore = candidate;
}

int taskCountForDay(int32_t dayNumber) {
  int count = 0;
  if (!tasksSyncedFromDesktop) return 0;
  for (uint8_t i = 0; i < buddyTaskStore.count; ++i)
    if (buddyTaskStore.tasks[i].dayNumber == dayNumber) count++;
  return count;
}

int taskAtDayOrdinal(int32_t dayNumber, int ordinal) {
  int seen = 0;
  if (!tasksSyncedFromDesktop) return -1;
  for (uint8_t i = 0; i < buddyTaskStore.count; ++i) {
    if (buddyTaskStore.tasks[i].dayNumber == dayNumber) {
      if (seen == ordinal) return i;
      seen++;
    }
  }
  return -1;
}

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

void decodeTaskTitle(char *value) {
  char *readPtr = value;
  char *writePtr = value;
  while (*readPtr) {
    if (*readPtr == '%' && readPtr[1] && readPtr[2]) {
      int hi = hexValue(readPtr[1]);
      int lo = hexValue(readPtr[2]);
      if (hi >= 0 && lo >= 0) {
        char decoded = (char)((hi << 4) | lo);
        if (decoded >= 32 && decoded != '|' && decoded != '\r' && decoded != '\n') *writePtr++ = decoded;
        readPtr += 3;
        continue;
      }
    }
    char c = *readPtr++;
    if (c == '+') c = ' ';
    if ((uint8_t)c >= 32 && c != '|' && c != '\r' && c != '\n') *writePtr++ = c;
  }
  *writePtr = '\0';
}

void handleApiStatus() {
  char response[220];
  String ip = WiFi.localIP().toString();
  snprintf(response, sizeof(response),
           "{\"device\":\"Desk Buddy\",\"ip\":\"%s\",\"tasks\":%u,\"max_tasks\":%u,\"clock_synced\":%s}",
           ip.c_str(), buddyTaskStore.count, MAX_SYNC_TASKS, ntpHasSynced ? "true" : "false");
  buddyServer.send(200, "application/json", response);
}

void handleApiTaskSync() {
  String payload = buddyServer.arg("plain");
  if (payload.length() == 0 || payload.length() > 6144) {
    buddyServer.send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid or oversized body\"}");
    return;
  }
  char *buffer = (char *)malloc(payload.length() + 1);
  if (!buffer) {
    buddyServer.send(503, "application/json", "{\"ok\":false,\"error\":\"Out of memory\"}");
    return;
  }
  memcpy(buffer, payload.c_str(), payload.length() + 1);
  BuddyTaskStore candidate;
  memset(&candidate, 0, sizeof(candidate));
  candidate.magic = TASK_STORE_MAGIC;
  candidate.version = TASK_STORE_VERSION;

  char *saveLine = nullptr;
  char *line = strtok_r(buffer, "\n", &saveLine);
  if (!line) {
    free(buffer);
    buddyServer.send(400, "application/json", "{\"ok\":false,\"error\":\"Missing protocol header\"}");
    return;
  }
  size_t lineLen = strlen(line);
  if (lineLen && line[lineLen - 1] == '\r') line[lineLen - 1] = '\0';
  if (strcmp(line, "DBTASKS1") != 0) {
    free(buffer);
    buddyServer.send(400, "application/json", "{\"ok\":false,\"error\":\"Unsupported task protocol\"}");
    return;
  }

  bool valid = true;
  while ((line = strtok_r(nullptr, "\n", &saveLine)) != nullptr) {
    lineLen = strlen(line);
    if (lineLen && line[lineLen - 1] == '\r') line[lineLen - 1] = '\0';
    if (line[0] == '\0') continue;
    if (candidate.count >= MAX_SYNC_TASKS) { valid = false; break; }

    char *fields[5] = {nullptr, nullptr, nullptr, nullptr, nullptr};
    fields[0] = line;
    uint8_t fieldCount = 1;
    for (char *cursor = line; *cursor && fieldCount < 5; ++cursor) {
      if (*cursor == '|') {
        *cursor = '\0';
        fields[fieldCount++] = cursor + 1;
      }
    }
    if (fieldCount != 5 || !fields[0][0] || !fields[1][0] || !fields[2][0] || !fields[3][0]) { valid = false; break; }

    char *endPtr = nullptr;
    unsigned long id = strtoul(fields[0], &endPtr, 10);
    if (!endPtr || *endPtr || id == 0 || id > 0xFFFFFFFFUL) { valid = false; break; }
    long completed = strtol(fields[1], &endPtr, 10);
    if (!endPtr || *endPtr || (completed != 0 && completed != 1)) { valid = false; break; }
    long priority = strtol(fields[2], &endPtr, 10);
    if (!endPtr || *endPtr || priority < 0 || priority > 2) { valid = false; break; }
    long day = strtol(fields[3], &endPtr, 10);
    if (!endPtr || *endPtr || day < daysFromCivil(2000, 1, 1) || day > daysFromCivil(2099, 12, 31)) { valid = false; break; }

    decodeTaskTitle(fields[4]);
    if (fields[4][0] == '\0' || strlen(fields[4]) >= sizeof(candidate.tasks[0].title)) { valid = false; break; }

    BuddyTask &task = candidate.tasks[candidate.count++];
    task.id = (uint32_t)id;
    task.completed = (uint8_t)completed;
    task.priority = (uint8_t)priority;
    task.dayNumber = (int32_t)day;
    strncpy(task.title, fields[4], sizeof(task.title) - 1);
  }
  free(buffer);
  if (!valid) {
    buddyServer.send(413, "application/json", "{\"ok\":false,\"error\":\"Invalid task row or device limit exceeded\"}");
    return;
  }

  buddyTaskStore = candidate;
  saveBuddyTasks();
  taskScrollOffset = 0;
  Serial.printf("[API] Received %u tasks from desktop app.\n", buddyTaskStore.count);
  if (!eventEditorOpen && !clockEditorOpen) drawScreen();
  char response[100];
  snprintf(response, sizeof(response), "{\"ok\":true,\"received\":%u,\"max_tasks\":%u}", buddyTaskStore.count, MAX_SYNC_TASKS);
  buddyServer.send(200, "application/json", response);
}

void startBuddyApi() {
  if (buddyApiStarted || WiFi.status() != WL_CONNECTED) return;
  buddyServer.on("/api/status", HTTP_GET, handleApiStatus);
  buddyServer.on("/api/tasks", HTTP_POST, handleApiTaskSync);
  buddyServer.onNotFound([]() {
    buddyServer.send(404, "application/json", "{\"error\":\"Not found\"}");
  });
  buddyServer.begin();
  buddyApiStarted = true;
  Serial.println("[API] Desk Buddy task API ready on port 80 (/api/status, /api/tasks).");
}

void serviceBuddyApi() {
  if (buddyApiStarted && WiFi.status() == WL_CONNECTED) buddyServer.handleClient();
}

void saveTasks() {
  uint8_t mask = 0;
  for (uint8_t i = 0; i < 3; ++i) if (taskDone[i]) mask |= (uint8_t)(1U << i);
  prefs.putUChar("tasks", mask);
}

void loadEvents() {
  memset(&eventStore, 0, sizeof(eventStore));
  eventStore.magic = EVENT_STORE_MAGIC;
  eventStore.version = EVENT_STORE_VERSION;
  if (prefs.getBytesLength("events") != sizeof(EventStore)) return;
  EventStore candidate;
  if (prefs.getBytes("events", &candidate, sizeof(candidate)) != sizeof(candidate)) return;
  uint32_t expected = crc32Bytes((const uint8_t *)&candidate, offsetof(EventStore, crc));
  if (candidate.magic != EVENT_STORE_MAGIC || candidate.version != EVENT_STORE_VERSION ||
      candidate.count > MAX_EVENTS || candidate.crc != expected) {
    Serial.println("Event storage invalid; starting with an empty calendar.");
    return;
  }
  uint16_t validCount = 0;
  const int32_t firstAllowedDay = (int32_t)daysFromCivil(2000, 1, 1);
  const int32_t lastAllowedDay = (int32_t)daysFromCivil(2099, 12, 31);
  for (uint8_t i = 0; i < MAX_EVENTS; ++i) {
    const CalendarEvent &event = candidate.events[i];
    if (event.active > 1) return;
    if (event.active) {
      if (event.minuteOfDay >= 1440 || event.dayNumber < firstAllowedDay ||
          event.dayNumber > lastAllowedDay || memchr(event.title, '\0', sizeof(event.title)) == nullptr) {
        Serial.println("Invalid calendar entry; starting with an empty calendar.");
        return;
      }
      validCount++;
    }
  }
  if (validCount != candidate.count) {
    Serial.println("Calendar count mismatch; starting with an empty calendar.");
    return;
  }
  eventStore = candidate;
}

void saveEvents() {
  eventStore.magic = EVENT_STORE_MAGIC;
  eventStore.version = EVENT_STORE_VERSION;
  uint16_t actual = 0;
  for (uint8_t i = 0; i < MAX_EVENTS; ++i) {
    if (eventStore.events[i].active) actual++;
  }
  eventStore.count = actual;
  eventStore.crc = crc32Bytes((const uint8_t *)&eventStore, offsetof(EventStore, crc));
  prefs.putBytes("events", &eventStore, sizeof(eventStore));
}

int findFreeEventSlot() {
  for (uint8_t i = 0; i < MAX_EVENTS; ++i) if (!eventStore.events[i].active) return i;
  return -1;
}

int eventCountForDay(int32_t dayNumber) {
  int count = 0;
  for (uint8_t i = 0; i < MAX_EVENTS; ++i) {
    if (eventStore.events[i].active && eventStore.events[i].dayNumber == dayNumber) count++;
  }
  return count;
}

int eventAtDayOrdinal(int32_t dayNumber, int ordinal) {
  int seen = 0;
  for (uint8_t i = 0; i < MAX_EVENTS; ++i) {
    if (eventStore.events[i].active && eventStore.events[i].dayNumber == dayNumber) {
      if (seen == ordinal) return i;
      seen++;
    }
  }
  return -1;
}

void addCalendarEvent() {
  int slot = editingEventIndex;
  if (slot < 0 || slot >= MAX_EVENTS || !eventStore.events[slot].active) {
    slot = findFreeEventSlot();
  }
  if (slot < 0) {
    Serial.println("Calendar is full (12 events). Delete an event to add another.");
    return;
  }
  CalendarEvent &event = eventStore.events[slot];
  memset(&event, 0, sizeof(event));
  event.dayNumber = selectedDayNumber;
  event.minuteOfDay = (uint16_t)(eventHour * 60 + eventMinute);
  strncpy(event.title, EVENT_PRESETS[eventPreset], sizeof(event.title) - 1);
  event.active = 1;
  saveEvents();
  selectedEventIndex = slot;
  editingEventIndex = -1;
}

void deleteSelectedDateEvent() {
  int count = eventCountForDay(selectedDayNumber);
  if (count <= 0) return;
  int slot = selectedEventIndex;
  if (slot < 0 || slot >= MAX_EVENTS || !eventStore.events[slot].active ||
      eventStore.events[slot].dayNumber != selectedDayNumber) {
    slot = eventAtDayOrdinal(selectedDayNumber, 0);
  }
  if (slot >= 0) {
    eventStore.events[slot].active = 0;
    selectedEventIndex = -1;
    saveEvents();
  }
}

// ------------------------------- TIMER -------------------------------------
int getRemainingSeconds() {
  if (!timerRunning) return pausedSeconds > 0 ? pausedSeconds : 0;
  uint32_t elapsed = (uint32_t)(millis() - timerStartMillis) / 1000UL;
  int remaining = pausedSeconds - (int)elapsed;
  return remaining > 0 ? remaining : 0;
}

// Draw a digital timer by character cell. A second tick normally changes only
// the two seconds digits; the minute digits and colon stay untouched. This avoids
// the wide clear-and-redraw flash that was visible on the ILI9341.
static void drawTimerTextPartial(const char *text, int centerX, int centerY,
                                 int font, int topY, int cellHeight,
                                 char cached[6], bool force) {
  tft.setTextFont(font);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(timerFinished ? C.success : C.text, C.panel);

  int totalWidth = 0;
  int widths[5] = {0, 0, 0, 0, 0};
  for (int i = 0; i < 5; ++i) {
    char glyph[2] = {text[i], '\0'};
    widths[i] = tft.textWidth(glyph, font);
    totalWidth += widths[i];
  }

  int cursorX = centerX - totalWidth / 2;
  for (int i = 0; i < 5; ++i) {
    char glyph[2] = {text[i], '\0'};
    const int glyphWidth = widths[i];
    if (force || cached[i] != text[i]) {
      // Erase only this one character's cell, not the entire countdown area.
      tft.fillRect(cursorX - 1, topY, glyphWidth + 2, cellHeight, C.panel);
      tft.drawString(glyph, cursorX + glyphWidth / 2, centerY, font);
    }
    cursorX += glyphWidth;
  }

  memcpy(cached, text, 5);
  cached[5] = '\0';
  tft.setTextDatum(TL_DATUM);
}

void drawTimerDigits(bool force) {
  int remaining = getRemainingSeconds();
  char buffer[6];
  snprintf(buffer, sizeof(buffer), "%02d:%02d", remaining / 60, remaining % 60);
  // Home timer: compact four-character font, reserved lane left of the button.
  drawTimerTextPartial(buffer, 180, 160, 4, 143, 34, lastHomeTimerText, force);
}

// Focus timer uses the same differential renderer with larger centered glyphs.
// Only changed digit cells are touched; animated star margins remain completely clear.
void drawFocusTimerDigits(bool force) {
  int remaining = getRemainingSeconds();
  char buffer[6];
  snprintf(buffer, sizeof(buffer), "%02d:%02d", remaining / 60, remaining % 60);
  drawTimerTextPartial(buffer, 160, 131, 6, 105, 52, lastFocusTimerText, force);
}

void drawFocusTimerStatus() {
  const char *status = timerFinished
      ? "Session complete. Take a short break."
      : (timerRunning ? "FOCUS SESSION IN PROGRESS" : "Ready when you are.");
  tft.setTextFont(1);
  const int statusWidth = tft.textWidth(status, 1);
  const int clearX = max(18, 160 - (statusWidth / 2) - 4);
  const int clearW = min(284 - (clearX - 18), statusWidth + 8);
  tft.fillRect(clearX, 158, clearW, 17, C.panel);
  drawCentered(status, 160, 166, timerFinished ? C.success : C.muted, 1, C.panel);
}

void drawFocusTimerControls() {
  const uint16_t startColor = timerRunning ? C.warning : C.success;

  tft.fillRoundRect(24, 177, 82, 20, 5, startColor);
  tft.drawRoundRect(24, 177, 82, 20, 5, C.border);
  const char *startLabel = timerRunning ? "PAUSE" : (timerFinished ? "AGAIN" : "START");
  drawCentered(startLabel, 65, 187, C.buttonText, 1, startColor);

  tft.fillRoundRect(118, 177, 82, 20, 5, C.panelAlt);
  tft.drawRoundRect(118, 177, 82, 20, 5, C.border);
  drawCentered("RESET", 159, 187, C.text, 1, C.panelAlt);

  tft.fillRoundRect(212, 177, 82, 20, 5, C.panelAlt);
  tft.drawRoundRect(212, 177, 82, 20, 5, C.border);
  char duration[20];
  snprintf(duration, sizeof(duration), "%u MIN", focusMinutes);
  drawCentered(duration, 253, 187, C.text, 1, C.panelAlt);
}

void drawHomeTimerButton() {
  const uint16_t buttonColor = timerRunning ? C.warning : C.success;
  tft.fillRoundRect(239, 141, 62, 29, 6, buttonColor);
  tft.drawRoundRect(239, 141, 62, 29, 6, C.border);
  const char *label = timerRunning ? "PAUSE" : (timerFinished ? "AGAIN" : "START");
  drawCentered(label, 270, 155, C.buttonText, 1, buttonColor);
}

void drawHomeTimerFooter() {
  tft.fillRect(130, 180, 176, 16, C.panel);
  char footer[32];
  snprintf(footer, sizeof(footer), "%u min focus  |  %u sessions", focusMinutes, completedSessions);
  drawTextFit(footer, 131, 183, 174, C.muted, 1, C.panel);
}

void refreshTimerUI() {
  if (currentScreen == SCREEN_HOME) {
    drawTimerDigits(false);
    drawHomeTimerButton();
    drawHomeTimerFooter();
  } else if (currentScreen == SCREEN_FOCUS) {
    drawFocusTimerDigits(false);
    drawFocusTimerStatus();
    drawFocusTimerControls();
    drawEncoderFocus();
  }
}

void resetTimer() {
  timerRunning = false;
  timerFinished = false;
  pausedSeconds = focusMinutes * 60;
  refreshTimerUI();
}

void toggleTimer() {
  const int previousRemaining = getRemainingSeconds();
  const bool wasFinished = timerFinished;

  if (timerRunning) {
    pausedSeconds = previousRemaining;
    timerRunning = false;
  } else {
    if (timerFinished || pausedSeconds <= 0) {
      pausedSeconds = focusMinutes * 60;
      timerFinished = false;
    }
    timerStartMillis = millis();
    timerRunning = true;
  }

  const bool digitsChanged = (getRemainingSeconds() != previousRemaining) ||
                             (timerFinished != wasFinished);
  // Start/pause normally changes only the button and status. Leave the countdown
  // pixels alone unless the actual displayed time changed (e.g. AGAIN after finish).
  if (currentScreen == SCREEN_HOME) {
    if (digitsChanged) drawTimerDigits(false);
    drawHomeTimerButton();
    drawHomeTimerFooter();
  } else if (currentScreen == SCREEN_FOCUS) {
    if (digitsChanged) drawFocusTimerDigits(false);
    drawFocusTimerStatus();
    drawFocusTimerControls();
    drawEncoderFocus();
  }
}

void updateTimer() {
  if (!timerRunning) return;
  int remaining = getRemainingSeconds();
  if (remaining <= 0) {
    timerRunning = false;
    timerFinished = true;
    pausedSeconds = 0;
    completedSessions++;
    prefs.putUShort("sessions", completedSessions);
      refreshTimerUI();
    Serial.println("Focus session complete.");
    return;
  }

  if (currentScreen == SCREEN_HOME) {
    drawTimerDigits(false);
  } else if (currentScreen == SCREEN_FOCUS) {
    drawFocusTimerDigits(false);
  }
}

// -------------------------- FOCUS STARFIELD --------------------------------
// A lightweight 2D starfield limited to clear strips inside the focus panel.
// The timer and controls stay untouched; only tiny star trails are updated.
static uint8_t focusStarZoneFor(uint8_t index) {
  // Distribute stars across all seven lanes, with a few extra in the broad lanes.
  static const uint8_t assignment[FOCUS_STAR_COUNT] = {
    0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 3,
    3, 3, 3, 4, 4, 5, 5, 6, 6, 6, 6, 6
  };
  return assignment[index % FOCUS_STAR_COUNT];
}

static void spawnFocusStar(FocusStar &star, uint8_t zoneIndex) {
  const FocusStarZone &zone = FOCUS_STAR_ZONES[zoneIndex];
  star.zone = zoneIndex;
  star.speed = (uint8_t)random(1, 4);   // 1..3 pixels per 25 ms frame
  star.trail = (uint8_t)random(2, 5);   // short pixel-art motion streak
  star.tint = (uint8_t)random(0, 3);
  star.y = (int16_t)random(zone.minY, zone.maxY + 1);

  // Keep the entire trail inside its own safe lane at all times.
  int minHead = zone.minX + ((zone.direction > 0) ? (star.trail - 1) : 0);
  int maxHead = zone.maxX - ((zone.direction < 0) ? (star.trail - 1) : 0);
  if (maxHead < minHead) maxHead = minHead;
  star.x = (int16_t)random(minHead, maxHead + 1);
}

static void eraseFocusStar(const FocusStar &star) {
  const FocusStarZone &zone = FOCUS_STAR_ZONES[star.zone];
  const int trailX = (zone.direction < 0)
      ? star.x
      : star.x - star.trail + 1;
  tft.fillRect(trailX, star.y, star.trail, 1, C.panel);
}

static void drawFocusStar(const FocusStar &star) {
  const FocusStarZone &zone = FOCUS_STAR_ZONES[star.zone];
  const int trailX = (zone.direction < 0)
      ? star.x
      : star.x - star.trail + 1;
  const uint16_t trailColor = (star.tint == 0) ? C.muted
                           : (star.tint == 1) ? C.accent
                                              : C.accentSoft;
  const uint16_t headColor = (star.tint == 2) ? C.text : C.accent;
  tft.drawFastHLine(trailX, star.y, star.trail, trailColor);
  tft.drawPixel(star.x, star.y, headColor);
}

void beginFocusStarfield() {
  focusStarfieldActive = true;
  lastFocusStarFrameAt = millis();
  for (uint8_t i = 0; i < FOCUS_STAR_COUNT; ++i) {
    spawnFocusStar(focusStars[i], focusStarZoneFor(i));
  }

  // First frame is drawn once after the static focus UI has been rendered.
  tft.startWrite();
  for (uint8_t i = 0; i < FOCUS_STAR_COUNT; ++i) drawFocusStar(focusStars[i]);
  tft.endWrite();
}

void updateFocusStarfield() {
  if (!focusStarfieldActive || currentScreen != SCREEN_FOCUS ||
      eventEditorOpen || clockEditorOpen || spaceHangarOpen) return;

  const uint32_t now = millis();
  if ((uint32_t)(now - lastFocusStarFrameAt) < FOCUS_STAR_FRAME_MS) return;
  // Do not try to catch up with a burst of frames after another task ran long.
  lastFocusStarFrameAt = now;

  tft.startWrite();

  // Erase all old trails first, then draw all new trails. This avoids stars
  // accidentally erasing one another when their paths cross.
  for (uint8_t i = 0; i < FOCUS_STAR_COUNT; ++i) eraseFocusStar(focusStars[i]);

  for (uint8_t i = 0; i < FOCUS_STAR_COUNT; ++i) {
    FocusStar &star = focusStars[i];
    const FocusStarZone &zone = FOCUS_STAR_ZONES[star.zone];
    star.x += zone.direction * star.speed;

    const bool exited = (zone.direction < 0)
        ? (star.x < zone.minX)
        : (star.x > zone.maxX);
    if (exited) spawnFocusStar(star, star.zone);
    drawFocusStar(star);
  }

  tft.endWrite();
}

// ---------------------- HOME SHIP VERTICAL STARFIELD -----------------------
// Stars travel through the entire YOUR SHIP card, not just narrow side gutters.
// Each star pixel checks the spacecraft's RGB565 transparency mask: opaque ship
// pixels stay in the foreground, while stars remain visible through transparent
// gaps and around the silhouette. This is a true background/foreground composite.
static bool homeShipPixelIsTransparent(int x, int y) {
  if (x < shipHomeX || x >= shipHomeX + SHIP_SPRITE_W ||
      y < shipHomeY || y >= shipHomeY + SHIP_SPRITE_H) return true;

  const uint8_t style = selectedShipStyle % SHIP_STYLE_COUNT;
  const uint16_t *sprite = SHIP_HOME_SPRITES[style];
  const int sx = x - shipHomeX;
  const int sy = y - shipHomeY;
  const uint16_t pixel = pgm_read_word(sprite + sy * SHIP_SPRITE_W + sx);
  return pixel == SHIP_TRANSPARENT_KEY;
}

static uint16_t homeShipStarTrailColor(const HomeShipStar &star) {
  return (star.tint == 0) ? C.muted
       : (star.tint == 1) ? C.accent
                          : C.accentSoft;
}

static void spawnHomeShipStar(HomeShipStar &star) {
  star.x = (int16_t)random(12, 108); // full width of the companion card
  star.y = (int16_t)random(HOME_STAR_MIN_Y + 3, HOME_STAR_MAX_Y + 1);
  star.speed = (uint8_t)random(1, 4);  // 1..3 px per 25ms frame
  star.trail = (uint8_t)random(2, 5);  // vertical tail, 2..4 pixels
  star.tint = (uint8_t)random(0, 3);
}

static void drawHomeShipStarPixel(int x, int y, uint16_t color) {
  // Clip to the panel's inner bounds and skip opaque spacecraft pixels.
  if (x < 10 || x > 109 || y < HOME_STAR_MIN_Y || y > HOME_STAR_MAX_Y) return;
  if (homeShipPixelIsTransparent(x, y)) tft.drawPixel(x, y, color);
}

static void eraseHomeShipStar(const HomeShipStar &star) {
  const int trailTop = star.y - star.trail + 1;
  for (int i = 0; i < star.trail; ++i) {
    const int py = trailTop + i;
    drawHomeShipStarPixel(star.x, py, C.panel);
  }
}

static void drawHomeShipStar(const HomeShipStar &star) {
  const int trailTop = star.y - star.trail + 1;
  const uint16_t trailColor = homeShipStarTrailColor(star);
  const uint16_t headColor = (star.tint == 2) ? C.text : C.accent;
  for (int i = 0; i < star.trail; ++i) {
    const int py = trailTop + i;
    drawHomeShipStarPixel(star.x, py, (py == star.y) ? headColor : trailColor);
  }
}

// When a ship dodges, its old rectangular sprite area is cleared. Recompose any
// currently active star trails in that old rectangle before drawing the ship at
// its new position. That prevents background trails disappearing after a dodge.
static void redrawHomeShipStarsInRect(int left, int top, int width, int height) {
  const int right = left + width - 1;
  const int bottom = top + height - 1;
  for (uint8_t i = 0; i < HOME_SHIP_STAR_COUNT; ++i) {
    const HomeShipStar &star = homeShipStars[i];
    const int trailTop = star.y - star.trail + 1;
    const uint16_t trailColor = homeShipStarTrailColor(star);
    const uint16_t headColor = (star.tint == 2) ? C.text : C.accent;
    for (int k = 0; k < star.trail; ++k) {
      const int py = trailTop + k;
      if (star.x >= left && star.x <= right && py >= top && py <= bottom &&
          homeShipPixelIsTransparent(star.x, py)) {
        tft.drawPixel(star.x, py, (py == star.y) ? headColor : trailColor);
      }
    }
  }
}

void beginHomeShipStarfield() {
  homeShipStarfieldActive = true;
  lastHomeShipStarFrameAt = millis();
  for (uint8_t i = 0; i < HOME_SHIP_STAR_COUNT; ++i) {
    spawnHomeShipStar(homeShipStars[i]);
  }
  tft.startWrite();
  for (uint8_t i = 0; i < HOME_SHIP_STAR_COUNT; ++i) {
    drawHomeShipStar(homeShipStars[i]);
  }
  tft.endWrite();
}

void updateHomeShipStarfield() {
  if (!homeShipStarfieldActive || currentScreen != SCREEN_HOME ||
      spaceHangarOpen || eventEditorOpen || clockEditorOpen) return;

  const uint32_t now = millis();
  if ((uint32_t)(now - lastHomeShipStarFrameAt) < HOME_SHIP_STAR_FRAME_MS) return;
  lastHomeShipStarFrameAt = now;

  tft.startWrite();
  // Erase all old trails first, then advance and draw every star through the
  // sprite's transparency mask so the craft remains in front of the starfield.
  for (uint8_t i = 0; i < HOME_SHIP_STAR_COUNT; ++i) {
    eraseHomeShipStar(homeShipStars[i]);
  }
  for (uint8_t i = 0; i < HOME_SHIP_STAR_COUNT; ++i) {
    HomeShipStar &star = homeShipStars[i];
    star.y += star.speed;
    if (star.y > HOME_STAR_MAX_Y) spawnHomeShipStar(star);
    drawHomeShipStar(star);
  }
  tft.endWrite();
}

// ------------------------------ HOME SCREEN -------------------------------
void drawHome() {
  drawPanel(8, 37, 104, 170);
  drawCentered("YOUR SHIP", 60, 48, C.accent, 1, C.panel);
  beginHomeShipStarfield();
  drawHomeShipCompanion(true);
  drawCentered("TAP TO DODGE", 60, 157, C.muted, 1, C.panel);
  drawCentered("5 TAPS: HANGAR", 60, 171, C.muted, 1, C.panel);
  drawTextFit(SHIP_NAMES[selectedShipStyle], 15, 188, 90, C.accent, 1, C.panel);

  drawPanel(120, 37, 192, 78);
  drawText("TODAY", 131, 45, C.accent, 1, C.panel);
  DateParts today = currentDate();
  char dateLine[26];
  snprintf(dateLine, sizeof(dateLine), "%02d %s %04d", today.day, MONTH_SHORT[today.month - 1], today.year);
  drawText(dateLine, 131, 60, C.text, 2, C.panel);
  char activity[34];
  int32_t todayNumber = (int32_t)daysFromCivil(today.year, today.month, today.day);
  int events = eventCountForDay(todayNumber);
  int openTasks = 0;
  if (tasksSyncedFromDesktop) {
    for (uint8_t i = 0; i < buddyTaskStore.count; ++i)
      if (!buddyTaskStore.tasks[i].completed && buddyTaskStore.tasks[i].dayNumber == todayNumber) openTasks++;
  } else {
    openTasks = 3 - (int)taskDone[0] - (int)taskDone[1] - (int)taskDone[2];
  }
  snprintf(activity, sizeof(activity), "%d tasks left  |  %d events", openTasks, events);
  drawText(activity, 131, 88, C.muted, 1, C.panel);
  if (!clockConfigured) drawText("Set your clock in Settings", 131, 101, C.warning, 1, C.panel);
  else drawText("Tap to open calendar", 131, 101, C.muted, 1, C.panel);

  drawPanel(120, 122, 192, 85);
  drawText("FOCUS TIMER", 131, 130, C.accent, 1, C.panel);
  drawTimerDigits(true);
  drawHomeTimerButton();
  drawHomeTimerFooter();
}

// ----------------------------- TASKS SCREEN -------------------------------
void drawTaskRow(uint8_t index, int y) {
  drawPanel(12, y, 296, 28);
  uint16_t checkColor = taskDone[index] ? C.success : C.border;
  tft.drawRoundRect(22, y + 5, 18, 18, 4, checkColor);
  if (taskDone[index]) {
    tft.drawLine(25, y + 14, 30, y + 19, C.success);
    tft.drawLine(30, y + 19, 37, y + 9, C.success);
  }
  drawText(TASK_LABELS[index], 49, y + 8, taskDone[index] ? C.muted : C.text, 1, C.panel);
}

void drawSyncedTaskRow(uint8_t index, int y) {
  if (index >= buddyTaskStore.count) return;
  const BuddyTask &task = buddyTaskStore.tasks[index];
  drawPanel(12, y, 296, 28);
  uint16_t priorityColor = task.priority == 2 ? C.danger : (task.priority == 1 ? C.warning : C.muted);
  tft.fillRoundRect(17, y + 6, 3, 16, 1, priorityColor);
  uint16_t checkColor = task.completed ? C.success : C.border;
  tft.drawRoundRect(25, y + 5, 18, 18, 4, checkColor);
  if (task.completed) {
    tft.drawLine(28, y + 14, 33, y + 19, C.success);
    tft.drawLine(33, y + 19, 40, y + 9, C.success);
  }
  char title[30];
  strncpy(title, task.title, sizeof(title) - 1);
  title[sizeof(title) - 1] = '\0';
  if (strlen(task.title) > sizeof(title) - 1) strcpy(title + sizeof(title) - 4, "...");
  drawText(title, 51, y + 8, task.completed ? C.muted : C.text, 1, C.panel);
  DateParts due = civilFromDays(task.dayNumber);
  char dueText[10];
  snprintf(dueText, sizeof(dueText), "%02d %s", due.day, MONTH_SHORT[due.month - 1]);
  drawText(dueText, 251, y + 8, C.muted, 1, C.panel);
}

void drawTasks() {
  drawPageHeading("TASKS", tasksSyncedFromDesktop ? "Synced from your desktop app." : "Connect the desktop app to add tasks.");
  if (tasksSyncedFromDesktop) {
    char countText[25];
    uint8_t done = 0;
    for (uint8_t i = 0; i < buddyTaskStore.count; ++i) if (buddyTaskStore.tasks[i].completed) done++;
    snprintf(countText, sizeof(countText), "%u / %u done", done, buddyTaskStore.count);
    drawText(countText, 236, 66, C.accent, 1, C.bg);
    if (buddyTaskStore.count == 0) {
      drawPanel(12, 83, 296, 90);
      drawCentered("No tasks yet", 160, 115, C.text, 2, C.panel);
      drawCentered("Add tasks in the desktop app", 160, 139, C.muted, 1, C.panel);
    } else {
      uint8_t maxOffset = buddyTaskStore.count > TASK_VISIBLE_ROWS ? buddyTaskStore.count - TASK_VISIBLE_ROWS : 0;
      if (taskScrollOffset > maxOffset) taskScrollOffset = maxOffset;
      for (uint8_t row = 0; row < TASK_VISIBLE_ROWS; ++row) {
        uint8_t index = taskScrollOffset + row;
        if (index < buddyTaskStore.count) drawSyncedTaskRow(index, 78 + row * 31);
      }
      char page[28];
      snprintf(page, sizeof(page), "%u-%u OF %u", taskScrollOffset + 1,
               min((int)taskScrollOffset + TASK_VISIBLE_ROWS, (int)buddyTaskStore.count), buddyTaskStore.count);
      drawText(page, 20, 204, C.muted, 1, C.bg);
      tft.fillRoundRect(205, 201, 42, 11, 3, C.panelAlt);
      tft.fillRoundRect(254, 201, 52, 11, 3, C.panelAlt);
      drawCentered("UP", 226, 206, taskScrollOffset > 0 ? C.text : C.muted, 1, C.panelAlt);
      drawCentered("MORE", 280, 206, taskScrollOffset + TASK_VISIBLE_ROWS < buddyTaskStore.count ? C.text : C.muted, 1, C.panelAlt);
    }
  } else {
    drawTaskRow(0, 78);
    drawTaskRow(1, 109);
    drawTaskRow(2, 140);
    drawPanel(12, 174, 296, 30);
    drawCentered("Open the Desk Buddy desktop app to sync", 160, 189, C.muted, 1, C.panel);
  }
}

void toggleTask(uint8_t index) {
  if (tasksSyncedFromDesktop) {
    uint8_t absoluteIndex = taskScrollOffset + index;
    if (absoluteIndex >= buddyTaskStore.count) return;
    buddyTaskStore.tasks[absoluteIndex].completed = !buddyTaskStore.tasks[absoluteIndex].completed;
    saveBuddyTasks();
    if (currentScreen == SCREEN_TASKS) {
      drawSyncedTaskRow(absoluteIndex, 78 + index * 31);
      drawTasks();
      drawNavBar();
      drawEncoderFocus();
    }
    return;
  }
  if (index >= 3) return;
  taskDone[index] = !taskDone[index];
  saveTasks();
  if (currentScreen == SCREEN_TASKS) {
    drawTasks();
    drawNavBar();
    drawEncoderFocus();
  } else if (currentScreen == SCREEN_HOME) {
    drawScreen();
  }
}

// ---------------------------- CALENDAR SCREEN -----------------------------
void drawMonthGrid() {
  char monthLabel[24];
  snprintf(monthLabel, sizeof(monthLabel), "%s %04d", MONTH_NAMES[displayedMonth.month - 1], displayedMonth.year);
  drawPanel(12, 62, 296, 101);
  tft.fillRoundRect(18, 67, 23, 17, 4, C.panelAlt);
  tft.fillRoundRect(279, 67, 23, 17, 4, C.panelAlt);
  drawCentered("<", 29, 75, C.text, 1, C.panelAlt);
  drawCentered(">", 290, 75, C.text, 1, C.panelAlt);
  drawTextFit(monthLabel, 49, 67, 222, C.text, 2, C.panel);

  const int gridX = 17;
  const int colW = 41;
  const int topY = 96;
  for (int col = 0; col < 7; ++col) {
    drawCentered(WEEKDAYS[col], gridX + col * colW + colW / 2, 90, C.muted, 1, C.panel);
  }

  int firstWeekday = weekdaySundayZero(displayedMonth.year, displayedMonth.month, 1);
  int mondayOffset = (firstWeekday + 6) % 7;
  int monthLength = daysInMonth(displayedMonth.year, displayedMonth.month);
  DateParts today = currentDate();
  int todayNum = (int)daysFromCivil(today.year, today.month, today.day);

  for (int day = 1; day <= monthLength; ++day) {
    int index = mondayOffset + day - 1;
    int row = index / 7;
    int col = index % 7;
    int x = gridX + col * colW;
    int y = topY + row * 11;
    int32_t number = (int32_t)daysFromCivil(displayedMonth.year, displayedMonth.month, day);
    bool selected = number == selectedDayNumber;
    bool todayCell = number == todayNum;
    uint16_t fill = selected ? C.accent : C.panel;
    if (selected) tft.fillRoundRect(x + 2, y, 36, 11, 3, fill);
    else if (todayCell) tft.drawRoundRect(x + 2, y, 36, 11, 3, C.success);
    tft.setTextFont(1);
    tft.setTextColor(selected ? C.buttonText : C.text, fill);
    tft.setTextDatum(MC_DATUM);
    char dayText[3];
    snprintf(dayText, sizeof(dayText), "%d", day);
    tft.drawString(dayText, x + 20, y + 5, 1);
    tft.setTextDatum(TL_DATUM);
    int dayTasks = taskCountForDay(number);
    int dayEvents = eventCountForDay(number);
    if (dayTasks > 0) tft.fillCircle(x + 31, y + 8, 1, selected ? C.buttonText : C.success);
    if (dayEvents > 0) tft.fillCircle(x + 35, y + 8, 1, selected ? C.buttonText : C.warning);
  }
}

void drawSelectedDayAgenda() {
  // Reserve the right edge for the Add/Delete controls. All text is clipped to
  // the remaining content width, so long desktop task names cannot spill out.
  drawPanel(12, 166, 296, 42);
  DateParts selected = civilFromDays(selectedDayNumber);
  int taskCount = taskCountForDay(selectedDayNumber);
  int eventCount = eventCountForDay(selectedDayNumber);

  char heading[44];
  snprintf(heading, sizeof(heading), "%02d %s  |  %d TASK%s",
           selected.day, MONTH_SHORT[selected.month - 1], taskCount,
           taskCount == 1 ? "" : "S");
  drawTextFit(heading, 21, 171, 237, C.accent, 1, C.panel);

  int lineY = 183;
  int shown = 0;
  const int maxLines = 1;
  for (int ordinal = 0; ordinal < taskCount && shown < maxLines; ++ordinal) {
    int idx = taskAtDayOrdinal(selectedDayNumber, ordinal);
    if (idx < 0) continue;
    char line[64];
    snprintf(line, sizeof(line), "%c %s",
             buddyTaskStore.tasks[idx].completed ? '+' : '-',
             buddyTaskStore.tasks[idx].title);
    drawTextFit(line, 21, lineY,
                237, buddyTaskStore.tasks[idx].completed ? C.muted : C.text, 1, C.panel);
    lineY += 11;
    shown++;
  }

  if (taskCount > shown && shown < maxLines) {
    char more[32];
    snprintf(more, sizeof(more), "+ %d more task%s", taskCount - shown,
             taskCount - shown == 1 ? "" : "s");
    drawTextFit(more, 21, lineY, 237, C.muted, 1, C.panel);
  } else if (shown == 0 && eventCount > 0) {
    int idx = eventAtDayOrdinal(selectedDayNumber, 0);
    if (idx >= 0) {
      char line[64];
      snprintf(line, sizeof(line), "%02u:%02u  %s",
               eventStore.events[idx].minuteOfDay / 60,
               eventStore.events[idx].minuteOfDay % 60,
               eventStore.events[idx].title);
      drawTextFit(line, 21, lineY, 237, C.text, 1, C.panel);
      selectedEventIndex = idx;
    }
  } else if (shown == 0) {
    drawTextFit("Nothing scheduled for this date", 21, lineY, 237, C.muted, 1, C.panel);
  } else if (eventCount > 0 && lineY <= 195) {
    char eventLine[32];
    snprintf(eventLine, sizeof(eventLine), "+ %d event%s", eventCount,
             eventCount == 1 ? "" : "s");
    drawTextFit(eventLine, 21, lineY, 237, C.warning, 1, C.panel);
  }

  tft.fillRoundRect(270, 170, 28, 16, 4, C.accent);
  drawCentered("+", 284, 178, C.buttonText, 1, C.accent);
  tft.fillRoundRect(270, 189, 28, 16, 4, C.panelAlt);
  drawCentered("DEL", 284, 197, eventCount > 0 ? C.danger : C.muted, 1, C.panelAlt);
}
void renderCalendar() {
  drawPageHeading("CALENDAR", "Month view  |  Green = tasks  |  Gold = events");
  drawMonthGrid();
  drawSelectedDayAgenda();
}

void changeDisplayedMonth(int direction) {
  displayedMonth.month += direction;
  if (displayedMonth.month < 1) { displayedMonth.month = 12; displayedMonth.year--; }
  if (displayedMonth.month > 12) { displayedMonth.month = 1; displayedMonth.year++; }
  if (displayedMonth.year < 2000) displayedMonth.year = 2000;
  if (displayedMonth.year > 2099) displayedMonth.year = 2099;
  int d = civilFromDays(selectedDayNumber).day;
  if (d > daysInMonth(displayedMonth.year, displayedMonth.month)) d = daysInMonth(displayedMonth.year, displayedMonth.month);
  selectedDayNumber = (int)daysFromCivil(displayedMonth.year, displayedMonth.month, d);
  selectedEventIndex = -1;
  renderCalendar();
  drawNavBar();
  drawEncoderFocus();
}

void selectCalendarDayAt(uint16_t x, uint16_t y) {
  const int gridX = 17, colW = 41, topY = 96;
  if (x < gridX || x >= gridX + colW * 7 || y < topY || y >= topY + 66) return;
  int col = (x - gridX) / colW;
  int row = (y - topY) / 11;
  int cell = row * 7 + col;
  int firstWeekday = weekdaySundayZero(displayedMonth.year, displayedMonth.month, 1);
  int mondayOffset = (firstWeekday + 6) % 7;
  int day = cell - mondayOffset + 1;
  if (day < 1 || day > daysInMonth(displayedMonth.year, displayedMonth.month)) return;
  selectedDayNumber = (int)daysFromCivil(displayedMonth.year, displayedMonth.month, day);
  selectedEventIndex = -1;
  renderCalendar();
  drawNavBar();
  drawEncoderFocus();
}

// --------------------------- EVENT EDITOR VIEW -----------------------------
void openEventEditor(int existingIndex) {
  if (existingIndex < 0 && findFreeEventSlot() < 0) {
    Serial.println("Calendar full. Remove an event before adding another.");
    return;
  }
  editingEventIndex = existingIndex;
  eventPreset = 0;
  eventHour = 9;
  eventMinute = 0;
  if (existingIndex >= 0 && existingIndex < MAX_EVENTS && eventStore.events[existingIndex].active) {
    CalendarEvent &existing = eventStore.events[existingIndex];
    for (uint8_t i = 0; i < EVENT_PRESET_COUNT; ++i) {
      if (strcmp(existing.title, EVENT_PRESETS[i]) == 0) { eventPreset = i; break; }
    }
    eventHour = existing.minuteOfDay / 60;
    eventMinute = existing.minuteOfDay % 60;
  }
  eventSelectedControl = 0;
  eventEditorOpen = true;
  encoderNavMode = false;
  renderEventEditor();
}

void renderEventEditor() {
  fillBackground();
  drawHeader();
  drawPageHeading(editingEventIndex >= 0 ? "EDIT EVENT" : "NEW EVENT", "Choose a label and time for this day.");
  drawPanel(12, 77, 296, 112);

  drawText("TITLE", 25, 88, C.muted, 1, C.panel);
  drawPanel(22, 101, 272, 27, eventSelectedControl == 0 ? C.accentSoft : C.panelAlt);
  drawText(EVENT_PRESETS[eventPreset], 34, 108, eventSelectedControl == 0 ? C.text : C.text, 2,
           eventSelectedControl == 0 ? C.accentSoft : C.panelAlt);

  drawText("TIME", 25, 137, C.muted, 1, C.panel);
  char timeBuffer[8];
  snprintf(timeBuffer, sizeof(timeBuffer), "%02d:%02d", eventHour, eventMinute);
  drawPanel(22, 149, 119, 28, eventSelectedControl == 1 || eventSelectedControl == 2 ? C.accentSoft : C.panelAlt);
  drawText(timeBuffer, 37, 155, C.text, 2, (eventSelectedControl == 1 || eventSelectedControl == 2) ? C.accentSoft : C.panelAlt);
  drawTextFit("ROTATE / PRESS", 151, 156, 143, C.muted, 1, C.panel);

  tft.fillRoundRect(155, 179, 65, 25, 5, eventSelectedControl == 3 ? C.success : C.panelAlt);
  drawCentered("SAVE", 187, 192, eventSelectedControl == 3 ? C.buttonText : C.text, 1,
               eventSelectedControl == 3 ? C.success : C.panelAlt);
  tft.fillRoundRect(229, 179, 65, 25, 5, eventSelectedControl == 4 ? C.danger : C.panelAlt);
  drawCentered("CANCEL", 261, 192, eventSelectedControl == 4 ? C.buttonText : C.text, 1,
               eventSelectedControl == 4 ? C.danger : C.panelAlt);
  drawNavBar();
}

void activateEventEditorControl() {
  if (eventSelectedControl == 0) eventPreset = (uint8_t)((eventPreset + 1U) % EVENT_PRESET_COUNT);
  else if (eventSelectedControl == 1) eventHour = (eventHour + 1) % 24;
  else if (eventSelectedControl == 2) eventMinute = (eventMinute + 5) % 60;
  else if (eventSelectedControl == 3) {
    addCalendarEvent();
    eventEditorOpen = false;
    editingEventIndex = -1;
    encoderNavMode = true;
    currentScreen = SCREEN_CALENDAR;
    drawScreen();
    return;
  } else {
    eventEditorOpen = false;
    editingEventIndex = -1;
    encoderNavMode = true;
    currentScreen = SCREEN_CALENDAR;
    drawScreen();
    return;
  }
  renderEventEditor();
}

// ----------------------------- CLOCK EDITOR -------------------------------
void openClockEditor() {
  DateParts now = currentDate();
  editYear = now.year;
  editMonth = now.month;
  editDay = now.day;
  editHour = currentHour();
  editMinute = currentMinute();
  clockSelectedControl = 0;
  clockEditorOpen = true;
  encoderNavMode = false;
  renderClockEditor();
}

void adjustClockField(int field, int direction) {
  if (field == 0) {
    editDay += direction;
    if (editDay < 1) editDay = daysInMonth(editYear, editMonth);
    if (editDay > daysInMonth(editYear, editMonth)) editDay = 1;
  } else if (field == 1) {
    editMonth += direction;
    if (editMonth < 1) editMonth = 12;
    if (editMonth > 12) editMonth = 1;
    if (editDay > daysInMonth(editYear, editMonth)) editDay = daysInMonth(editYear, editMonth);
  } else if (field == 2) {
    editYear += direction;
    if (editYear < 2000) editYear = 2099;
    if (editYear > 2099) editYear = 2000;
    if (editDay > daysInMonth(editYear, editMonth)) editDay = daysInMonth(editYear, editMonth);
  } else if (field == 3) {
    editHour += direction;
    if (editHour < 0) editHour = 23;
    if (editHour > 23) editHour = 0;
  } else if (field == 4) {
    editMinute += direction * 5;
    while (editMinute < 0) editMinute += 60;
    editMinute %= 60;
  }
}

void renderClockEditor() {
  fillBackground();
  drawHeader();
  drawPageHeading("SET DATE & TIME", "Manual local clock setup.");
  drawPanel(12, 76, 296, 111);

  char dateText[18];
  snprintf(dateText, sizeof(dateText), "%02d / %02d / %04d", editDay, editMonth, editYear);
  char timeText[12];
  snprintf(timeText, sizeof(timeText), "%02d : %02d", editHour, editMinute);

  drawText("DATE  (DAY / MONTH / YEAR)", 24, 87, C.muted, 1, C.panel);
  uint16_t dateFill = clockSelectedControl <= 2 ? C.accentSoft : C.panelAlt;
  uint16_t timeFill = (clockSelectedControl == 3 || clockSelectedControl == 4) ? C.accentSoft : C.panelAlt;
  drawPanel(23, 101, 272, 25, dateFill);
  drawCentered(dateText, 151, 113, C.text, 2, dateFill);
  tft.fillRoundRect(239, 103, 23, 21, 4, C.panel);
  tft.fillRoundRect(267, 103, 23, 21, 4, C.panel);
  drawCentered("-", 250, 113, C.text, 2, C.panel);
  drawCentered("+", 278, 113, C.text, 2, C.panel);
  drawText("TIME  (24-HOUR)", 24, 135, C.muted, 1, C.panel);
  drawPanel(23, 148, 272, 25, timeFill);
  drawCentered(timeText, 151, 160, C.text, 2, timeFill);
  tft.fillRoundRect(239, 150, 23, 21, 4, C.panel);
  tft.fillRoundRect(267, 150, 23, 21, 4, C.panel);
  drawCentered("-", 250, 160, C.text, 2, C.panel);
  drawCentered("+", 278, 160, C.text, 2, C.panel);

  tft.fillRoundRect(155, 179, 65, 25, 5, clockSelectedControl == 5 ? C.success : C.panelAlt);
  drawCentered("SAVE", 187, 192, clockSelectedControl == 5 ? C.buttonText : C.text, 1,
               clockSelectedControl == 5 ? C.success : C.panelAlt);
  tft.fillRoundRect(229, 179, 65, 25, 5, clockSelectedControl == 6 ? C.danger : C.panelAlt);
  drawCentered("CANCEL", 261, 192, clockSelectedControl == 6 ? C.buttonText : C.text, 1,
               clockSelectedControl == 6 ? C.danger : C.panelAlt);
  drawTextFit("Press to change · rotate to move", 18, 207, 284, C.muted, 1, C.bg);
}

void activateClockEditorControl() {
  if (clockSelectedControl <= 4) {
    adjustClockField(clockSelectedControl, 1);
  } else if (clockSelectedControl == 5) {
    setClock(editYear, editMonth, editDay, editHour, editMinute);
    selectedDayNumber = (int)daysFromCivil(editYear, editMonth, editDay);
    displayedMonth.year = editYear;
    displayedMonth.month = editMonth;
    clockEditorOpen = false;
    encoderNavMode = true;
    currentScreen = SCREEN_SETTINGS;
    drawScreen();
    return;
  } else {
    clockEditorOpen = false;
    encoderNavMode = true;
    currentScreen = SCREEN_SETTINGS;
    drawScreen();
    return;
  }
  renderClockEditor();
}

// ------------------------------ FOCUS SCREEN ------------------------------
void drawFocus() {
  drawPageHeading("FOCUS", "A quiet space for one thing at a time.");
  drawPanel(12, 78, 296, 126);
  drawText("FOCUS SESSION", 25, 89, C.accent, 1, C.panel);

  // Large, genuinely centred countdown. The dedicated renderer clears only
  // the number area when seconds change; it never repaints the whole page.
  drawFocusTimerDigits(true);
  drawFocusTimerStatus();
  drawFocusTimerControls();
  beginFocusStarfield();
}

// ----------------------------- SETTINGS SCREEN ----------------------------
void drawSettings() {
  drawPageHeading("SETTINGS", "Theme, focus duration and clock setup.");

  // One unambiguous theme action: its label always names the theme it will
  // switch TO. This removes the old side-by-side Light/Dark hitbox confusion.
  drawPanel(12, 76, 296, 49);
  drawText("THEME", 23, 94, C.muted, 1, C.panel);

  const char *currentTheme = themeMode == THEME_LIGHT ? "LIGHT" : "DARK";
  const char *nextThemeAction = themeMode == THEME_LIGHT ? "USE DARK" : "USE LIGHT";
  tft.fillRoundRect(105, 85, 70, 30, 5, C.panelAlt);
  tft.drawRoundRect(105, 85, 70, 30, 5, C.border);
  drawCentered(currentTheme, 140, 100, C.text, 1, C.panelAlt);
  tft.fillRoundRect(190, 85, 106, 30, 5, C.accent);
  tft.drawRoundRect(190, 85, 106, 30, 5, C.accent);
  drawCentered(nextThemeAction, 243, 100, C.buttonText, 1, C.accent);

  drawPanel(12, 132, 143, 48);
  drawText("FOCUS LENGTH", 23, 140, C.muted, 1, C.panel);
  char length[16];
  snprintf(length, sizeof(length), "%u min", focusMinutes);
  drawText(length, 23, 155, C.text, 2, C.panel);
  drawTextFit("TAP CYCLE", 91, 159, 55, C.muted, 1, C.panel);

  drawPanel(165, 132, 143, 48);
  drawText("CLOCK", 176, 140, C.muted, 1, C.panel);
  drawTextFit(clockConfigured ? "EDIT DATE/TIME" : "SET DATE/TIME",
              176, 156, 120, C.text, 1, C.panel);

  drawPanel(12, 188, 296, 19);
  drawTextFit(wifiClockStatusText(), 20, 193, 280, C.muted, 1, C.panel);
}

// ------------------------------ SCREEN DRAW --------------------------------
void drawScreen() {
  if (spaceHangarOpen) { renderSpaceHangar(); return; }
  if (eventEditorOpen) { renderEventEditor(); return; }
  if (clockEditorOpen) { renderClockEditor(); return; }

  if (currentScreen != SCREEN_FOCUS) focusStarfieldActive = false;
  if (currentScreen != SCREEN_HOME) homeShipStarfieldActive = false;
  fillBackground();
  drawHeader();
  switch (currentScreen) {
    case SCREEN_HOME:     drawHome(); break;
    case SCREEN_CALENDAR: renderCalendar(); break;
    case SCREEN_TASKS:    drawTasks(); break;
    case SCREEN_FOCUS:    drawFocus(); break;
    case SCREEN_SETTINGS: drawSettings(); break;
    default: currentScreen = SCREEN_HOME; drawHome(); break;
  }
  drawNavBar();
  drawEncoderFocus();
}

void drawEncoderFocus() {
  if (encoderNavMode || spaceHangarOpen || eventEditorOpen || clockEditorOpen) return;
  if (currentScreen == SCREEN_HOME) {
    if (selectedControl == 0) tft.drawRoundRect(117, 34, 198, 84, 8, C.warning);
    else if (selectedControl == 1) tft.drawRoundRect(117, 119, 198, 91, 8, C.warning);
  } else if (currentScreen == SCREEN_CALENDAR) {
    int x[4] = {14, 278, 270, 270};
    int y[4] = {65, 65, 170, 189};
    int w[4] = {25, 25, 28, 28};
    int h[4] = {20, 20, 16, 16};
    if (selectedControl >= 0 && selectedControl < 4)
      tft.drawRoundRect(x[selectedControl] - 2, y[selectedControl] - 2,
                        w[selectedControl] + 4, h[selectedControl] + 4, 5, C.warning);
  } else if (currentScreen == SCREEN_TASKS) {
    if (tasksSyncedFromDesktop && buddyTaskStore.count > 0) {
      if (selectedControl < TASK_VISIBLE_ROWS) {
        int y = 76 + selectedControl * 31;
        tft.drawRoundRect(9, y, 302, 31, 6, C.warning);
      } else if (selectedControl == 4) tft.drawRoundRect(202, 199, 48, 15, 4, C.warning);
      else if (selectedControl == 5) tft.drawRoundRect(251, 199, 58, 15, 4, C.warning);
    } else if (!tasksSyncedFromDesktop) {
      int y = 76 + selectedControl * 31;
      if (selectedControl < 3) tft.drawRoundRect(9, y, 302, 30, 6, C.warning);
    }
  } else if (currentScreen == SCREEN_FOCUS) {
    int x = 24 + selectedControl * 94;
    if (selectedControl < 3) tft.drawRoundRect(x - 2, 175, 86, 24, 6, C.warning);
  } else if (currentScreen == SCREEN_SETTINGS) {
    if (selectedControl == 0) tft.drawRoundRect(187, 82, 112, 36, 6, C.warning);
    else if (selectedControl == 1) tft.drawRoundRect(9, 129, 149, 54, 6, C.warning);
    else if (selectedControl == 2) tft.drawRoundRect(162, 129, 149, 54, 6, C.warning);
  }
}

// ------------------------------- NAVIGATION -------------------------------
int controlsForScreen() {
  switch (currentScreen) {
    case SCREEN_HOME: return 2;       // open calendar / start focus
    case SCREEN_CALENDAR: return 4;   // previous month / next month / add / delete
    case SCREEN_TASKS: return tasksSyncedFromDesktop ? 6 : 3;
    case SCREEN_FOCUS: return 3;      // start-pause / reset / duration cycle
    case SCREEN_SETTINGS: return 3;   // theme / duration / clock editor
    default: return 1;
  }
}

void changeScreen(int direction) {
  int next = (int)currentScreen + direction;
  if (next < 0) next = SCREEN_COUNT - 1;
  if (next >= SCREEN_COUNT) next = 0;
  currentScreen = (Screen)next;
  selectedControl = 0;
  encoderNavMode = true;
  drawScreen();
}

void cycleFocusDuration() {
  if (focusMinutes == 15) focusMinutes = 25;
  else if (focusMinutes == 25) focusMinutes = 45;
  else if (focusMinutes == 45) focusMinutes = 60;
  else focusMinutes = 15;
  if (!timerRunning) {
    pausedSeconds = focusMinutes * 60;
    timerFinished = false;
  }
  prefs.putUShort("focusMin", focusMinutes);
  refreshTimerUI();
}

void setTheme(ThemeMode next) {
  if (next != THEME_DARK && next != THEME_LIGHT) return;
  themeMode = next;
  prefs.putUChar("theme", (uint8_t)themeMode);
  applyThemePalette();
  Serial.printf("[UI] Theme changed to %s\n", themeMode == THEME_LIGHT ? "LIGHT" : "DARK");
  drawScreen();
}

void toggleTheme() {
  setTheme(themeMode == THEME_DARK ? THEME_LIGHT : THEME_DARK);
}

void handleThemeTouch(uint16_t x) {
  // Single action button; the label always states the destination theme.
  if (x >= 190 && x < 296) toggleTheme();
}

void activateCurrentControl() {
  if (spaceHangarOpen) { chooseHangarSelection(); return; }
  if (eventEditorOpen) { activateEventEditorControl(); return; }
  if (clockEditorOpen) { activateClockEditorControl(); return; }
  if (encoderNavMode) {
    encoderNavMode = false;
    selectedControl = 0;
    drawScreen();
    return;
  }

  switch (currentScreen) {
    case SCREEN_HOME:
      if (selectedControl == 0) currentScreen = SCREEN_CALENDAR;
      else if (selectedControl == 1) currentScreen = SCREEN_FOCUS;
      encoderNavMode = true;
      selectedControl = 0;
      drawScreen();
      break;
    case SCREEN_CALENDAR:
      if (selectedControl == 0) changeDisplayedMonth(-1);
      else if (selectedControl == 1) changeDisplayedMonth(1);
      else if (selectedControl == 2) openEventEditor();
      else if (selectedControl == 3) { deleteSelectedDateEvent(); renderCalendar(); drawNavBar(); drawEncoderFocus(); }
      break;
    case SCREEN_TASKS:
      if (tasksSyncedFromDesktop) {
        if (selectedControl < TASK_VISIBLE_ROWS) toggleTask((uint8_t)selectedControl);
        else if (selectedControl == 4 && taskScrollOffset > 0) { taskScrollOffset--; drawScreen(); }
        else if (selectedControl == 5 && taskScrollOffset + TASK_VISIBLE_ROWS < buddyTaskStore.count) { taskScrollOffset++; drawScreen(); }
      } else if (selectedControl < 3) {
        toggleTask((uint8_t)selectedControl);
      }
      break;
    case SCREEN_FOCUS:
      if (selectedControl == 0) toggleTimer();
      else if (selectedControl == 1) resetTimer();
      else if (selectedControl == 2) cycleFocusDuration();
      break;
    case SCREEN_SETTINGS:
      if (selectedControl == 0) toggleTheme();
      else if (selectedControl == 1) { cycleFocusDuration(); drawScreen(); }
      else if (selectedControl == 2) openClockEditor();
      break;
    default: break;
  }
}

void closeActiveEditor() {
  if (eventEditorOpen) {
    eventEditorOpen = false;
    editingEventIndex = -1;
    currentScreen = SCREEN_CALENDAR;
  }
  if (clockEditorOpen) {
    clockEditorOpen = false;
    currentScreen = SCREEN_SETTINGS;
  }
  encoderNavMode = true;
  selectedControl = 0;
  drawScreen();
}

void handleEncoder() {
  uint8_t state = (uint8_t)((digitalRead(PIN_ENC_CLK) << 1) | digitalRead(PIN_ENC_DT));
  static const int8_t transitions[16] = {
    0, -1, 1, 0,
    1, 0, 0, -1,
    -1, 0, 0, 1,
    0, 1, -1, 0
  };
  uint8_t transition = (uint8_t)((encoderLastState << 2) | state);
  encoderAccumulator += transitions[transition];
  encoderLastState = state;

  if (encoderAccumulator >= 4 || encoderAccumulator <= -4) {
    int direction = encoderAccumulator > 0 ? 1 : -1;
    encoderAccumulator = 0;
    if (spaceHangarOpen) {
      hangarSelection = (uint8_t)((hangarSelection + direction + SHIP_STYLE_COUNT) % SHIP_STYLE_COUNT);
      renderSpaceHangar();
    } else if (eventEditorOpen) {
      eventSelectedControl = (eventSelectedControl + direction + 5) % 5;
      renderEventEditor();
    } else if (clockEditorOpen) {
      clockSelectedControl = (clockSelectedControl + direction + 7) % 7;
      renderClockEditor();
    } else if (encoderNavMode) {
      changeScreen(direction);
    } else {
      int count = controlsForScreen();
      selectedControl = (selectedControl + direction + count) % count;
      drawScreen();
    }
  }

  bool buttonDown = digitalRead(PIN_ENC_SW) == LOW;
  if (buttonDown && !encoderButtonWasDown) {
    encoderButtonDownAt = millis();
    encoderLongHandled = false;
  }
  if (buttonDown && !encoderLongHandled && (uint32_t)(millis() - encoderButtonDownAt) >= 650UL) {
    encoderLongHandled = true;
    if (spaceHangarOpen) closeSpaceHangar();
    else if (eventEditorOpen || clockEditorOpen) closeActiveEditor();
    else if (!encoderNavMode) {
      encoderNavMode = true;
      selectedControl = 0;
      drawScreen();
    }
  }
  if (!buttonDown && encoderButtonWasDown) {
    if (!encoderLongHandled && (uint32_t)(millis() - encoderButtonDownAt) >= 25UL) {
      if (eventEditorOpen || clockEditorOpen) activateCurrentControl();
      else activateCurrentControl();
    }
  }
  encoderButtonWasDown = buttonDown;
}

// -------------------------------- TOUCH -------------------------------------
void handleTouch() {
  uint16_t x = 0, y = 0;
  bool pressed = tft.getTouch(&x, &y);
  if (!pressed) { touchDown = false; return; }
  if (touchDown) return;
  touchDown = true;

  if (eventEditorOpen) {
    if (y >= 179 && y <= 207) {
      if (x >= 150 && x <= 222) eventSelectedControl = 3;
      else if (x >= 225 && x <= 300) eventSelectedControl = 4;
      activateCurrentControl();
    } else if (y >= 100 && y <= 130) {
      eventPreset = (uint8_t)((eventPreset + 1U) % EVENT_PRESET_COUNT);
      renderEventEditor();
    } else if (y >= 145 && y <= 179) {
      if (x < 160) eventHour = (eventHour + 1) % 24;
      else eventMinute = (eventMinute + 5) % 60;
      renderEventEditor();
    }
    return;
  }

  if (clockEditorOpen) {
    if (y >= 179 && y <= 207) {
      clockSelectedControl = (x >= 225) ? 6 : 5;
      activateCurrentControl();
    } else if (y >= 101 && y <= 126) {
      int field;
      if (x >= 239) field = (clockSelectedControl <= 2) ? clockSelectedControl : 0;
      else field = (x < 95) ? 0 : ((x < 188) ? 1 : 2);
      int direction = (x >= 267) ? 1 : ((x >= 239) ? -1 : 1);
      adjustClockField(field, direction);
      clockSelectedControl = field;
      renderClockEditor();
    } else if (y >= 148 && y <= 173) {
      int field;
      if (x >= 239) field = (clockSelectedControl == 3 || clockSelectedControl == 4) ? clockSelectedControl : 3;
      else field = (x < 170) ? 3 : 4;
      int direction = (x >= 267) ? 1 : ((x >= 239) ? -1 : 1);
      adjustClockField(field, direction);
      clockSelectedControl = field;
      renderClockEditor();
    }
    return;
  }

  if (spaceHangarOpen) {
    if (x >= 282 && y >= 35 && y <= 65) {
      closeSpaceHangar();
    } else if (y >= 68 && y <= 201) {
      int row = (y - 68) / 69;
      int col = (x < 160) ? 0 : 1;
      int index = row * 2 + col;
      const int cardTop = 68 + row * 69;
      if (row >= 0 && row < 2 && y < cardTop + 64 &&
          index >= 0 && index < SHIP_STYLE_COUNT &&
          x >= (col == 0 ? 10 : 162) && x < (col == 0 ? 158 : 310)) {
        hangarSelection = (uint8_t)index;
        chooseHangarSelection();
      }
    } else if (y >= 214) {
      for (int idx = 0; idx < SCREEN_COUNT; ++idx) {
        int left = 8 + idx * 62;
        if (x >= left && x < left + 59) {
          spaceHangarOpen = false;
          currentScreen = (Screen)idx;
          selectedControl = 0;
          encoderNavMode = true;
          drawScreen();
          break;
        }
      }
    }
    return;
  }

  if (y >= 214) {
    for (int idx = 0; idx < SCREEN_COUNT; ++idx) {
      int left = 8 + idx * 62;
      if (x >= left && x < left + 59) {
        currentScreen = (Screen)idx;
        selectedControl = 0;
        encoderNavMode = true;
        drawScreen();
        break;
      }
    }
    return;
  }

  if (currentScreen == SCREEN_HOME) {
    if (x >= shipHomeX - 2 && x <= shipHomeX + SHIP_SPRITE_W + 2 &&
        y >= shipHomeY - 2 && y <= shipHomeY + SHIP_SPRITE_H + 2) {
      triggerShipTouch(x, y);
    } else if (x >= 120 && y >= 37 && y <= 115) {
      currentScreen = SCREEN_CALENDAR;
      drawScreen();
    } else if (x >= 239 && y >= 141 && y <= 171) {
      toggleTimer();
    } else if (x >= 120 && y >= 122 && y <= 207) {
      currentScreen = SCREEN_FOCUS;
      drawScreen();
    }
  } else if (currentScreen == SCREEN_CALENDAR) {
    if (y >= 65 && y <= 85 && x >= 14 && x <= 44) changeDisplayedMonth(-1);
    else if (y >= 65 && y <= 85 && x >= 276 && x <= 305) changeDisplayedMonth(1);
    else if (y >= 96 && y < 162) selectCalendarDayAt(x, y);
    else if (y >= 166 && y <= 208) {
      if (x >= 268 && y < 188) openEventEditor();
      else if (x >= 268 && y >= 188) { deleteSelectedDateEvent(); renderCalendar(); drawNavBar(); }
      else if (x < 266 && eventCountForDay(selectedDayNumber) > 0) {
        int eventIndex = eventAtDayOrdinal(selectedDayNumber, 0);
        if (eventIndex >= 0) openEventEditor(eventIndex);
      }
    }
  } else if (currentScreen == SCREEN_TASKS) {
    if (tasksSyncedFromDesktop) {
      if (y >= 78 && y < 200) {
        uint8_t row = (uint8_t)((y - 78) / 31);
        if (row < TASK_VISIBLE_ROWS && taskScrollOffset + row < buddyTaskStore.count) toggleTask(row);
      } else if (y >= 200) {
        if (x >= 200 && x < 251 && taskScrollOffset > 0) { taskScrollOffset--; drawScreen(); }
        else if (x >= 251 && taskScrollOffset + TASK_VISIBLE_ROWS < buddyTaskStore.count) { taskScrollOffset++; drawScreen(); }
      }
    } else {
      if (y >= 78 && y < 107) toggleTask(0);
      else if (y >= 109 && y < 138) toggleTask(1);
      else if (y >= 140 && y < 169) toggleTask(2);
    }
  } else if (currentScreen == SCREEN_FOCUS) {
    if (y >= 175 && y <= 203) {
      if (x < 110) toggleTimer();
      else if (x < 205) resetTimer();
      else cycleFocusDuration();
    }
  } else if (currentScreen == SCREEN_SETTINGS) {
    if (y >= 84 && y <= 116) {
      handleThemeTouch(x);
    } else if (y >= 132 && y <= 181) {
      if (x < 160) { cycleFocusDuration(); drawScreen(); }
      else openClockEditor();
    }
  }
}

// ----------------------------- CLOCK DISPLAY ------------------------------
void updateHeaderClock() {
  static int lastMinute = -1;
  int minuteNow = currentHour() * 60 + currentMinute();
  if (minuteNow == lastMinute) return;
  lastMinute = minuteNow;
  if (eventEditorOpen || clockEditorOpen) return;
  tft.fillRect(248, 2, 68, 25, C.bg);
  char timeText[8];
  snprintf(timeText, sizeof(timeText), "%02d:%02d", minuteNow / 60, minuteNow % 60);
  tft.setTextFont(2);
  tft.setTextColor(C.text, C.bg);
  tft.setTextDatum(TR_DATUM);
  tft.drawString(timeText, 311, 6, 2);
  tft.setTextDatum(TL_DATUM);
}

void checkpointClock() {
  uint32_t now = millis();
  if ((uint32_t)(now - lastClockCheckpointMillis) >= 60000UL) {
    uint64_t current = clockBaseEpoch + (uint64_t)((uint32_t)(now - clockBaseMillis) / 1000UL);
    clockBaseEpoch = current;
    clockBaseMillis = now;
    lastClockCheckpointMillis = now;
  }
  // Persist periodically as an offline fallback; Wi-Fi NTP corrects the clock automatically.
  if (clockConfigured && (uint32_t)(now - lastClockSaveMillis) >= 3600000UL) {
    prefs.putULong64("clock", clockBaseEpoch);
    lastClockSaveMillis = now;
  }
}

// -------------------------------- SETUP -------------------------------------
void loadPreferences() {
  selectedShipStyle = prefs.getUChar("shipStyle", 0);
  if (selectedShipStyle >= SHIP_STYLE_COUNT) selectedShipStyle = 0;
  hangarSelection = selectedShipStyle;

  uint8_t storedTheme = prefs.getUChar("theme", THEME_DARK);
  themeMode = (storedTheme <= THEME_LIGHT) ? (ThemeMode)storedTheme : THEME_DARK;
  applyThemePalette();

  focusMinutes = prefs.getUShort("focusMin", 25);
  if (focusMinutes != 15 && focusMinutes != 25 && focusMinutes != 45 && focusMinutes != 60) focusMinutes = 25;
  completedSessions = prefs.getUShort("sessions", 0);

  uint8_t taskMask = prefs.getUChar("tasks", 0);
  for (uint8_t i = 0; i < 3; ++i) taskDone[i] = (taskMask & (1U << i)) != 0;

  uint64_t storedClock = prefs.getULong64("clock", 0ULL);
  clockConfigured = prefs.getBool("clockSet", false);
  if (storedClock > 946684800ULL && storedClock < 4102444800ULL) {
    clockBaseEpoch = storedClock;
  } else {
    uint64_t buildTime = 0;
    if (!parseBuildTimestamp(buildTime)) buildTime = epochFromParts(2026, 1, 1, 8, 0);
    clockBaseEpoch = buildTime;
    clockConfigured = false;
  }
  clockBaseMillis = millis();
  lastClockCheckpointMillis = clockBaseMillis;
  lastClockSaveMillis = clockBaseMillis;

  loadEvents();
  loadBuddyTasks();
  DateParts now = currentDate();
  displayedMonth = {now.year, now.month, 1};
  selectedDayNumber = (int)daysFromCivil(now.year, now.month, now.day);
  pausedSeconds = focusMinutes * 60;
}

void setup() {
  Serial.begin(115200);
  randomSeed((uint32_t)micros());
  pinMode(PIN_ENC_CLK, INPUT_PULLUP);
  pinMode(PIN_ENC_DT, INPUT_PULLUP);
  pinMode(PIN_ENC_SW, INPUT_PULLUP);
  encoderLastState = (uint8_t)((digitalRead(PIN_ENC_CLK) << 1) | digitalRead(PIN_ENC_DT));

  tft.init();
  tft.setRotation(1);
  tft.setTextWrap(false);

  prefs.begin("deskbdy", false);
  loadPreferences();

  // Restore calibration or run calibration once on first boot.
  if (prefs.getBytesLength("touchcal") == sizeof(touchCal) &&
      prefs.getBytes("touchcal", touchCal, sizeof(touchCal)) == sizeof(touchCal)) {
    tft.setTouch(touchCal);
  } else {
    tft.calibrateTouch(touchCal, C.accent, C.bg, 15);
    tft.setTouch(touchCal);
    prefs.putBytes("touchcal", touchCal, sizeof(touchCal));
  }

  // Ship artwork is drawn directly from flash using transparent RGB565 runs;
  // no large sprite buffers need to be allocated from the ESP32 heap.
  drawScreen();
  Serial.println("DESK BUDDY READY");
  startWifiTimeSync();
  if (!wifiCredentialsConfigured()) {
    Serial.println("Clock fallback is active. Configure Wi-Fi credentials for automatic NTP time.");
  }
  Serial.println("Calendar stores up to 12 local events. Desktop sync supports up to 32 dated tasks.");
  Serial.println("Space Hangar contains 4 selectable image-based spacecraft.");
  Serial.println("Connect the desktop app to the ESP32 IP shown after Wi-Fi connects (port 80).");
}

void loop() {
  handleEncoder();
  handleTouch();
  updateTimer();
  updateFocusStarfield();
  serviceWifiTimeSync();
  serviceBuddyApi();
  checkpointClock();
  updateHeaderClock();
  drawHeaderStatusIcons();

  if (currentScreen == SCREEN_HOME && !spaceHangarOpen && !eventEditorOpen && !clockEditorOpen) {
    updateHomeShipStarfield();
    updateHomeShipCompanion();
  }
  delay(2); // short cooperative yield; no blocking UI animation or timer waits
}
