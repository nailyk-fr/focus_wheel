#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_NeoPixel.h>

// FOCUS WHEEL v2.1 - ESP32-WROOM-32 / FW2 key-value protocol
// Preserves the established GPIO map, encoder direction and display init.

#define TFT_CS 13
#define TFT_DC 27
#define TFT_RST 26
#define TFT_BL 16
Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);

#define ENC_A 32
#define ENC_B 33
#define ENC_SW 25
int lastA = HIGH;
bool lastButtonReading = HIGH, buttonState = HIGH;
unsigned long lastDebounceTime = 0, lastEncoderEvent = 0;
const unsigned long debounceDelay = 40, encoderDebounce = 5;

#define LED_PIN 4
#define LED_COUNT 7
#define LED_BRIGHTNESS 35
Adafruit_NeoPixel leds(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

#define FIELD_SEPARATOR 0x1C
#define MESSAGE_END 0x1D
#define MAX_MESSAGE 512
String incoming;
bool rxOverflow = false;

int volume = 0, cpuUsage = -1, gpuUsage = -1, memoryUsage = -1;
int cpuTemp = -1, gpuTemp = -1, gpuMemUsed = -1, gpuMemTotal = -1;
bool volumeValid = false;
String currentArtist, currentTrack, playbackStatus = "STOPPED";
uint8_t cpuHistory[60] = {0}, gpuHistory[60] = {0};
bool displayDirty = true, pcConnected = false;
bool dashboardInitialized = false;
unsigned long lastPCMessage = 0;
const unsigned long connectionTimeout = 3500;

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

String decodeValue(const String &value) {
  String result;
  result.reserve(value.length());
  for (int i = 0; i < value.length(); i++) {
    if (value[i] == '%' && i + 2 < value.length()) {
      int hi = hexValue(value[i + 1]), lo = hexValue(value[i + 2]);
      if (hi >= 0 && lo >= 0) {
        result += (char)((hi << 4) | lo);
        i += 2;
      } else result += value[i];
    } else result += value[i];
  }
  return result;
}

void decodeHistory(const String &hex, uint8_t *destination) {
  if (hex.length() != 120) return;
  for (int i = 0; i < 60; i++) {
    int hi = hexValue(hex[i * 2]), lo = hexValue(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return;
    int value = (hi << 4) | lo;
    destination[i] = (uint8_t)constrain(value, 0, 100);
  }
}

// Smooth volume colour: green at low levels, amber/orange in the middle,
// and red near maximum. All illuminated LEDs share the same colour.
uint32_t volumeLedColour(int value) {
  value = constrain(value, 0, 100);
  uint8_t red, green;
  if (value < 65) {
    red = (uint8_t)map(value, 0, 65, 0, 255);
    green = 255;
  } else {
    red = 255;
    green = (uint8_t)map(value, 65, 100, 255, 0);
  }
  return leds.Color(red, green, 0);
}

uint32_t wheelColour(byte position) {
  position = 255 - position;
  if (position < 85) return leds.Color(255 - position * 3, 0, position * 3);
  if (position < 170) {
    position -= 85;
    return leds.Color(0, position * 3, 255 - position * 3);
  }
  position -= 170;
  return leds.Color(position * 3, 255 - position * 3, 0);
}

unsigned long lastPartyUpdate = 0;
uint8_t partyHue = 0;
const unsigned long partyInterval = 110;

void updateLEDs() {
  leds.clear();
  if (!volumeValid || volume <= 0) { leds.show(); return; }
  if (volume >= 100) {
    // Party mode is animated separately without blocking the main loop.
    for (int i = 0; i < LED_COUNT; i++) leds.setPixelColor(i, wheelColour(partyHue));
    leds.show();
    return;
  }
  int active = map(volume, 0, 100, 0, LED_COUNT);
  uint32_t colour = volumeLedColour(volume);
  for (int i = 0; i < active; i++) {
    // Corrected logical-to-physical order; wiring remains unchanged.
    int physicalIndex = LED_COUNT - 1 - i;
    leds.setPixelColor(physicalIndex, colour);
  }
  leds.show();
}

void servicePartyMode() {
  if (!volumeValid || volume < 100) return;
  unsigned long now = millis();
  if (now - lastPartyUpdate < partyInterval) return;
  lastPartyUpdate = now;
  partyHue += 7;
  uint32_t colour = wheelColour(partyHue);
  for (int i = 0; i < LED_COUNT; i++) leds.setPixelColor(i, colour);
  leds.show();
}

void testLEDs() {
  for (int i = 0; i < LED_COUNT; i++) {
    leds.clear();
    leds.setPixelColor(i, leds.Color(255, 255, 255));
    leds.show();
    delay(100);
  }
  leds.clear(); leds.show();
}

void sendCommand(const String &action, int delta = 0) {
  Serial.print("FW2"); Serial.write(FIELD_SEPARATOR);
  Serial.print("type=COMMAND"); Serial.write(FIELD_SEPARATOR);
  Serial.print("action="); Serial.print(action);
  if (action == "volume") {
    Serial.write(FIELD_SEPARATOR); Serial.print("delta="); Serial.print(delta);
  }
  Serial.write(MESSAGE_END);
}

void changeVolume(int amount) { sendCommand("volume", amount); }
void togglePlayback() { sendCommand("playpause"); }

void readEncoder() {
  int currentA = digitalRead(ENC_A);
  if (currentA != lastA && currentA == LOW) {
    unsigned long now = millis();
    if (now - lastEncoderEvent >= encoderDebounce) {
      lastEncoderEvent = now;
      // Preserve the confirmed v2.0 direction.
      if (digitalRead(ENC_B) != currentA) changeVolume(-2);
      else changeVolume(2);
    }
  }
  lastA = currentA;
}

void readButton() {
  bool reading = digitalRead(ENC_SW);
  if (reading != lastButtonReading) lastDebounceTime = millis();
  if (millis() - lastDebounceTime > debounceDelay && reading != buttonState) {
    buttonState = reading;
    if (buttonState == LOW) togglePlayback();
  }
  lastButtonReading = reading;
}

void processField(const String &field) {
  int eq = field.indexOf('=');
  if (eq < 1) return;
  String key = field.substring(0, eq);
  String value = decodeValue(field.substring(eq + 1));
  if (key == "volume") {
    int v = value.toInt(); volume = constrain(v, 0, 100); volumeValid = true;
  } else if (key == "status") playbackStatus = value;
  else if (key == "artist") currentArtist = value;
  else if (key == "title") currentTrack = value;
  else if (key == "cpu") cpuUsage = value.toInt();
  else if (key == "gpu") gpuUsage = value.toInt();
  else if (key == "memory") memoryUsage = value.toInt();
  else if (key == "cputemp") cpuTemp = value.toInt();
  else if (key == "gputemp") gpuTemp = value.toInt();
  else if (key == "gpumem") gpuMemUsed = value.toInt();
  else if (key == "gpumemtotal") gpuMemTotal = value.toInt();
  else if (key == "cpuhist") decodeHistory(value, cpuHistory);
  else if (key == "gpuhist") decodeHistory(value, gpuHistory);
}

void processPCMessage(const String &message) {
  if (!message.startsWith("FW2")) return;
  int separator = message.indexOf((char)FIELD_SEPARATOR);
  if (separator < 0 || message.substring(0, separator) != "FW2") return;
  String payload = message.substring(separator + 1);
  if (payload.indexOf("type=STATE") < 0) return;

  int oldVolume = volume; bool oldValid = volumeValid;
  String oldStatus = playbackStatus, oldArtist = currentArtist, oldTrack = currentTrack;
  int oldCpu = cpuUsage, oldGpu = gpuUsage, oldMem = memoryUsage;
  int oldCpuTemp = cpuTemp, oldGpuTemp = gpuTemp;

  int pos = 0;
  while (pos <= payload.length()) {
    int next = payload.indexOf((char)FIELD_SEPARATOR, pos);
    String field = (next < 0) ? payload.substring(pos) : payload.substring(pos, next);
    processField(field);
    if (next < 0) break;
    pos = next + 1;
  }

  lastPCMessage = millis();
  if (!pcConnected) pcConnected = true;
  if (volume != oldVolume || volumeValid != oldValid) updateLEDs();
  if (volume != oldVolume || volumeValid != oldValid || playbackStatus != oldStatus ||
      currentArtist != oldArtist || currentTrack != oldTrack || cpuUsage != oldCpu ||
      gpuUsage != oldGpu || memoryUsage != oldMem || cpuTemp != oldCpuTemp || gpuTemp != oldGpuTemp) {
    displayDirty = true;
  } else {
    // Graph samples update even when current percentages happen to be unchanged.
    displayDirty = true;
  }
}

void readPCSerial() {
  while (Serial.available()) {
    uint8_t c = Serial.read();
    if (c == MESSAGE_END) {
      if (!rxOverflow && incoming.length()) processPCMessage(incoming);
      incoming = ""; rxOverflow = false;
    } else if (c != '\r' && c != '\n' && !rxOverflow) {
      if (incoming.length() < MAX_MESSAGE) incoming += (char)c;
      else { incoming = ""; rxOverflow = true; }
    }
  }
}

// Compact PC/USB-link indicator. Green means recent serial telemetry;
// red means the companion has stopped sending frames or is disconnected.
void drawConnectionIcon(int x, int y) {
  uint16_t colour = pcConnected ? ST77XX_GREEN : ST77XX_RED;
  tft.drawRect(x, y, 12, 8, colour);       // monitor
  tft.drawFastHLine(x + 4, y + 9, 4, colour);
  tft.drawFastVLine(x + 5, y + 8, 2, colour);
  tft.drawFastHLine(x + 2, y + 11, 8, colour);
  tft.drawCircle(x + 17, y + 5, 3, colour); // link state
  tft.fillCircle(x + 17, y + 5, 1, colour);
}

void drawPlaybackIcon(int x, int y) {
  if (playbackStatus == "PLAYING") {
    tft.fillTriangle(x, y, x, y + 10, x + 8, y + 5, ST77XX_GREEN);
  } else if (playbackStatus == "PAUSED") {
    tft.fillRect(x, y, 3, 10, ST77XX_YELLOW);
    tft.fillRect(x + 5, y, 3, 10, ST77XX_YELLOW);
  } else {
    tft.drawCircle(x + 4, y + 5, 4, ST77XX_RED);
  }
}

void drawBar(int x, int y, int w, int h, int value, uint16_t colour) {
  tft.drawRect(x, y, w, h, 0x7BEF);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);
  if (value >= 0) {
    int fill = map(constrain(value, 0, 100), 0, 100, 0, w - 2);
    if (fill > 0) tft.fillRect(x + 1, y + 1, fill, h - 2, colour);
  }
}

void drawVerticalBar(int x, int y, int w, int h, int value, uint16_t colour) {
  tft.drawRect(x, y, w, h, 0x7BEF);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);
  if (value >= 0) {
    int fill = map(constrain(value, 0, 100), 0, 100, 0, h - 2);
    if (fill > 0) tft.fillRect(x + 1, y + h - 1 - fill, w - 2, fill, colour);
  }
}

uint16_t blend565(uint16_t a, uint16_t b, uint8_t amount) {
  uint8_t ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
  uint8_t br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
  uint8_t r = ar + ((int)(br - ar) * amount) / 255;
  uint8_t g = ag + ((int)(bg - ag) * amount) / 255;
  uint8_t bl = ab + ((int)(bb - ab) * amount) / 255;
  return ((uint16_t)r << 11) | ((uint16_t)g << 5) | bl;
}

uint16_t usageColour(int value, uint16_t lowColour) {
  // Preserve the chart's CPU/GPU identity at low load, then transition
  // through amber/orange and finally red as utilization becomes high.
  const uint16_t amber = 0xFD20;
  const uint16_t orange = 0xFCA0;
  const uint16_t red = 0xF800;
  value = constrain(value, 0, 100);
  if (value < 60) return blend565(lowColour, amber, (uint8_t)map(value, 0, 60, 0, 255));
  if (value < 82) return blend565(amber, orange, (uint8_t)map(value, 60, 82, 0, 255));
  return blend565(orange, red, (uint8_t)map(value, 82, 100, 0, 255));
}

void drawHistory(const uint8_t *data, int x, int y, int w, int h, uint16_t lowColour) {
  tft.drawRect(x, y, w, h, 0x4208);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);
  const int innerW = w - 2, innerH = h - 2;
  for (int px = 0; px < innerW; px++) {
    int sample = (px * 60) / innerW;
    int value = data[sample];
    int bar = (value * innerH) / 100;
    if (bar > 0) tft.drawFastVLine(x + 1 + px, y + h - 1 - bar, bar, usageColour(value, lowColour));
  }
}

void drawDashboard() {
  // Draw the fixed dashboard layout only once. Subsequent refreshes touch
  // only dynamic fields/graphs, avoiding a full-screen flash every packet.
  tft.setTextWrap(false);
  tft.setTextSize(1);

  if (!dashboardInitialized) {
    tft.fillScreen(ST77XX_BLACK);

    // Keep the header clean: connection and playback are icon-only.
    tft.drawFastHLine(4, 14, 152, 0x4208);

    tft.setTextColor(ST77XX_WHITE); tft.setCursor(4, 44); tft.print("VOL");
    tft.drawFastHLine(4, 57, 152, 0x4208);

    tft.setTextColor(ST77XX_WHITE); tft.setCursor(4, 61); tft.print("MEM");
    tft.setTextColor(ST77XX_GREEN); tft.setCursor(42, 61); tft.print("CPU");
    tft.setTextColor(ST77XX_CYAN); tft.setCursor(42, 94); tft.print("GPU");

    dashboardInitialized = true;
  }

  // Header: icon-only PC connection state and playback state.
  tft.fillRect(3, 0, 23, 14, ST77XX_BLACK);
  drawConnectionIcon(4, 1);
  tft.fillRect(146, 0, 12, 14, ST77XX_BLACK);
  drawPlaybackIcon(148, 2);

  // Media metadata: clear only the text rows, not the whole display.
  tft.fillRect(4, 17, 152, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE); tft.setCursor(4, 18);
  if (currentTrack.length()) tft.print(currentTrack.substring(0, 25));
  else tft.print("No media detected");

  tft.fillRect(4, 29, 152, 11, ST77XX_BLACK);
  tft.setTextColor(0x9CF3); tft.setCursor(4, 30);
  if (currentArtist.length()) tft.print(currentArtist.substring(0, 25));
  else tft.print("Unknown artist");

  // Volume value and bar.
  tft.fillRect(29, 40, 49, 18, ST77XX_BLACK);
  tft.setTextSize(2); tft.setTextColor(ST77XX_GREEN); tft.setCursor(29, 41);
  if (volumeValid) { tft.print(volume); tft.print('%'); }
  else tft.print("--%");
  tft.setTextSize(1);
  drawBar(82, 43, 74, 10, volumeValid ? volume : -1, ST77XX_GREEN);

  // Memory value and bar.
  tft.fillRect(4, 72, 32, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_BLUE); tft.setCursor(4, 73);
  if (memoryUsage >= 0) { tft.print(memoryUsage); tft.print('%'); }
  else tft.print("--%");
  drawVerticalBar(4, 85, 31, 35, memoryUsage, ST77XX_BLUE);

  // CPU and GPU readings. Clear fixed-width value cells to remove stale digits.
  tft.fillRect(65, 60, 39, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE); tft.setCursor(65, 61);
  if (cpuUsage >= 0) { tft.print(cpuUsage); tft.print('%'); } else tft.print("--%");
  tft.fillRect(112, 60, 44, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_YELLOW); tft.setCursor(112, 61);
  if (cpuTemp >= 0) { tft.print(cpuTemp); tft.print((char)247); tft.print('C'); }
  else tft.print("--C");
  drawHistory(cpuHistory, 42, 72, 114, 18, ST77XX_GREEN);

  tft.fillRect(65, 93, 39, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE); tft.setCursor(65, 94);
  if (gpuUsage >= 0) { tft.print(gpuUsage); tft.print('%'); } else tft.print("--%");
  tft.fillRect(112, 93, 44, 11, ST77XX_BLACK);
  tft.setTextColor(ST77XX_YELLOW); tft.setCursor(112, 94);
  if (gpuTemp >= 0) { tft.print(gpuTemp); tft.print((char)247); tft.print('C'); }
  else tft.print("--C");
  drawHistory(gpuHistory, 42, 105, 114, 18, ST77XX_CYAN);
}

void setup() {
  Serial.begin(115200);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);
  tft.initR(INITR_GREENTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  pinMode(ENC_A, INPUT_PULLUP); pinMode(ENC_B, INPUT_PULLUP); pinMode(ENC_SW, INPUT_PULLUP);
  lastA = digitalRead(ENC_A);
  leds.begin(); leds.setBrightness(LED_BRIGHTNESS); leds.clear(); leds.show();
  testLEDs(); updateLEDs(); drawDashboard(); displayDirty = false;
}

void loop() {
  readPCSerial();
  readEncoder();
  readButton();
  servicePartyMode();
  if (pcConnected && millis() - lastPCMessage > connectionTimeout) {
    pcConnected = false; displayDirty = true; updateLEDs();
  }
  if (displayDirty) { drawDashboard(); displayDirty = false; }
}
