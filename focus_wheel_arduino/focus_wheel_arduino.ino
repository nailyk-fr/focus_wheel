
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_NeoPixel.h>

// ============================================================
// FOCUS WHEEL v2.4
// ESP32-WROOM-32 / FW2 key-value protocol
//
// Modular display functions and partial screen refreshing.
// Preserves established GPIO map, encoder direction and layout.
// ============================================================


// ============================================================
// 1. HARDWARE CONFIGURATION
// ============================================================

// TFT
#define TFT_CS  13
#define TFT_DC  27
#define TFT_RST 26
#define TFT_BL  16

Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);

// Rotary encoder
#define ENC_A  32
#define ENC_B  33
#define ENC_SW 25

int lastA = HIGH;
bool lastButtonReading = HIGH;
bool buttonState = HIGH;

unsigned long lastDebounceTime = 0;
unsigned long lastEncoderEvent = 0;

const unsigned long debounceDelay = 40;
const unsigned long encoderDebounce = 5;

// NeoPixels
#define LED_PIN 4
#define LED_COUNT 7
#define LED_BRIGHTNESS 35

Adafruit_NeoPixel leds(
  LED_COUNT,
  LED_PIN,
  NEO_GRB + NEO_KHZ800
);


// ============================================================
// 2. SERIAL PROTOCOL
// ============================================================

#define FIELD_SEPARATOR 0x1C
#define MESSAGE_END     0x1D
#define MAX_MESSAGE     768

String incoming;
bool rxOverflow = false;


// ============================================================
// 3. SYSTEM STATE
// ============================================================

int volume = 0;
int normalVolume = -1;
int secondaryVolume = -1;

int cpuUsage = -1;
int gpuUsage = -1;
int memoryUsage = -1;

int cpuTemp = -1;
int gpuTemp = -1;

int gpuMemUsed = -1;
int gpuMemTotal = -1;

bool volumeValid = false;

String currentArtist;
String currentTrack;
String playbackStatus = "STOPPED";

uint8_t cpuHistory[60] = {0};
uint8_t gpuHistory[60] = {0};


// ============================================================
// 4. DISPLAY DIRTY FLAGS
//
// Each section is refreshed independently.
// ============================================================

bool dirtyHeader = true;
bool dirtyMemory = true;
bool dirtyTrack = true;
bool dirtyCPU = true;
bool dirtyGPU = true;

bool dirtyCPUHistory = true;
bool dirtyGPUHistory = true;

bool dashboardInitialized = false;


// ============================================================
// 5. GENERAL HELPERS
// ============================================================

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
      int hi = hexValue(value[i + 1]);
      int lo = hexValue(value[i + 2]);

      if (hi >= 0 && lo >= 0) {
        result += (char)((hi << 4) | lo);
        i += 2;
      } else {
        result += value[i];
      }
    } else {
      result += value[i];
    }
  }

  return result;
}


// Returns true only when valid history data changed.
bool decodeHistory(const String &hex, uint8_t *destination) {
  if (hex.length() != 120) return false;

  uint8_t temporary[60];

  for (int i = 0; i < 60; i++) {
    int hi = hexValue(hex[i * 2]);
    int lo = hexValue(hex[i * 2 + 1]);

    if (hi < 0 || lo < 0) return false;

    int value = (hi << 4) | lo;
    temporary[i] = (uint8_t)constrain(value, 0, 100);
  }

  bool changed = false;

  for (int i = 0; i < 60; i++) {
    if (destination[i] != temporary[i]) {
      changed = true;
      break;
    }
  }

  if (changed) {
    memcpy(destination, temporary, sizeof(temporary));
  }

  return changed;
}


// ============================================================
// 6. LED MANAGEMENT
// ============================================================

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

  if (position < 85) {
    return leds.Color(
      255 - position * 3,
      0,
      position * 3
    );
  }

  if (position < 170) {
    position -= 85;

    return leds.Color(
      0,
      position * 3,
      255 - position * 3
    );
  }

  position -= 170;

  return leds.Color(
    position * 3,
    255 - position * 3,
    0
  );
}


unsigned long lastPartyUpdate = 0;
uint8_t partyHue = 0;

const unsigned long partyInterval = 110;


void updateLEDs() {
  leds.clear();

  if (!volumeValid || volume <= 0) {
    leds.show();
    return;
  }

  if (volume >= 100) {
    for (int i = 0; i < LED_COUNT; i++) {
      leds.setPixelColor(i, wheelColour(partyHue));
    }

    leds.show();
    return;
  }

  int active = map(volume, 0, 100, 0, LED_COUNT);

  uint32_t colour = volumeLedColour(volume);

  for (int i = 0; i < active; i++) {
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

  for (int i = 0; i < LED_COUNT; i++) {
    leds.setPixelColor(i, colour);
  }

  leds.show();
}


void testLEDs() {
  for (int i = 0; i < LED_COUNT; i++) {
    leds.clear();
    leds.setPixelColor(i, leds.Color(255, 255, 255));
    leds.show();
    delay(100);
  }

  leds.clear();
  leds.show();
}


// ============================================================
// 7. PC COMMANDS
// ============================================================

void sendCommand(const String &action, int delta = 0) {
  Serial.print("FW2");
  Serial.write(FIELD_SEPARATOR);

  Serial.print("type=COMMAND");
  Serial.write(FIELD_SEPARATOR);

  Serial.print("action=");
  Serial.print(action);

  if (action == "volume") {
    Serial.write(FIELD_SEPARATOR);
    Serial.print("delta=");
    Serial.print(delta);
  }

  Serial.write(MESSAGE_END);
}


void changeVolume(int amount) {
  sendCommand("volume", amount);
}


void togglePlayback() {
  sendCommand("playpause");
}


// ============================================================
// 8. ENCODER MANAGEMENT
// ============================================================

void readEncoder() {
  int currentA = digitalRead(ENC_A);

  if (currentA != lastA && currentA == LOW) {
    unsigned long now = millis();

    if (now - lastEncoderEvent >= encoderDebounce) {
      lastEncoderEvent = now;

      // Preserve confirmed v2.0 direction.
      if (digitalRead(ENC_B) != currentA) {
        changeVolume(-2);
      } else {
        changeVolume(2);
      }
    }
  }

  lastA = currentA;
}


void readButton() {
  bool reading = digitalRead(ENC_SW);

  if (reading != lastButtonReading) {
    lastDebounceTime = millis();
  }

  if (millis() - lastDebounceTime > debounceDelay &&
      reading != buttonState) {

    buttonState = reading;

    if (buttonState == LOW) {
      togglePlayback();
    }
  }

  lastButtonReading = reading;
}


// ============================================================
// 9. SERIAL MESSAGE PROCESSING
// ============================================================

void processField(const String &field) {
  int eq = field.indexOf('=');

  if (eq < 1) return;

  String key = field.substring(0, eq);
  String value = decodeValue(field.substring(eq + 1));

  if (key == "volume") {
    int v = constrain(value.toInt(), 0, 100);

    if (!volumeValid || volume != v) {
      volume = v;
      volumeValid = true;

      dirtyHeader = true;
      updateLEDs();
    }
  }

  else if (key == "normalvolume") {
    int v = constrain(value.toInt(), 0, 100);
    if (normalVolume != v) { normalVolume = v; dirtyHeader = true; }
  }

  else if (key == "secondaryvol") {
    int v = value.toInt();
    if (v < 0) v = -1; else v = constrain(v, 0, 100);
    if (secondaryVolume != v) { secondaryVolume = v; dirtyHeader = true; }
  }

  else if (key == "status") {
    if (playbackStatus != value) {
      playbackStatus = value;
      dirtyHeader = true;
    }
  }

  else if (key == "artist") {
    if (currentArtist != value) {
      currentArtist = value;
      dirtyTrack = true;
    }
  }

  else if (key == "title") {
    if (currentTrack != value) {
      currentTrack = value;
      dirtyTrack = true;
    }
  }

  else if (key == "cpu") {
    int v = value.toInt();

    if (cpuUsage != v) {
      cpuUsage = v;
      dirtyCPU = true;
    }
  }

  else if (key == "gpu") {
    int v = value.toInt();

    if (gpuUsage != v) {
      gpuUsage = v;
      dirtyGPU = true;
    }
  }

  else if (key == "memory") {
    int v = value.toInt();

    if (memoryUsage != v) {
      memoryUsage = v;
      dirtyMemory = true;
    }
  }

  else if (key == "cputemp") {
    int v = value.toInt();

    if (cpuTemp != v) {
      cpuTemp = v;
      dirtyCPU = true;
    }
  }

  else if (key == "gputemp") {
    int v = value.toInt();

    if (gpuTemp != v) {
      gpuTemp = v;
      dirtyGPU = true;
    }
  }

  else if (key == "gpumem") {
    gpuMemUsed = value.toInt();
  }

  else if (key == "gpumemtotal") {
    gpuMemTotal = value.toInt();
  }

  else if (key == "cpuhist") {
    if (decodeHistory(value, cpuHistory)) {
      dirtyCPUHistory = true;
    }
  }

  else if (key == "gpuhist") {
    if (decodeHistory(value, gpuHistory)) {
      dirtyGPUHistory = true;
    }
  }
}


void processPCMessage(const String &message) {
  if (!message.startsWith("FW2")) return;

  int separator = message.indexOf((char)FIELD_SEPARATOR);

  if (separator < 0 ||
      message.substring(0, separator) != "FW2") {
    return;
  }

  String payload = message.substring(separator + 1);

  if (payload.indexOf("type=STATE") < 0) return;

  int pos = 0;

  while (pos <= payload.length()) {
    int next = payload.indexOf((char)FIELD_SEPARATOR, pos);

    String field = (next < 0)
      ? payload.substring(pos)
      : payload.substring(pos, next);

    processField(field);

    if (next < 0) break;

    pos = next + 1;
  }
}


void readPCSerial() {
  while (Serial.available()) {
    uint8_t c = Serial.read();

    if (c == MESSAGE_END) {
      if (!rxOverflow && incoming.length()) {
        processPCMessage(incoming);
      }

      incoming = "";
      rxOverflow = false;
    }

    else if (c != '\r' && c != '\n' && !rxOverflow) {
      if (incoming.length() < MAX_MESSAGE) {
        incoming += (char)c;
      } else {
        incoming = "";
        rxOverflow = true;
      }
    }
  }
}


// ============================================================
// 10. DISPLAY DRAWING HELPERS
// ============================================================

void drawPlaybackIcon(int x, int y) {
  if (playbackStatus == "PLAYING") {
    tft.fillTriangle(
      x, y,
      x, y + 10,
      x + 8, y + 5,
      ST77XX_GREEN
    );
  }

  else if (playbackStatus == "PAUSED") {
    tft.fillRect(x, y, 3, 10, ST77XX_YELLOW);
    tft.fillRect(x + 5, y, 3, 10, ST77XX_YELLOW);
  }

  else {
    tft.drawCircle(x + 4, y + 5, 4, ST77XX_RED);
  }
}


void drawBar(
  int x, int y, int w, int h,
  int value, uint16_t colour
) {
  tft.drawRect(x, y, w, h, 0x7BEF);

  tft.fillRect(
    x + 1, y + 1,
    w - 2, h - 2,
    ST77XX_BLACK
  );

  if (value >= 0) {
    int fill = map(
      constrain(value, 0, 100),
      0, 100,
      0, w - 2
    );

    if (fill > 0) {
      tft.fillRect(
        x + 1, y + 1,
        fill, h - 2,
        colour
      );
    }
  }
}


void drawVerticalBar(
  int x, int y, int w, int h,
  int value, uint16_t colour
) {
  tft.drawRect(x, y, w, h, 0x7BEF);

  tft.fillRect(
    x + 1, y + 1,
    w - 2, h - 2,
    ST77XX_BLACK
  );

  if (value >= 0) {
    int fill = map(
      constrain(value, 0, 100),
      0, 100,
      0, h - 2
    );

    if (fill > 0) {
      tft.fillRect(
        x + 1,
        y + h - 1 - fill,
        w - 2,
        fill,
        colour
      );
    }
  }
}


uint16_t blend565(
  uint16_t a, uint16_t b,
  uint8_t amount
) {
  uint8_t ar = (a >> 11) & 0x1F;
  uint8_t ag = (a >> 5) & 0x3F;
  uint8_t ab = a & 0x1F;

  uint8_t br = (b >> 11) & 0x1F;
  uint8_t bg = (b >> 5) & 0x3F;
  uint8_t bb = b & 0x1F;

  uint8_t r = ar + ((int)(br - ar) * amount) / 255;
  uint8_t g = ag + ((int)(bg - ag) * amount) / 255;
  uint8_t bl = ab + ((int)(bb - ab) * amount) / 255;

  return ((uint16_t)r << 11) |
         ((uint16_t)g << 5) |
         bl;
}


uint16_t usageColour(int value, uint16_t lowColour) {
  const uint16_t amber = 0xFD20;
  const uint16_t orange = 0xFCA0;
  const uint16_t red = 0xF800;

  value = constrain(value, 0, 100);

  if (value < 60) {
    return blend565(
      lowColour,
      amber,
      (uint8_t)map(value, 0, 60, 0, 255)
    );
  }

  if (value < 82) {
    return blend565(
      amber,
      orange,
      (uint8_t)map(value, 60, 82, 0, 255)
    );
  }

  return blend565(
    orange,
    red,
    (uint8_t)map(value, 82, 100, 0, 255)
  );
}


void drawHistory(
  const uint8_t *data,
  int x, int y, int w, int h,
  uint16_t lowColour
) {
  tft.drawRect(x, y, w, h, 0x4208);

  tft.fillRect(
    x + 1, y + 1,
    w - 2, h - 2,
    ST77XX_BLACK
  );

  const int innerW = w - 2;
  const int innerH = h - 2;

  for (int px = 0; px < innerW; px++) {
    int sample = (px * 60) / innerW;

    int value = data[sample];
    int bar = (value * innerH) / 100;

    if (bar > 0) {
      tft.drawFastVLine(
        x + 1 + px,
        y + h - 1 - bar,
        bar,
        usageColour(value, lowColour)
      );
    }
  }
}


// ============================================================
// 11. DISPLAY SECTION: STATIC LAYOUT
// ============================================================

void initializeDashboardLayout() {
  if (dashboardInitialized) return;

  tft.setTextWrap(false);
  tft.setTextSize(1);
  tft.fillScreen(ST77XX_BLACK);

  // Header divider.
  tft.drawFastHLine(4, 14, 152, 0x4208);

  // Track section divider.
  tft.drawFastHLine(29, 44, 127, 0x4208);

  // CPU label.
  tft.setTextColor(ST77XX_GREEN);
  tft.setCursor(29, 48);
  tft.print("CPU");

  // GPU label.
  tft.setTextColor(ST77XX_CYAN);
  tft.setCursor(29, 89);
  tft.print("GPU");

  dashboardInitialized = true;
}


// ============================================================
// 12. DISPLAY SECTION: HEADER
// ============================================================

void drawMainDuckingOverlay(int bx, int by, int bw, int bh) {
  if (!volumeValid || normalVolume < 0 || normalVolume == volume) return;
  const int actualX = bx + 1 + map(volume, 0, 100, 0, bw - 2);
  const int normalX = bx + 1 + map(normalVolume, 0, 100, 0, bw - 2);
  const int left = min(actualX, normalX);
  const int span = abs(normalX - actualX);
  // Orange highlights the difference between the actual (ducked) level and
  // remembered normal level. Clamp to the bar's inner area.
  if (span > 0) tft.fillRect(left, by + 1, span, bh - 2, 0xFD20);
  tft.drawFastVLine(normalX, by, bh, ST77XX_GREEN);
}


void drawHeader() {
  tft.fillRect(3, 0, 143, 14, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(ST77XX_GREEN);
  tft.setCursor(3, 3);
  if (volumeValid) { tft.print(volume); tft.print('%'); }
  else tft.print("--%");

  if (secondaryVolume >= 0) {
    // Dual output: default output on top, independent secondary below.
    const int bx = 31, bw = 112;
    drawBar(bx, 1, bw, 5, volumeValid ? volume : -1, ST77XX_GREEN);
    drawMainDuckingOverlay(bx, 1, bw, 5);
    drawBar(bx, 8, bw, 5, secondaryVolume, 0x07FF); // light cyan
  } else {
    // Single output uses the same ducking visualization as dual output.
    const int bx = 31, bw = 112;
    drawBar(bx, 4, bw, 7, volumeValid ? volume : -1, ST77XX_GREEN);
    drawMainDuckingOverlay(bx, 4, bw, 7);
  }
  tft.fillRect(146, 0, 12, 14, ST77XX_BLACK);
  drawPlaybackIcon(148, 2);
}


// ============================================================
// 13. DISPLAY SECTION: MEMORY
// ============================================================

void drawMemorySection() {
  tft.fillRect(2, 16, 22, 108, ST77XX_BLACK);

  tft.setTextColor(ST77XX_BLUE);
  tft.setCursor(2, 17);

  if (memoryUsage >= 0) {
    tft.print(memoryUsage);
    tft.print('%');
  } else {
    tft.print("--%");
  }

  drawVerticalBar(
    4, 29, 18, 94,
    memoryUsage,
    ST77XX_BLUE
  );
}


// ============================================================
// 14. DISPLAY SECTION: TRACK INFORMATION
// ============================================================

void drawTrackLine(
  int x, int y,
  String value,
  uint16_t colour
) {
  tft.setTextColor(colour);
  tft.setCursor(x, y);

  if (value.length() > 21) {
    value = value.substring(0, 21);
  }

  tft.print(value);
}


void drawTrackSection() {
  tft.fillRect(29, 17, 127, 26, ST77XX_BLACK);

  if (currentArtist.length() > 0) {

    // Title on first line, artist on second.
    drawTrackLine(29, 18, currentTrack, ST77XX_WHITE);
    drawTrackLine(29, 30, currentArtist, 0x9CF3);

  }

  else if (currentTrack.length() > 0) {

    // Artist missing: use both lines for title.
    String line1 = currentTrack;
    String line2 = "";

    if (line1.length() > 21) {
      int splitAt = line1.lastIndexOf(' ', 21);

      if (splitAt < 1) {
        splitAt = line1.indexOf(' ', 21);
      }

      if (splitAt > 0) {
        line2 = line1.substring(splitAt + 1);
        line1 = line1.substring(0, splitAt);
      } else {
        line1 = line1.substring(0, 21);
      }
    }

    drawTrackLine(29, 18, line1, ST77XX_WHITE);
    drawTrackLine(29, 30, line2, ST77XX_WHITE);

  }

  else {

    drawTrackLine(
      29, 18,
      "No media detected",
      ST77XX_WHITE
    );
  }
}


// ============================================================
// 15. DISPLAY SECTION: CPU
// ============================================================

void drawCPUSection() {
  tft.fillRect(52, 47, 44, 11, ST77XX_BLACK);

  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(52, 48);

  if (cpuUsage >= 0) {
    tft.print(cpuUsage);
    tft.print('%');
  } else {
    tft.print("--%");
  }

  tft.fillRect(112, 47, 44, 11, ST77XX_BLACK);

  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(112, 48);

  if (cpuTemp >= 0) {
    tft.print(cpuTemp);
    tft.print((char)247);
    tft.print('C');
  } else {
    tft.print("--C");
  }
}


// ============================================================
// 16. DISPLAY SECTION: GPU
// ============================================================

void drawGPUSection() {
  tft.fillRect(52, 88, 44, 11, ST77XX_BLACK);

  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(52, 89);

  if (gpuUsage >= 0) {
    tft.print(gpuUsage);
    tft.print('%');
  } else {
    tft.print("--%");
  }

  tft.fillRect(112, 88, 44, 11, ST77XX_BLACK);

  tft.setTextColor(ST77XX_YELLOW);
  tft.setCursor(112, 89);

  if (gpuTemp >= 0) {
    tft.print(gpuTemp);
    tft.print((char)247);
    tft.print('C');
  } else {
    tft.print("--C");
  }
}


// ============================================================
// 17. DISPLAY SECTION: HISTORY GRAPHS
// ============================================================

void drawCPUHistory() {
  drawHistory(
    cpuHistory,
    29, 60, 127, 25,
    ST77XX_GREEN
  );
}


void drawGPUHistory() {
  drawHistory(
    gpuHistory,
    29, 101, 127, 22,
    ST77XX_CYAN
  );
}


// ============================================================
// 18. DISPLAY MANAGER
// ============================================================

void refreshDisplay() {
  initializeDashboardLayout();

  if (dirtyHeader) {
    drawHeader();
    dirtyHeader = false;
  }

  if (dirtyMemory) {
    drawMemorySection();
    dirtyMemory = false;
  }

  if (dirtyTrack) {
    drawTrackSection();
    dirtyTrack = false;
  }

  if (dirtyCPU) {
    drawCPUSection();
    dirtyCPU = false;
  }

  if (dirtyGPU) {
    drawGPUSection();
    dirtyGPU = false;
  }

  if (dirtyCPUHistory) {
    drawCPUHistory();
    dirtyCPUHistory = false;
  }

  if (dirtyGPUHistory) {
    drawGPUHistory();
    dirtyGPUHistory = false;
  }
}


// ============================================================
// 19. SETUP
// ============================================================

void setup() {
  Serial.begin(115200);

  // TFT initialization.
  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  tft.initR(INITR_GREENTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  // Encoder initialization.
  pinMode(ENC_A, INPUT_PULLUP);
  pinMode(ENC_B, INPUT_PULLUP);
  pinMode(ENC_SW, INPUT_PULLUP);

  lastA = digitalRead(ENC_A);

  // NeoPixel initialization.
  leds.begin();
  leds.setBrightness(LED_BRIGHTNESS);
  leds.clear();
  leds.show();

  testLEDs();

  updateLEDs();

  // Initial dashboard rendering.
  refreshDisplay();
}


// ============================================================
// 20. MAIN LOOP
// ============================================================

void loop() {
  readPCSerial();

  readEncoder();
  readButton();

  servicePartyMode();

  refreshDisplay();
}
