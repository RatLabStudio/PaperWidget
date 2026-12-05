// Copyright Rat Lab Studio 2026
// Paper Widget Official Firmware (low power)
//
// How it runs:
//   * Deep sleep almost all the time. A timer wakes the chip at each new minute,
//     it redraws the screen, and it goes back to sleep.
//   * Wi-Fi is on only during setup, while the settings page is open, and for a
//     few seconds when the weather is refreshed.
//   * BOOT button wakes the device and opens the settings page.
//   * Each wake is a fresh boot, so anything that must survive sleep is RTC_DATA_ATTR.
//
// To upload new firmware: the USB port disappears during deep sleep. Hold BOOT
// while powering the board on to enter download mode.

#include <Wire.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include <Adafruit_SHTC3.h>
#include "background.h"
#include "fonts.h"
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "PCF85063A-SOLDERED.h"  // Soldered PCF85063A RTC library

#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <ezTime.h>
#include <webpage.h>

// ----------- EPD pins (ESP32-S3) -----------
#define EPD_DC 10
#define EPD_CS 11
#define EPD_SCK 12
#define EPD_MOSI 13
#define EPD_RST 9
#define EPD_BUSY 8
#define EPD_PWR 6    // ACTIVE-LOW (ON = LOW)
#define VBAT_PWR 17  // battery power latch (ON = HIGH, must stay HIGH in sleep)
#define LED_PIN 3    // ACTIVE-LOW (OFF = HIGH)

// ----------- I2C pins -----------
#define I2C_SDA 47
#define I2C_SCL 48

#define BOOT_BUTTON_PIN GPIO_NUM_0

// ----------- Settings -----------
#define SPI_CLOCK_HZ 4000000
#define CPU_MHZ 80  // lowest speed that still supports Wi-Fi

const int FULL_REFRESH_MINUTES = 10;  // clears e-paper ghosting, re-reads sensors
const int WEATHER_MINUTES = 15;       // Open-Meteo "current" data is 15-minute data
const int WEATHER_MAX_MINUTES = 60;   // retry interval limit when Wi-Fi is unavailable

const unsigned long SETUP_TIMEOUT_MS = 10UL * 60 * 1000;    // first-time setup, idle
const unsigned long SETTINGS_TIMEOUT_MS = 5UL * 60 * 1000;  // settings page, idle
const unsigned long DONE_TIMEOUT_MS = 60UL * 1000;          // after settings are saved
const unsigned long DEBOUNCE_MS = 150;

const int BAT_ADC_PIN = 4;

// Typical resting voltage of a single LiPo cell at each charge level.
// The relationship is not a straight line, so values between points are interpolated.
const float VBAT_CURVE[] = { 3.27, 3.61, 3.69, 3.73, 3.77, 3.80, 3.84, 3.87, 3.95, 4.02, 4.11, 4.20 };
const int PCT_CURVE[] = { 0, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
const int CURVE_POINTS = sizeof(PCT_CURVE) / sizeof(PCT_CURVE[0]);

// Access Point credentials
const char* ssid = "PaperWidget";       // Outgoing Network SSID
const char* password = "ratlabstudio";  // Outgoing Network Password (not currently used)

// ----------- Hardware objects -----------
GxEPD2_154_D67 epd(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY);  // 1.54" D67
GFXcanvas1 canvas(200, 200);                            // frame being drawn
const size_t FRAME_BYTES = 200 * 200 / 8;

Adafruit_SHTC3 shtc3;
PCF85063A rtc;
WebServer server(80);

// ----------- State kept through deep sleep -----------
RTC_DATA_ATTR int page = 1;  // 1 setup, 2 address, 3 connected, 4 main, 5 settings
RTC_DATA_ATTR bool configured = false;
RTC_DATA_ATTR bool offline = true;

RTC_DATA_ATTR bool useFahrenheit = true;
RTC_DATA_ATTR bool use12hr = true;
RTC_DATA_ATTR bool darkMode = false;
RTC_DATA_ATTR int dateFormat = 0;

RTC_DATA_ATTR char region[8] = "RL";
RTC_DATA_ATTR char country[48] = "Rat Lab Studio";
RTC_DATA_ATTR float wLat = 0.0, wLon = 0.0;

RTC_DATA_ATTR bool haveWeather = false;
RTC_DATA_ATTR float wTempC = 0;
RTC_DATA_ATTR int wHumidity = 0;
RTC_DATA_ATTR int wCode = 0;

RTC_DATA_ATTR float roomTempC = 0;
RTC_DATA_ATTR int roomHumidity = 0;
RTC_DATA_ATTR int batteryPercentage = 0;

RTC_DATA_ATTR char savedSsid[33] = "";
RTC_DATA_ATTR char savedPass[65] = "";
RTC_DATA_ATTR uint8_t savedBssid[6] = { 0 };
RTC_DATA_ATTR int savedChannel = 0;  // 0 = unknown, do a normal scan

RTC_DATA_ATTR uint8_t shownFrame[FRAME_BYTES];  // what is on the screen now
RTC_DATA_ATTR bool frameValid = false;

RTC_DATA_ATTR int lastMinute = -1;
RTC_DATA_ATTR int minutesSinceFull = 0;
RTC_DATA_ATTR int minutesSinceWeather = 0;
RTC_DATA_ATTR int weatherFailures = 0;

// ----------- State used only while awake -----------
String availableNetworks;  // Formatted string list of all found network SSIDs
String ssidW;              // SSID to submit to network
String passwordW;          // Password to submit to network
String apip;

bool portalActive = false;   // access point + web server running
bool startingWifi = false;   // show "Starting Wi-Fi..." screen
bool redrawPending = false;  // a web request changed something
bool finishing = false;      // settings saved, shut Wi-Fi down soon
unsigned long lastActivity = 0;
volatile bool bootPressed = false;  // BOOT pressed while busy updating

const char* days[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };

uint16_t color = GxEPD_BLACK;
uint16_t blankColor = GxEPD_WHITE;

// Values for the frame being drawn
int h = 0, m = 0, weekdayNow = 0;
String tt, ampm, dateString;

// =====================================================================
//  Clock, sensors, battery
// =====================================================================

void readClock() {
  int day, month, year;
  // Read again if the minute rolls over part way through
  do {
    m = rtc.getMinute();
    h = rtc.getHour();
    weekdayNow = rtc.getWeekday() % 7;
    day = rtc.getDay();
    month = rtc.getMonth();
    year = rtc.getYear() - 2000;
  } while (m != rtc.getMinute());

  String minStr = (m < 10 ? "0" : "") + String(m);

  if (use12hr) {
    int hour12 = h % 12;
    if (hour12 == 0) hour12 = 12;
    ampm = (h < 12) ? "AM" : "PM";
    tt = String(hour12) + ":" + minStr;
  } else {
    tt = (h < 10 ? "0" : "") + String(h) + ":" + minStr;
  }

  if (dateFormat == 1) dateString = String(day) + "/" + String(month) + "/" + String(year);
  else if (dateFormat == 2) dateString = String(year) + "/" + String(month) + "/" + String(day);
  else dateString = String(month) + "/" + String(day) + "/" + String(year);
}

int voltageToPercentage(float volts) {
  if (volts <= VBAT_CURVE[0]) return 0;
  for (int i = 1; i < CURVE_POINTS; i++) {
    if (volts <= VBAT_CURVE[i]) {
      float fraction = (volts - VBAT_CURVE[i - 1]) / (VBAT_CURVE[i] - VBAT_CURVE[i - 1]);
      return round(PCT_CURVE[i - 1] + fraction * (PCT_CURVE[i] - PCT_CURVE[i - 1]));
    }
  }
  return 100;
}

int readBatteryPercentage() {
  analogSetAttenuation(ADC_11db);

  uint32_t rawMilliVolts = 0;
  const int numSamples = 16;
  for (int i = 0; i < numSamples; i++) {
    rawMilliVolts += analogReadMilliVolts(BAT_ADC_PIN);
  }
  // x2 because of the onboard 200k / 200k voltage divider
  float batteryVolts = (rawMilliVolts / (float)numSamples) * 2.0 / 1000.0;

  return voltageToPercentage(batteryVolts);
}

// Wi-Fi pulls the battery voltage down, so only measure while the radio is off
void updateBattery() {
  if (WiFi.getMode() == WIFI_MODE_NULL) batteryPercentage = readBatteryPercentage();
}

void readSensors() {
  // begin() wakes the SHTC3; getEvent() puts it back to sleep afterwards
  if (shtc3.begin()) {
    sensors_event_t hum, temp;
    bool ok = shtc3.getEvent(&hum, &temp);
    if (!ok) {
      delay(5);
      ok = shtc3.getEvent(&hum, &temp);
    }
    if (ok) {
      roomTempC = temp.temperature;
      roomHumidity = round(hum.relative_humidity);
    } else {
      shtc3.sleep(true);
    }
  }
  updateBattery();
}

// =====================================================================
//  Drawing (everything is drawn into `canvas`)
// =====================================================================

void applyColorMode() {
  color = darkMode ? GxEPD_WHITE : GxEPD_BLACK;
  blankColor = darkMode ? GxEPD_BLACK : GxEPD_WHITE;
}

void otherTimeDesign() {
  canvas.setFont(&DejaVu_Sans_Condensed_Bold_12);
  canvas.setTextColor(color);
  canvas.setCursor(155, 14);
  canvas.print(tt);
}

// Draws the basic desktop to be used for several pages
void drawDesktop(bool showClock = true) {
  canvas.setTextColor(color);
  canvas.setFont(&DejaVu_Sans_Condensed_Bold_12);

  // Ribbon
  canvas.setCursor(6, 14);
  canvas.print("Rat Lab Studio");
  canvas.fillRect(0, 20, 200, 1, color);

  // Desktop Files
  for (int y = 28; y <= 90; y += 31) {
    canvas.drawRect(5, y, 30, 18, color);
    canvas.drawRect(5, y - 3, 12, 3, color);
  }

  // Window
  canvas.fillRect(12, 35, 180, 155, color);
  canvas.fillRect(10, 33, 180, 155, blankColor);
  canvas.drawRect(10, 33, 180, 155, color);
  canvas.fillRect(10, 48, 180, 1, color);
  canvas.drawCircle(20, 41, 4, color);
  canvas.drawCircle(33, 41, 4, color);
  canvas.drawCircle(46, 41, 4, color);

  if (showClock) otherTimeDesign();
}

void printAt(int x, int y, const String& text) {
  canvas.setCursor(x, y);
  canvas.print(text);
}

void setupPage() {
  // When asleep the clock would be frozen, so it is hidden
  drawDesktop(portalActive);
  printAt(20, 70, "To set up your device,");
  printAt(20, 90, "connect to the WiFi:");
  printAt(20, 110, "  " + String(ssid));
  printAt(20, 175, portalActive ? "ratlabstudio.com/help" : "Press BOOT to start");
}

void addressPage() {
  drawDesktop();
  printAt(20, 70, "Device Connected!");
  printAt(20, 90, "Go to the website:");
  printAt(20, 110, "  http://" + apip);
  printAt(20, 175, "ratlabstudio.com/help");
}

void connectedPage() {
  drawDesktop();
  printAt(20, 70, "Connection success!");
  printAt(20, 100, "Continue setup in ");
  printAt(22, 120, "browser.");
  printAt(20, 175, "ratlabstudio.com/help");
}

void settingsPage() {
  drawDesktop();
  printAt(20, 70, "To configure, go to");
  if (!offline && WiFi.status() == WL_CONNECTED) {
    printAt(20, 100, "http://" + WiFi.localIP().toString());
    printAt(20, 130, "in your browser.");
    printAt(20, 175, "ratlabstudio.com/help");
  } else {
    printAt(20, 100, "http://" + apip);
    printAt(20, 130, "after connecting to");
    printAt(20, 160, "Paper Widget WiFi.");
  }
}

void startingPage() {
  drawDesktop();
  printAt(20, 100, "Starting Wi-Fi...");
}

void mainTimeDesign() {
  canvas.setTextColor(color);
  canvas.setFont(&Orbitron_Medium_38);
  printAt(15, 110, tt);

  if (use12hr) {
    canvas.setFont(&DejaVu_Sans_Condensed_Bold_14);
    canvas.fillRoundRect(155, 82, 30, 18, 2, color);
    canvas.setTextColor(blankColor);
    printAt(159, 96, ampm);
  }
}

void dateDesign() {
  canvas.setFont(&DejaVu_Sans_Condensed_Bold_14);
  canvas.setTextColor(color);
  printAt(15, 145, dateString);
  printAt(90, 145, days[weekdayNow]);
}

void describeWeather(int code, String& desc, String& icon) {
  switch (code) {
    case 0:
      desc = "Clear";
      icon = "B";
      break;
    case 1:
    case 2:
    case 3:
      desc = "Cloudy";
      icon = "H";
      break;
    case 45:
    case 48:
      desc = "Fog";
      icon = "E";
      break;
    case 51:
    case 53:
      desc = "Drizzle";
      icon = "Q";
      break;
    case 61:
    case 63:
    case 65:
      desc = "Rain";
      icon = "R";
      break;
    case 71:
    case 73:
    case 75:
      desc = "Snow";
      icon = "W";
      break;
    case 95:
      desc = "Thunder";
      icon = "P";
      break;
    default: desc = "Wx"; icon = "-";
  }
}

// Weather and humidity section of the main page
void weatherDesign() {
  String temp, desc, icon, humidity;

  // Internet values are used only if the latest weather update worked
  bool online = !offline && haveWeather && weatherFailures == 0;

  if (online) {
    temp = String(useFahrenheit ? int(wTempC * 9.0 / 5.0 + 32.0) : int(wTempC));
    humidity = String(wHumidity);
    describeWeather(wCode, desc, icon);
  } else {
    // No internet: use the onboard sensor, with a plain day / night icon
    temp = String(useFahrenheit ? (int)lround(roomTempC * 1.8 + 32) : (int)lround(roomTempC));
    humidity = String(roomHumidity);
    desc = "Clear";
    icon = (h >= 6 && h <= 19) ? "B" : "C";
  }

  // Temperature
  canvas.setFont(&DejaVu_Sans_Condensed_Bold_14);
  canvas.setTextColor(color);
  printAt(15, 55, temp + (useFahrenheit ? "*F" : "*C") + "     " + humidity + "%");

  // Weather Icon
  canvas.setFont(&Meteocons_Regular_22);
  printAt(152, 60, icon);

  // Humidity Icon
  for (int i = 0; i < 6; i++) canvas.fillCircle(71, 51 - i * 2, 4 - i, color);

  // Humidity
  /*canvas.setFont(&DejaVu_Sans_Condensed_Bold_14);
  canvas.setTextColor(color);
  printAt(30, 182, "O: " + outHum + "%");
  printAt(118, 182, "I: " + String(roomHumidity) + "%");*/
}

void batteryDesign() {
  int x = 150,
      y = 12,
      w = 30,
      h = 14;
  float percent = batteryPercentage / 100.0;
  int bars = round(percent * (w / 2 - 2));  // 13 bars when full
  canvas.fillRoundRect(x, y, w, h, 2, color);
  canvas.fillRoundRect(x + 1, y + 1, w - 2, h - 2, 2, blankColor);
  for (int i = 0; i < bars; i++) { canvas.fillRoundRect(x + 2 + i * 2, y + 2, 2, h - 4, 2, color); }
  canvas.fillRoundRect(x + w - 1, y + 3, 3, 8, 2, color);
  canvas.fillRect(x + w - 1, y + 4, 2, 6, blankColor);
}

void bottomWidget() {
  int x = 15,
      y = 162,
      res = 1;
  float fullness = 0.75;
  canvas.fillRoundRect(x, y, 170, 20, 2, color);
  canvas.fillRoundRect(x + 1, y + 1, 168, 18, 2, blankColor);
  for (int i = 0; i < (170 / (res * 2)) * fullness - 1; i++) {
    for (int j = 0; j < (20 / res); j++) {
      canvas.fillRect(x + (i * res * 2) + (j % 2) * res + 1, y + (j * res), res, res, color);
    }
  }
}

void mainPage() {
  // City Name
  canvas.setTextColor(color);
  canvas.setFont(&DejaVu_Sans_Condensed_Bold_14);
  printAt(15, 25, country);

  // Region
  /*canvas.fillRoundRect(155, 11, 30, 18, 2, color);
  canvas.setTextColor(blankColor);
  printAt(161, 25, region);*/

  // Time Lines
  canvas.fillRect(15, 71, 170, 1, color);
  canvas.fillRect(15, 120, 170, 1, color);

  mainTimeDesign();
  dateDesign();
  weatherDesign();
  batteryDesign();
  bottomWidget();
}

void render() {
  readClock();
  lastMinute = m;
  applyColorMode();
  canvas.fillScreen(blankColor);
  canvas.setTextColor(color);

  if (startingWifi) startingPage();
  else if (page == 1) setupPage();
  else if (page == 2) addressPage();
  else if (page == 3) connectedPage();
  else if (page == 4) mainPage();
  else if (page == 5) settingsPage();
}

// =====================================================================
//  E-paper power and refresh
// =====================================================================

// Light sleep while the panel is refreshing (only safe with the radio off)
void epdBusyWait(const void*) {
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    delay(10);
    return;
  }
  gpio_wakeup_enable((gpio_num_t)EPD_BUSY, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup(1000000ULL);  // safety timeout
  esp_light_sleep_start();
}

void epdPowerOn() {
  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, LOW);
  gpio_hold_dis((gpio_num_t)EPD_PWR);
  delay(10);

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  epd.selectSPI(SPI, SPISettings(SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));
  epd.init(0, false, 10, false);  // false = screen already shows an image
  epd.setBusyCallback(epdBusyWait);
}

void epdPowerOff() {
  epd.hibernate();  // shuts down the panel voltages cleanly
  SPI.end();

  // Don't back-feed the unpowered panel through its signal pins
  const int pins[] = { EPD_CS, EPD_DC, EPD_RST, EPD_SCK, EPD_MOSI };
  for (int pin : pins) pinMode(pin, INPUT);

  digitalWrite(EPD_PWR, HIGH);
  gpio_hold_en((gpio_num_t)EPD_PWR);
}

// Draw the current page. full = flashing refresh that clears ghosting.
void show(bool full) {
  render();
  const uint8_t* frame = canvas.getBuffer();

  if (!frameValid) full = true;
  if (!full && memcmp(frame, shownFrame, FRAME_BYTES) == 0) return;  // nothing changed

  epdPowerOn();
  if (full) {
    epd.writeImageForFullRefresh(frame, 0, 0, 200, 200);
    epd.refresh(false);
    minutesSinceFull = 0;
  } else {
    // The panel lost its memory when powered off, so send old and new images
    epd.writeImageToPrevious(shownFrame, 0, 0, 200, 200);
    epd.writeImage(frame, 0, 0, 200, 200);
    epd.refresh(true);
  }
  epdPowerOff();

  memcpy(shownFrame, frame, FRAME_BYTES);
  frameValid = true;
}

// =====================================================================
//  Wi-Fi and weather
// =====================================================================

bool waitForWifi(unsigned long timeoutMs) {
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start > timeoutMs) return false;
    delay(50);
  }
  return true;
}

void radioOff() {
  if (WiFi.getMode() == WIFI_MODE_NULL) return;
  WiFi.disconnect(true);
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
}

void useGoogleDns() {
  WiFi.config(WiFi.localIP(), WiFi.gatewayIP(), WiFi.subnetMask(), IPAddress(8, 8, 8, 8));
  delay(500);  // let the stack settle after STA connects alongside AP
}

void rememberAccessPoint() {
  savedChannel = WiFi.channel();
  memcpy(savedBssid, WiFi.BSSID(), 6);
}

// Reconnect to the network chosen during setup
bool connectSaved() {
  if (savedSsid[0] == '\0') return false;

  WiFi.persistent(false);  // no flash writes on every connect
  WiFi.mode(portalActive ? WIFI_AP_STA : WIFI_STA);

  bool ok = false;
  if (savedChannel > 0) {
    // Fast path: go straight to the same access point without scanning
    WiFi.begin(savedSsid, savedPass, savedChannel, savedBssid);
    ok = waitForWifi(4000);
    if (!ok) {
      WiFi.disconnect();
      savedChannel = 0;
    }
  }
  if (!ok) {
    WiFi.begin(savedSsid, savedPass);
    ok = waitForWifi(10000);
  }
  if (ok) {
    rememberAccessPoint();
    if (portalActive) useGoogleDns();
  } else {
    WiFi.disconnect();  // stop retrying in the background
  }
  return ok;
}

bool fetchWeather() {
  HTTPClient http;
  String url = "https://api.open-meteo.com/v1/forecast?latitude="
               + String(wLat) + "&longitude=" + String(wLon)
               + "&current=temperature_2m,relative_humidity_2m,weather_code";

  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  http.begin(url);
  int status = http.GET();
  bool ok = false;

  if (status == 200) {
    DynamicJsonDocument doc(2048);
    if (!deserializeJson(doc, http.getString()) && !doc["current"].isNull()) {
      wTempC = doc["current"]["temperature_2m"];
      wHumidity = doc["current"]["relative_humidity_2m"] | 0;
      wCode = doc["current"]["weather_code"] | 0;
      haveWeather = ok = true;
    }
  } else {
    Serial.printf("Weather API error: %d\n", status);
  }
  http.end();
  return ok;
}

void updateWeather() {
  if (offline) return;
  // Don't disturb the access point by hunting for a network while it's open
  if (portalActive && WiFi.status() != WL_CONNECTED) return;

  bool ok = false;
  if (WiFi.status() == WL_CONNECTED) ok = fetchWeather();
  else if (connectSaved()) ok = fetchWeather();
  if (!portalActive) radioOff();

  minutesSinceWeather = 0;
  weatherFailures = ok ? 0 : min(weatherFailures + 1, 5);
}

// Back off when the network keeps failing, so the radio isn't wasted
int weatherInterval() {
  return min(WEATHER_MINUTES << weatherFailures, WEATHER_MAX_MINUTES);
}

// Runs once per new minute, both after a timer wake and while Wi-Fi is open
void minuteUpdate() {
  if (rtc.getMinute() == lastMinute) return;  // woke slightly early

  bool full = false;
  if (++minutesSinceFull >= FULL_REFRESH_MINUTES) {
    full = true;
    readSensors();
  } else {
    updateBattery();  // quick, so the icon is current every minute
  }
  show(full);  // clock first, so it isn't delayed by the network

  if (page == 4 && !offline && ++minutesSinceWeather >= weatherInterval()) {
    updateWeather();
    show(false);
  }
}

// =====================================================================
//  Web server
// =====================================================================

void handleRoot() {
  lastActivity = millis();
  String html = htmlPage;
  html.replace("%networks%", availableNetworks);
  server.send(200, "text/html", html);
}

// SSID
void handleSet1() {
  lastActivity = millis();
  if (server.hasArg("value")) {
    ssidW = server.arg("value");
    finishing = false;
    server.send(200, "text/plain", "SSID set to: " + ssidW);
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

String connectToNetwork() {
  WiFi.disconnect();
  // Go back to DHCP in case a previous connection set a fixed address
  WiFi.config(IPAddress((uint32_t)0), IPAddress((uint32_t)0), IPAddress((uint32_t)0));
  WiFi.begin(ssidW, passwordW);
  if (!waitForWifi(16000)) {
    WiFi.disconnect(true);
    return "failed";
  }
  useGoogleDns();

  offline = false;
  configured = true;
  page = 3;
  haveWeather = false;
  weatherFailures = 0;
  strlcpy(savedSsid, ssidW.c_str(), sizeof(savedSsid));
  strlcpy(savedPass, passwordW.c_str(), sizeof(savedPass));
  rememberAccessPoint();

  WiFiClient client;
  HTTPClient http;
  http.begin(client, "http://ip-api.com/json");
  http.addHeader("User-Agent", "ESP32");
  int code = http.GET();
  String timezoneName;

  if (code == 200) {
    DynamicJsonDocument doc(4096);
    DeserializationError err = deserializeJson(doc, http.getString());
    if (err) {
      http.end();
      return "location error";
    }
    timezoneName = doc["timezone"].as<String>();
    strlcpy(region, doc["region"] | "", sizeof(region));
    strlcpy(country, doc["country"] | "", sizeof(country));
    wLat = doc["lat"].as<float>();
    wLon = doc["lon"].as<float>();
  } else {
    Serial.printf("IP-API Error: %d\n", code);
  }
  http.end();

  if (!waitForSync(15)) return "location error";
  Timezone local;
  local.setLocation(timezoneName);
  rtc.setTime(local.hour(), local.minute(), local.second());
  rtc.setDate(local.weekday() - 1, local.day(), local.month(), local.year());  // NOTE: weekday first

  return "success";
}

// Password
void handleSet2() {
  lastActivity = millis();
  if (server.hasArg("value")) {
    passwordW = server.arg("value");
    finishing = false;
    server.send(200, "text/plain", connectToNetwork());
    lastActivity = millis();
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

// Settings
void handleSet3() {
  lastActivity = millis();
  if (server.hasArg("value")) {
    String val = server.arg("value");

    int firstComma = val.indexOf(',');
    int secondComma = val.indexOf(',', firstComma + 1);
    int thirdComma = val.indexOf(',', secondComma + 1);

    useFahrenheit = val.substring(0, firstComma) == "fahrenheit";
    use12hr = val.substring(firstComma + 1, secondComma) == "12hr";
    dateFormat = val.substring(secondComma + 1, thirdComma).toInt();
    darkMode = val.substring(thirdComma + 1) == "Dark";

    server.send(200, "text/plain", "Info set to: " + val);
    page = 4;
    configured = true;
    redrawPending = true;
    finishing = true;
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

// Offline Mode
void handleSet4() {
  lastActivity = millis();
  if (server.hasArg("value")) {
    String val = server.arg("value");

    int c1 = val.indexOf(',');
    int c2 = val.indexOf(',', c1 + 1);
    int c3 = val.indexOf(',', c2 + 1);
    int c4 = val.indexOf(',', c3 + 1);
    int c5 = val.indexOf(',', c4 + 1);
    int c6 = val.indexOf(',', c5 + 1);

    int oMonth = val.substring(0, c1).toInt();
    int oDay = val.substring(c1 + 1, c2).toInt();
    int oYear = val.substring(c2 + 1, c3).toInt();
    int oWeekday = val.substring(c3 + 1, c4).toInt();
    int oHour = val.substring(c4 + 1, c5).toInt();
    int oMinute = val.substring(c5 + 1, c6).toInt();

    rtc.setTime(oHour, oMinute, 0);
    rtc.setDate(oWeekday, oDay, oMonth, oYear);  // NOTE: weekday first
    strlcpy(country, val.substring(c6 + 1).c_str(), sizeof(country));
    strlcpy(region, "RL", sizeof(region));

    offline = true;
    configured = true;
    redrawPending = true;
    server.send(200, "text/plain", "Info set to: " + val);
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

void scanNetworks() {
  availableNetworks = "";
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; ++i) {
    availableNetworks += "," + WiFi.SSID(i);
  }
  WiFi.scanDelete();
}

// Access point + web server. Stays awake until done or idle, then returns.
void runPortal() {
  Serial.begin(115200);
  portalActive = true;

  if (frameValid) {  // woken by BOOT: give feedback right away
    startingWifi = true;
    show(false);
    startingWifi = false;
  }

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  scanNetworks();
  WiFi.softAP(ssid /*, password*/);
  apip = WiFi.softAPIP().toString();
  if (page == 5 && !offline) connectSaved();

  server.on("/", handleRoot);
  server.on("/set1", handleSet1);  // SSID
  server.on("/set2", handleSet2);  // Password
  server.on("/set3", handleSet3);  // Settings
  server.on("/set4", handleSet4);  // Offline Mode
  server.begin();

  show(true);

  bool lastState = digitalRead(BOOT_BUTTON_PIN);
  unsigned long lastPress = millis();
  lastActivity = millis();

  while (true) {
    // BOOT toggles between the settings page and the main page
    bool currentState = digitalRead(BOOT_BUTTON_PIN);
    if (lastState == HIGH && currentState == LOW && millis() - lastPress > DEBOUNCE_MS) {
      lastPress = millis();
      if (page == 5) {
        page = 4;
        break;
      }
      page = 5;
      finishing = false;
      lastActivity = millis();
      show(true);
    }
    lastState = currentState;

    server.handleClient();

    if (redrawPending) {
      redrawPending = false;
      readSensors();
      if (page == 4) updateWeather();
      show(true);
    } else {
      minuteUpdate();
    }

    if (page == 1 && WiFi.softAPgetStationNum() > 0) {
      page = 2;
      lastActivity = millis();
      show(true);
    }

    unsigned long limit = finishing ? DONE_TIMEOUT_MS
                                    : (page == 5 ? SETTINGS_TIMEOUT_MS : SETUP_TIMEOUT_MS);
    if (millis() - lastActivity > limit) break;

    delay(10);  // lets the CPU idle
  }

  server.stop();
  portalActive = false;  // from here the weather update may reconnect by itself

  if (configured || page == 4 || page == 5) {
    page = 4;
    configured = true;
    if (!haveWeather || minutesSinceWeather >= weatherInterval()) updateWeather();
  } else {
    page = 1;  // never set up: sleep until BOOT is pressed
  }

  radioOff();
  readSensors();
  show(true);
}

// =====================================================================
//  Power
// =====================================================================

void holdBoardPower() {
  // GPIO17 keeps the battery switched on. The hold keeps it HIGH through sleep.
  pinMode(VBAT_PWR, OUTPUT);
  digitalWrite(VBAT_PWR, HIGH);
  gpio_hold_en((gpio_num_t)VBAT_PWR);

  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);

  // Keep these pins unchanged during light sleep
  const int pins[] = { VBAT_PWR, EPD_PWR, EPD_CS, EPD_DC, EPD_RST, EPD_BUSY, EPD_SCK, EPD_MOSI, LED_PIN };
  for (int pin : pins) gpio_sleep_sel_dis((gpio_num_t)pin);
}

void goToSleep() {
  radioOff();

  // Otherwise a held button would wake the chip again immediately
  while (digitalRead(BOOT_BUTTON_PIN) == LOW) delay(10);
  delay(50);

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  esp_sleep_enable_ext1_wakeup(1ULL << BOOT_BUTTON_PIN, ESP_EXT1_WAKEUP_ANY_LOW);

  if (configured) {
    // Wake at the start of the next minute (or at once if it already passed)
    int second = rtc.getSecond();
    int seconds = (rtc.getMinute() == lastMinute) ? 60 - second : 1;
    esp_sleep_enable_timer_wakeup(constrain(seconds, 1, 60) * 1000000ULL);
  }

  esp_deep_sleep_start();
}

void IRAM_ATTR onBootPress() {
  bootPressed = true;
}

void setup() {
  holdBoardPower();  // must be first
  setCpuFrequencyMhz(CPU_MHZ);
  rtc_gpio_deinit(BOOT_BUTTON_PIN);  // back to a normal input after wake-up
  pinMode(BOOT_BUTTON_PIN, INPUT);

  Wire.begin(I2C_SDA, I2C_SCL);
  rtc.begin();

  switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_TIMER:  // new minute
      attachInterrupt(BOOT_BUTTON_PIN, onBootPress, FALLING);
      minuteUpdate();
      detachInterrupt(BOOT_BUTTON_PIN);
      if (bootPressed || digitalRead(BOOT_BUTTON_PIN) == LOW) {
        page = 5;
        runPortal();
      }
      break;
    case ESP_SLEEP_WAKEUP_EXT1:  // BOOT button
      page = configured ? 5 : 1;
      runPortal();
      break;
    default:  // power on
      readSensors();
      runPortal();
      break;
  }

  goToSleep();
}

void loop() {
  // Never reached: setup() ends in deep sleep
}