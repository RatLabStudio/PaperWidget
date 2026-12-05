// Copyright Rat Lab Studio 2026
// Paper Widget Official Firmware

#include <Wire.h>
#include <SPI.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeMonoBold12pt7b.h>
#include <Adafruit_SHTC3.h>
#include "background.h"
#include "fonts.h"
#include "esp_sleep.h"
#include "PCF85063A-SOLDERED.h"  // Soldered PCF85063A RTC library
#include <cmath>
#include <ArduinoJson.h>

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
#define VBAT_PWR 17  // rail enable (ON = HIGH)

// ----------- I2C pins -----------
#define I2C_SDA 47
#define I2C_SCL 48

// ----------- Settings -----------
#define SPI_CLOCK_HZ 4000000
#define SLEEP_SECONDS 60

#define BOOT_BUTTON_PIN GPIO_NUM_0
#define PWR_BUTTON_PIN GPIO_NUM_18

// ----------- EPD (1.54" D67) -----------
GxEPD2_BW<GxEPD2_154_D67, GxEPD2_154_D67::HEIGHT> display(
  GxEPD2_154_D67(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));

// ----------- Sensors / RTC -----------
Adafruit_SHTC3 shtc3;
PCF85063A rtc;

int h, m = 0;  // hour, minute
int voltageSegments = 0;
String hourStr, minStr, tmp, hum2, tt, dateString;  // Temperature, humidity
String days[8] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
String ampm;

// Access Point credentials
const char* ssid = "PaperWidget";       // Outgoing Network SSID
const char* password = "ratlabstudio";  // Outgoing Network Password

// Create web server on port 80
WebServer server(80);

String availableNetworks;  // Formatted string list of all found network SSIDs
String ssidW;              // SSID to submit to network
String passwordW;          // Password to submit to network
String apip;

String timezoneName;
Timezone local;
String cityName = "--";
String region = "RL";
String country = "Rat Lab Studio";
String countryCode = "--";

// Weather data
String wTemp = "--";
String wHumidity = "--";
String wDesc = "--";
String wIcon = "-";
float wLat = 0.0, wLon = 0.0;

bool connected = false;
bool offline = true;
int page = 1;  // Determines what page will be drawn
unsigned long lastRun = 0, lastPartialRun = 0, lastWeatherCheck = 0;
const unsigned long fullRefreshInterval = 600 * 1000;
const unsigned long partialRefreshInterval = 1 * 1000;
const unsigned long weatherCheckInterval = 10 * 1000;

const int BAT_ADC_PIN = 4;
const float VBAT_MIN = 3.3;  // 0% charge
const float VBAT_MAX = 4.2;  // 100% charge
int batteryPercentage = 0;

// Settings
bool useFahrenheit = true;
bool use12hr = true;
int dateFormat = 0;

enum DisplayColor {
  BLACK = GxEPD_BLACK,
  WHITE = GxEPD_WHITE
};

DisplayColor color = BLACK;
DisplayColor blankColor = WHITE;

void setColorMode(String colorMode) {
  if (colorMode == "Dark") {
    color = WHITE;
    blankColor = BLACK;
  } else {
    color = BLACK;
    blankColor = WHITE;
  }
}

void handleRoot() {
  String html = htmlPage;
  html.replace("%networks%", availableNetworks);
  server.send(200, "text/html", html);
}

// SSID
void handleSet1() {
  if (server.hasArg("value")) {
    ssidW = server.arg("value");
    Serial.println("SSID = " + ssidW);
    server.send(200, "text/plain", "SSID set to: " + ssidW);
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

// Password
void handleSet2() {
  if (server.hasArg("value")) {
    passwordW = server.arg("value");
    Serial.println("Password = " + passwordW);
    server.send(200, "text/plain", String(connectToNetwork()));
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

// Settings
void handleSet3() {
  if (server.hasArg("value")) {
    String val = server.arg("value");
    Serial.println("Info = " + val);

    // Find comma positions
    int firstComma = val.indexOf(',');
    int secondComma = val.indexOf(',', firstComma + 1);
    int thirdComma = val.indexOf(',', secondComma + 1);

    // Extract values
    String tempUnits = val.substring(0, firstComma);
    String timeFormat = val.substring(firstComma + 1, secondComma);
    dateFormat = val.substring(secondComma + 1, thirdComma).toInt();
    String colorMode = val.substring(thirdComma + 1);

    if (tempUnits == "fahrenheit") useFahrenheit = true;
    else useFahrenheit = false;

    if (timeFormat == "12hr") use12hr = true;
    else use12hr = false;

    setColorMode(colorMode);

    server.send(200, "text/plain", "Info set to: " + val);
    page = 4;
    update();
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

void handleSet4() {
  if (server.hasArg("value")) {
    String val = server.arg("value");
    Serial.println("Mode = " + val);

    // Find comma positions
    int c1 = val.indexOf(',');
    int c2 = val.indexOf(',', c1 + 1);
    int c3 = val.indexOf(',', c2 + 1);
    int c4 = val.indexOf(',', c3 + 1);
    int c5 = val.indexOf(',', c4 + 1);
    int c6 = val.indexOf(',', c5 + 1);

    // Extract values
    int oMonth = val.substring(0, c1).toInt();
    int oDay = val.substring(c1 + 1, c2).toInt();
    int oYear = val.substring(c2 + 1, c3).toInt();
    int oWeekday = val.substring(c3 + 1, c4).toInt();
    int oHour = val.substring(c4 + 1, c5).toInt();
    int oMinute = val.substring(c5 + 1, c6).toInt();
    String oText = val.substring(c6 + 1);

    rtc.setTime(oHour, oMinute, 0);
    rtc.setDate(oWeekday, oDay, oMonth, oYear);  // NOTE: weekday first
    country = oText;
    region = "RL";

    offline = true;
    server.send(200, "text/plain", "Info set to: " + val);
  } else {
    server.send(400, "text/plain", "Missing ?value=");
  }
}

void scanNetworks() {
  // WiFi.scanNetworks will return the number of networks found
  int n = WiFi.scanNetworks();
  if (n == 0) {
    Serial.println("no networks found");
  } else {
    Serial.print(n);
    Serial.println(" networks found");
    for (int i = 0; i < n; ++i) {
      availableNetworks += "," + WiFi.SSID(i);
      delay(10);
    }
  }
  Serial.println("");
}

String connectToNetwork() {
  WiFi.begin(ssidW, passwordW);
  Serial.print("Connecting to WiFi ..");
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED) {
    Serial.print('.');
    attempts++;
    if (attempts > 15) {
      WiFi.disconnect(true);
      return "failed";
    }
    delay(1000);
  }

  WiFi.config(WiFi.localIP(), WiFi.gatewayIP(), WiFi.subnetMask(), IPAddress(8, 8, 8, 8));
  delay(500);  // let the stack settle after STA connects alongside AP

  Serial.println("IP: " + WiFi.localIP().toString());
  Serial.println("DNS: " + WiFi.dnsIP().toString());

  Serial.println(WiFi.localIP());
  connected = true;
  offline = false;
  page = 3;
  //update();

  Serial.println(WiFi.dnsIP());

  WiFiClient client;
  HTTPClient http;
  http.begin(client, "http://ip-api.com/json");
  http.addHeader("User-Agent", "ESP32");
  int code = http.GET();

  if (code == 200) {
    String payload = http.getString();
    DynamicJsonDocument doc(4096);

    DeserializationError err = deserializeJson(doc, payload);
    if (err) {
      Serial.print("JSON parse failed: ");
      Serial.println(err.c_str());
      return "location error";
    }

    // Extract values
    timezoneName = doc["timezone"].as<String>();
    cityName = doc["city"].as<String>();
    region = doc["region"].as<String>();
    country = doc["country"].as<String>();
    countryCode = doc["countryCode"].as<String>();
    wLat = doc["lat"].as<float>();
    wLon = doc["lon"].as<float>();

    page = 4;
  } else {
    Serial.printf("IP-API Error: %d\n", code);
  }

  http.end();

  waitForSync();
  local.setLocation(timezoneName);
  String time = local.dateTime("h:i A");

  rtc.setTime(local.hour(), local.minute(), local.second());
  rtc.setDate(local.weekday() - 1, local.day(), local.month(), local.year());  // NOTE: weekday first

  Serial.print("RTC set to: ");
  Serial.print(rtc.getYear());
  Serial.print("-");
  Serial.print(rtc.getMonth());
  Serial.print("-");
  Serial.print(rtc.getDay());
  Serial.print(" (WD:");
  Serial.print(rtc.getWeekday());
  Serial.print(") ");
  Serial.print(rtc.getHour());
  Serial.print(":");
  Serial.print(rtc.getMinute());
  Serial.print(":");
  Serial.println(rtc.getSecond());

  //lastPartialRun = millis() - (local.second() * 1000);  // Sync screen wake with minute

  return "success";
}

void getWeather() {
  String lastTemp = wTemp;
  String lastDesc = wDesc;
  String lastHumidity = wHumidity;

  if (WiFi.status() == WL_CONNECTED || offline == false) {
    HTTPClient http;
    String url = "https://api.open-meteo.com/v1/forecast?latitude="
                 + String(wLat) + "&longitude=" + String(wLon) + "&current_weather=true&hourly=relativehumidity_2m";

    http.begin(url);
    int code = http.GET();

    if (code == 200) {
      String payload = http.getString();
      DynamicJsonDocument doc(8192);

      if (!deserializeJson(doc, payload)) {
        float tempC = doc["current_weather"]["temperature"];
        float tempF = (tempC * 9.0 / 5.0) + 32.0;
        if (useFahrenheit)
          wTemp = String(int(tempF));
        else
          wTemp = String(int(tempC));

        int humidity = doc["hourly"]["relativehumidity_2m"][0] | 0;
        wHumidity = String(humidity);

        int code = doc["current_weather"]["weathercode"];
        switch (code) {
          case 0:
            wDesc = "Clear";
            wIcon = "B";
            break;
          case 1:
          case 2:
          case 3:
            wDesc = "Cloudy";
            wIcon = "H";
            break;
          case 45:
          case 48:
            wDesc = "Fog";
            wIcon = "E";
            break;
          case 51:
          case 53:
            wDesc = "Drizzle";
            wIcon = "Q";
            break;
          case 61:
          case 63:
          case 65:
            wDesc = "Rain";
            wIcon = "R";
            break;
          case 71:
          case 73:
          case 75:
            wDesc = "Snow";
            wIcon = "W";
            break;
          case 95:
            wDesc = "Thunder";
            wIcon = "P";
            break;
          default: wDesc = "Wx"; wIcon = "-";
        }
      }
    } else {
      Serial.printf("Weather API error: %d\n", code);
    }
    http.end();
  } else {
    wDesc = "Clear";
    if (h >= 6 && h <= 19)
      wIcon = "B";
    else
      wIcon = "C";
    if (useFahrenheit)
      wTemp = String(tmp.toInt());
    else
      wTemp = String(((tmp.toInt() - 32) * (5 / 9)));
    wHumidity = String(batteryPercentage);
  }

  //if (lastTemp != wTemp || lastDesc != wDesc || lastHumidity != wHumidity) {
  drawWeather();
  Serial.println("Updating weather...");
  //}
}

// Draws the basic desktop to be used for several pages
void drawDesktop() {
  // Color Setup
  display.fillRect(0, 0, 200, 200, blankColor);
  display.setTextColor(color);

  //display.setFont("bold 12px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_12);

  // Ribbon
  display.setCursor(6, 14);
  display.print("Rat Lab Studio");
  display.fillRect(0, 20, 200, 1, color);

  // Desktop File
  display.drawRect(5, 28, 30, 18, color);
  display.drawRect(5, 25, 12, 3, color);

  // Desktop File 2
  display.drawRect(5, 59, 30, 18, color);
  display.drawRect(5, 56, 12, 3, color);

  // Desktop File 3
  display.drawRect(5, 90, 30, 18, color);
  display.drawRect(5, 87, 12, 3, color);

  // Window
  display.fillRect(12, 35, 180, 155, color);
  display.fillRect(10, 33, 180, 155, blankColor);
  display.drawRect(10, 33, 180, 155, color);
  display.fillRect(10, 48, 180, 1, color);
  display.drawCircle(20, 41, 4, color);
  display.drawCircle(33, 41, 4, color);
  display.drawCircle(46, 41, 4, color);

  otherTimeDesign();
}

void setupPage() {
  drawDesktop();

  // Content
  display.setCursor(20, 70);
  display.print("To set up your device,");
  display.setCursor(20, 90);
  display.print("connect to the WiFi:");
  display.setCursor(20, 110);
  display.print("  " + String(ssid));
  display.setCursor(20, 175);
  display.print("ratlabstudio.com/help");
}

void addressPage() {
  drawDesktop();

  // Content
  display.setCursor(20, 70);
  display.print("Device Connected!");
  display.setCursor(20, 90);
  display.print("Go to the website:");
  display.setCursor(20, 110);
  display.print("  http://" + apip);
  display.setCursor(20, 175);
  display.print("ratlabstudio.com/help");
}

// Page 3
void connectedPage() {
  drawDesktop();

  // Content
  display.setCursor(20, 70);
  display.print("Connection success!");
  display.setCursor(20, 100);
  display.print("Continue setup in ");
  display.setCursor(22, 120);
  display.print("browser.");
  display.setCursor(20, 175);
  display.print("ratlabstudio.com/help");
}

void mainTimeDesign() {
  // Time
  display.setTextColor(color);
  display.setFont(&Orbitron_Medium_38);
  display.setCursor(15, 110);
  display.print(tt);

  // AM / PM
  if (use12hr) {
    //display.setFont("bold 14px DejaVu_Sans_Condensed");
    display.setFont(&DejaVu_Sans_Condensed_Bold_14);
    display.fillRoundRect(155, 82, 30, 18, 2, color);
    display.setTextColor(blankColor);
    display.setCursor(159, 96);
    display.print(ampm);
  }
}
void otherTimeDesign() {
  //display.setFont("bold 12px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_12);
  display.setTextColor(color);
  display.setCursor(155, 14);
  display.print(tt);
}
void drawTime() {
  if (page == 4) {
    display.setPartialWindow(0, 75, 200, 42);

    display.firstPage();
    do {
      display.fillRect(0, 0, 200, 200, blankColor);
      mainTimeDesign();
    } while (display.nextPage());
  } else if (page == 1 || page == 2 || page == 3 || page == 5) {
    display.setPartialWindow(150, 0, 50, 20);

    display.firstPage();
    do {
      display.fillRect(0, 0, 200, 200, blankColor);
      otherTimeDesign();
    } while (display.nextPage());
  }
}

void dateDesign() {
  //display.setFont("bold 14px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_14);

  // Date
  display.setTextColor(color);
  display.setCursor(15, 145);
  display.print(dateString);

  // Weekday
  display.setCursor(90, 145);
  display.print(days[rtc.getWeekday()]);
}
void drawDate() {
  if (page != 4) return;

  display.setPartialWindow(0, 130, 200, 20);

  display.firstPage();
  do {
    display.fillRect(0, 0, 200, 200, blankColor);
    dateDesign();
  } while (display.nextPage());
}

void weatherDesign() {
  // Temperature
  //display.setFont("bold 14px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_14);
  display.setTextColor(color);
  display.setCursor(15, 55);
  if (useFahrenheit) display.print(String(wTemp) + "*F, " + String(wDesc));
  else display.print(String(wTemp) + "*C, " + String(wDesc));

  // Weather Icon
  //display.setFont("bold 22px Meteocons");
  display.setFont(&Meteocons_Regular_22);
  display.setCursor(152, 60);
  display.print(String(wIcon));
  //display.print(String(getWeatherIcon(wDesc)));
}
void humidityDesign() {
  // Humidity Icon
  //for (let i = 0; i < 6; i++) display.fillCircle(100, 180 - i * 3, 6 - i, color);
  for (int i = 0; i < 6; i++) { display.fillCircle(100, 180 - i * 3, 6 - i, color); }

  // Humidity
  //display.setFont("bold 14px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_14);
  display.setTextColor(color);
  display.setCursor(30, 182);
  display.print("O: " + String(wHumidity) + "%");
  display.setCursor(118, 182);
  display.print("I: " + String(hum2) + "%");
}
void drawWeather() {
  if (page != 4) return;

  display.setPartialWindow(0, 32, 200, 37);
  display.firstPage();
  do {
    display.fillRect(0, 0, 200, 200, blankColor);
    weatherDesign();
  } while (display.nextPage());

  display.setPartialWindow(20, 155, 160, 45);
  display.firstPage();
  do {
    display.fillRect(0, 0, 200, 200, blankColor);
    humidityDesign();
  } while (display.nextPage());
}

void mainPage() {
  // Color Setup
  display.fillRect(0, 0, 200, 200, blankColor);
  display.setTextColor(color);

  // City Name
  display.setTextColor(color);
  //display.setFont("bold 14px DejaVu_Sans_Condensed");
  display.setFont(&DejaVu_Sans_Condensed_Bold_14);
  display.setCursor(15, 25);
  display.print(country);

  // Region
  display.fillRoundRect(155, 11, 30, 18, 2, color);
  display.setTextColor(blankColor);
  display.setCursor(161, 25);
  display.print(region);

  // Humidity Lines
  //display.fillRect(16, 160, 1, 30, color);
  //display.fillRect(183, 160, 1, 30, color);

  // Time Lines
  display.fillRect(15, 71, 170, 1, color);
  display.fillRect(15, 120, 170, 1, color);

  mainTimeDesign();
  dateDesign();
  weatherDesign();
  humidityDesign();
}

void settingsPage() {
  drawDesktop();

  // Content
  if (!offline) {
    display.setCursor(20, 70);
    display.print("To configure, go to");
    display.setCursor(20, 100);
    display.print("http://" + WiFi.localIP().toString());
    display.setCursor(20, 130);
    display.print("in your browser.");
    display.setCursor(20, 175);
    display.print("ratlabstudio.com/help");
  } else {
    display.setCursor(20, 70);
    display.print("To configure, go to");
    display.setCursor(20, 100);
    display.print("http://" + apip);
    display.setCursor(20, 130);
    display.print("after connecting to");
    display.setCursor(20, 160);
    display.print("Paper Widget WiFi.");
  }
}

void epdDraw() {
  //epdWake();

  SPI.begin(EPD_SCK, -1, EPD_MOSI, EPD_CS);
  display.epd2.selectSPI(SPI, SPISettings(SPI_CLOCK_HZ, MSBFIRST, SPI_MODE0));

  display.init(115200);
  display.setRotation(0);

  display.setPartialWindow(0, 0, 200, 200);

  display.firstPage();
  do {
    if (page == 1)
      setupPage();
    else if (page == 2)
      addressPage();
    else if (page == 3)
      connectedPage();
    else if (page == 4)
      mainPage();
    else if (page == 5)
      settingsPage();
  } while (display.nextPage());

  //epdSleep();
}

void setup() {
  Serial.begin(115200);

  gpio_deep_sleep_hold_dis();
  gpio_hold_dis((gpio_num_t)VBAT_PWR);
  gpio_hold_dis((gpio_num_t)EPD_PWR);

  // Turn on battery
  pinMode(VBAT_PWR, OUTPUT);
  digitalWrite(VBAT_PWR, HIGH);
  pinMode(EPD_PWR, OUTPUT);
  digitalWrite(EPD_PWR, LOW);
  pinMode(3, OUTPUT);
  digitalWrite(3, HIGH);
  pinMode(BOOT_BUTTON_PIN, INPUT);
  delay(10);

  // Look for nearby networks
  WiFi.mode(WIFI_AP_STA);
  scanNetworks();
  delay(3000);

  // Start Access Point
  WiFi.softAP(ssid /*, password*/);
  Serial.println("Access Point Started");
  Serial.print("IP address: ");
  apip = WiFi.softAPIP().toString();
  Serial.println(apip);

  // Define routes
  server.on("/", handleRoot);
  server.on("/set1", handleSet1);  // SSID
  server.on("/set2", handleSet2);  // Password
  server.on("/set3", handleSet3);  // Settings
  server.on("/set4", handleSet4);  // Offline Mode
  server.begin();

  Wire.begin(I2C_SDA, I2C_SCL);
  rtc.begin();  // Start clock

  shtc3.begin();  // SHTC3 temperature sensor

  // Debug Networking
  /*delay(5000);
  ssidW = "Goggle Squad";
  passwordW = "Fairway#1728";
  connectToNetwork();*/

  update();
}

void updateTime() {
  h = rtc.getHour();
  int tempM = m;
  m = rtc.getMinute();
  if (h < 10) hourStr = "0" + String(h);
  else hourStr = String(h);
  if (m < 10) minStr = "0" + String(m);
  else minStr = String(m);

  // Convert 24hr to 12hr clock
  if (use12hr) {
    int hour12;

    if (h == 0) {
      hour12 = 12;
      ampm = "AM";
    } else if (h == 12) {
      hour12 = 12;
      ampm = "PM";
    } else if (h > 12) {
      hour12 = h - 12;
      ampm = "PM";
    } else {
      hour12 = h;
      ampm = "AM";
    }

    tt = String(hour12) + ":" + minStr;  // 12hr Time to display
  } else
    tt = hourStr + ":" + minStr;  // 24hr Time to display

  String tempDate = dateString;
  if (dateFormat == 1) dateString = String(rtc.getDay()) + "/" + String(rtc.getMonth()) + "/" + String(rtc.getYear() - 2000);
  else if (dateFormat == 2) dateString = String(rtc.getYear() - 2000) + "/" + String(rtc.getMonth()) + "/" + String(rtc.getDay());
  else dateString = String(rtc.getMonth()) + "/" + String(rtc.getDay()) + "/" + String(rtc.getYear() - 2000);

  if (tempM != m)
    drawTime();
  if (tempDate != dateString)
    drawDate();
}

void readSensors() {
  sensors_event_t hum, temp;
  bool ok = shtc3.getEvent(&hum, &temp);
  if (!ok) {
    delay(5);
    ok = shtc3.getEvent(&hum, &temp);
  }

  tmp = String(int(round((temp.temperature * 1.8) + 32)));
  hum2 = String(int(round(hum.relative_humidity)));

  //voltageSegments = map(readBatteryVoltage(), 3100, 4200, 0, 5);
  batteryPercentage = readBatteryPercentage();
}

int readBatteryPercentage() {
  // Configured ADC attenuation for ESP32-S3 (allows reading up to ~3.1V)
  analogSetAttenuation(ADC_11db);

  // Take an average of multiple samples to smooth out noise
  uint32_t rawMilliVolts = 0;
  const int numSamples = 16;
  for (int i = 0; i < numSamples; i++) {
    rawMilliVolts += analogReadMilliVolts(BAT_ADC_PIN);
    delay(2);
  }
  float avgAdcMilliVolts = rawMilliVolts / (float)numSamples;

  // Multiply by 2 because of the onboard 200k / 200k voltage divider
  float batteryVolts = (avgAdcMilliVolts * 2.0) / 1000.0;

  // Map the voltage to a 0% - 100% range
  float percentage = ((batteryVolts - VBAT_MIN) / (VBAT_MAX - VBAT_MIN)) * 100.0;

  // Clamp the result between 0% and 100%
  if (percentage > 100.0) percentage = 100.0;
  if (percentage < 0.0) percentage = 0.0;

  return round(percentage);
}

void updateInfo() {
  readSensors();
  getWeather();
  updateTime();
}

void update() {
  updateInfo();
  epdDraw();
}

unsigned long lastPress = 0;
const unsigned long debounceTime = 150;  // ms

void loop() {
  static bool lastState = HIGH;
  bool currentState = digitalRead(BOOT_BUTTON_PIN);

  // Detect rising edge: released → pressed
  if (lastState == HIGH && currentState == LOW) {
    unsigned long now = millis();
    if (now - lastPress > debounceTime) {
      onBootButtonPressed();
      lastPress = now;
    }
  }

  lastState = currentState;

  server.handleClient();

  unsigned long now = millis();
  if (now - lastRun >= fullRefreshInterval) {
    lastRun = now;
    lastPartialRun = now;
    update();
  } else if (now - lastWeatherCheck >= weatherCheckInterval * 10) {
    lastWeatherCheck = now;
    getWeather();
  } else if (now - lastPartialRun >= partialRefreshInterval) {
    lastPartialRun = now;
    updateTime();
  }

  if (page == 1) {
    int clients = WiFi.softAPgetStationNum();
    if (clients > 0) {
      page = 2;
      update();
    }
  }
}

void onBootButtonPressed() {
  if (page != 5) page = 5;
  else page = 4;
  update();
}
