#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_NeoPixel.h>
#include <esp_system.h>

// ============================================================
// FOCUS WHEEL v2.6.5
// ESP32-WROOM-32 / FW2 key-value protocol
//
// Additions in v2.5 and subsequent v2.6.x revisions:
// - Detects companion loss from the missing FW2 STATE heartbeat.
// - Greys the dashboard and dims the TFT backlight while disconnected.
// - Configurable online/offline backlight brightness with a soft ramp.
// - UTF-8-aware metadata transliteration and clean track-line redraw.
// - Scrolls long track titles across the title line.
// - Optional second bar for a second active PipeWire playback stream.
// - Manual duck button + PWM indicator LED.
// - Configurable NeoPixel ring shift.
// - Full-width normal-size scrolling title above the lowered memory meter.
// - LED ring holds the remembered normal volume during duck fades.
// - CPU/GPU temperature text uses configurable green/orange/red gradients.
// - Compact top section and enlarged, aligned CPU/GPU history charts.
//
// v2.6.3: quadrature encoder decoding and independent button debouncing.
// v2.6.4: dim, randomized offline NeoPixel snake animation.
// v2.6.5: fixes offline animation state declaration order and adds
// fractional brightness on the leading volume LED for smoother indication.
// Existing GPIO assignments, encoder direction and FW2 framing are kept.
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

// Backlight brightness: 0..255. Adjust these two values to taste.
// The offline value is deliberately low, not fully off.
const uint8_t BACKLIGHT_ONLINE_BRIGHTNESS  = 96;
const uint8_t BACKLIGHT_OFFLINE_BRIGHTNESS = 8;
const uint8_t BACKLIGHT_RAMP_STEP = 5;
const unsigned long BACKLIGHT_RAMP_INTERVAL = 20;

uint8_t backlightCurrent = 0;
uint8_t backlightTarget = BACKLIGHT_OFFLINE_BRIGHTNESS;
unsigned long lastBacklightRamp = 0;

// Rotary encoder
#define ENC_A  32
#define ENC_B  33
#define ENC_SW 25

// Quadrature decoder state. The state table cancels short contact-bounce
// reversals instead of suppressing all encoder edges during a fixed time.
uint8_t encoderState = 0;
int8_t encoderTransition = 0;

// Pushbuttons are active-low (GPIO -> button -> GND).
bool lastButtonReading = HIGH;
bool buttonState = HIGH;
bool lastDuckButtonReading = HIGH;
bool duckButtonState = HIGH;

unsigned long lastButtonChangeMs = 0;
unsigned long lastDuckButtonChangeMs = 0;

const unsigned long BUTTON_DEBOUNCE_MS = 40;
const unsigned long DUCK_BUTTON_DEBOUNCE_MS = 40;

// One full quadrature cycle is four valid transitions on this decoder.

// NeoPixels
#define LED_PIN 4
#define LED_COUNT 7
#define LED_BRIGHTNESS 35

// Offline NeoPixel animation. This is an additional per-pixel intensity
// multiplier (0..255) on top of LED_BRIGHTNESS above. Lower it for a dimmer
// disconnected animation; raise it if the snake is difficult to see.
const uint8_t OFFLINE_ANIMATION_INTENSITY = 48;
const unsigned long OFFLINE_ANIMATION_INTERVAL_MS = 140;
const uint8_t OFFLINE_SNAKE_MIN_LENGTH = 2;
const uint8_t OFFLINE_SNAKE_MAX_LENGTH = LED_COUNT - 1;

// Declared here because setPCConnected() resets it before the animation
// implementation section later in the file.
bool offlineSnakeInitialized = false;

// Rotate the logical volume ring around the physical ring.
// Increase/decrease this value (0..LED_COUNT-1) to move the first LED.
const int LED_SHIFT = 0;

Adafruit_NeoPixel leds(
  LED_COUNT,
  LED_PIN,
  NEO_GRB + NEO_KHZ800
);

// Manual duck control. Wire the button between GPIO17 and GND.
// Active-low LED wiring: 3.3V -> resistor -> LED anode (+);
// LED cathode (-) -> GPIO21.
#define DUCK_BUTTON_PIN 17
#define DUCK_LED_PIN    21

// Indicator brightness: 0..255. The physical resistor also limits current.
const uint8_t DUCK_LED_BRIGHTNESS = 18;

bool manualDuck = false;


// ============================================================
// 2. SERIAL PROTOCOL
// ============================================================

#define FIELD_SEPARATOR 0x1C
#define MESSAGE_END     0x1D
#define MAX_MESSAGE     768

String incoming;
bool rxOverflow = false;

// Companion sends a STATE packet every ~300ms. If no valid STATE arrives
// within this window, assume the PC companion is gone/offline.
const unsigned long PC_STATE_TIMEOUT_MS = 2500;
unsigned long lastStateMessageMs = 0;
bool pcConnected = false;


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
// TFT's built-in Adafruit_GFX font is an 8-bit font, not UTF-8. Keep
// transliterated display strings so marquee indexing never splits UTF-8 bytes.
String displayArtistText;
String displayTrackText;
String playbackStatus = "STOPPED";

uint8_t cpuHistory[60] = {0};
uint8_t gpuHistory[60] = {0};


// ============================================================
// 4. DISPLAY DIRTY FLAGS
// ============================================================

bool dirtyHeader = true;
bool dirtyMemory = true;
bool dirtyTrack = true;
bool dirtyCPU = true;
bool dirtyGPU = true;

bool dirtyCPUHistory = true;
bool dirtyGPUHistory = true;

bool dashboardInitialized = false;

// Dashboard geometry for the 160x128 landscape TFT.
// Keep these coordinates together when adjusting the layout so the divider,
// memory meter, metric rows and history charts remain aligned.
const int TITLE_LINE_CHARS = 26;
const int ARTIST_LINE_CHARS = 21;
const unsigned long MARQUEE_INTERVAL_MS = 280;

const int TITLE_LINE_Y = 17;
const int ARTIST_LINE_Y = 27;
const int TRACK_DIVIDER_Y = 37;
const int MEMORY_VALUE_Y = 27;
const int MEMORY_BAR_Y = 38;
const int MEMORY_BAR_HEIGHT = 86;  // bottom edge: y=123

const int CPU_ROW_Y = 40;
const int CPU_ROW_CLEAR_Y = 39;
const int CPU_HISTORY_Y = 51;
const int CPU_HISTORY_HEIGHT = 29; // bottom edge: y=79

const int GPU_ROW_Y = 82;
const int GPU_ROW_CLEAR_Y = 81;
const int GPU_HISTORY_Y = 93;
const int GPU_HISTORY_HEIGHT = 31; // bottom edge: y=123

// Temperature thresholds in degrees Celsius. Each sensor has its own three
// points: green at/below GREEN, orange at ORANGE, and red at/above RED.
// Colors are smoothly interpolated between these thresholds.
const int CPU_TEMP_GREEN_C  = 55;
const int CPU_TEMP_ORANGE_C = 75;
const int CPU_TEMP_RED_C    = 90;

const int GPU_TEMP_GREEN_C  = 50;
const int GPU_TEMP_ORANGE_C = 70;
const int GPU_TEMP_RED_C    = 85;

const uint16_t TEMP_GREEN  = 0x07E0;
const uint16_t TEMP_ORANGE = 0xFD20;
const uint16_t TEMP_RED    = 0xF800;
int marqueeOffset = 0;
unsigned long lastMarqueeUpdate = 0;

const uint16_t UI_GREY = 0x7BEF;
const uint16_t UI_DARK_GREY = 0x4208;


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


// Convert UTF-8 metadata to printable ASCII for the TFT's built-in font.
// This also makes marquee offsets character-based rather than UTF-8-byte-based.
void appendDisplayCodepoint(String &out, uint32_t cp) {
  if (cp >= 0x20 && cp <= 0x7E) {
    out += (char)cp;
    return;
  }

  // Common punctuation used in music metadata.
  if (cp == 0x00A0) { out += ' '; return; }                 // non-breaking space
  if (cp == 0x2013 || cp == 0x2014 || cp == 0x2212) { out += '-'; return; }
  if (cp == 0x2018 || cp == 0x2019 || cp == 0x02BC) { out += '\''; return; }
  if (cp == 0x201C || cp == 0x201D) { out += '"'; return; }
  if (cp == 0x2026) { out += "..."; return; }
  if (cp == 0x2022) { out += '*'; return; }
  if (cp == 0x00DF) { out += "ss"; return; }               // ß
  if (cp == 0x00C6) { out += "AE"; return; }               // Æ
  if (cp == 0x00E6) { out += "ae"; return; }               // æ
  if (cp == 0x0152) { out += "OE"; return; }               // Œ
  if (cp == 0x0153) { out += "oe"; return; }               // œ
  if (cp == 0x00D0) { out += 'D'; return; }                // Ð
  if (cp == 0x00F0) { out += 'd'; return; }                // ð
  if (cp == 0x00DE) { out += "Th"; return; }               // Þ
  if (cp == 0x00FE) { out += "th"; return; }               // þ
  if (cp == 0x00D8) { out += 'O'; return; }                // Ø
  if (cp == 0x00F8) { out += 'o'; return; }                // ø
  if (cp == 0x0141) { out += 'L'; return; }                // Ł
  if (cp == 0x0142) { out += 'l'; return; }                // ł
  if (cp == 0x0160) { out += 'S'; return; }                // Š
  if (cp == 0x0161) { out += 's'; return; }                // š
  if (cp == 0x017D) { out += 'Z'; return; }                // Ž
  if (cp == 0x017E) { out += 'z'; return; }                // ž

  // Basic Latin accents: map each common accented group to its base letter.
  if ((cp >= 0x00C0 && cp <= 0x00C5) || (cp >= 0x00E0 && cp <= 0x00E5)) {
    out += (cp <= 0x00C5) ? 'A' : 'a'; return;
  }
  if (cp == 0x00C7 || cp == 0x00E7) { out += (cp == 0x00C7) ? 'C' : 'c'; return; }
  if ((cp >= 0x00C8 && cp <= 0x00CB) || (cp >= 0x00E8 && cp <= 0x00EB)) {
    out += (cp <= 0x00CB) ? 'E' : 'e'; return;
  }
  if ((cp >= 0x00CC && cp <= 0x00CF) || (cp >= 0x00EC && cp <= 0x00EF)) {
    out += (cp <= 0x00CF) ? 'I' : 'i'; return;
  }
  if (cp == 0x00D1 || cp == 0x00F1) { out += (cp == 0x00D1) ? 'N' : 'n'; return; }
  if ((cp >= 0x00D2 && cp <= 0x00D6) || (cp >= 0x00F2 && cp <= 0x00F6)) {
    out += (cp <= 0x00D6) ? 'O' : 'o'; return;
  }
  if ((cp >= 0x00D9 && cp <= 0x00DC) || (cp >= 0x00F9 && cp <= 0x00FC)) {
    out += (cp <= 0x00DC) ? 'U' : 'u'; return;
  }
  if (cp == 0x00DD || cp == 0x00FD || cp == 0x00FF) {
    out += (cp == 0x00DD) ? 'Y' : 'y'; return;
  }

  // Russian Cyrillic transliteration. Each Unicode character becomes one
  // or more ASCII characters; hard/soft signs are intentionally omitted.
  if (cp == 0x0401) { out += "Yo"; return; }              // Ё
  if (cp == 0x0451) { out += "yo"; return; }              // ё
  if (cp >= 0x0410 && cp <= 0x044F) {
    static const char *const translit[64] = {
      "A", "B", "V", "G", "D", "E", "Zh", "Z",
      "I", "Y", "K", "L", "M", "N", "O", "P",
      "R", "S", "T", "U", "F", "Kh", "Ts", "Ch",
      "Sh", "Shch", "", "Y", "", "E", "Yu", "Ya",
      "a", "b", "v", "g", "d", "e", "zh", "z",
      "i", "y", "k", "l", "m", "n", "o", "p",
      "r", "s", "t", "u", "f", "kh", "ts", "ch",
      "sh", "shch", "", "y", "", "e", "yu", "ya"
    };
    out += translit[cp - 0x0410];
    return;
  }

  // Combining diacritics do not need a visible placeholder.
  if (cp >= 0x0300 && cp <= 0x036F) return;

  // Unsupported scripts/symbols are shown explicitly rather than as mojibake.
  out += '?';
}


String toDisplayText(const String &input) {
  String output;
  output.reserve(input.length() + 8);

  for (size_t i = 0; i < input.length();) {
    uint8_t c0 = (uint8_t)input[i];
    uint32_t cp = 0;
    size_t count = 0;

    if (c0 < 0x80) {
      cp = c0;
      count = 1;
    } else if ((c0 & 0xE0) == 0xC0 && i + 1 < input.length()) {
      uint8_t c1 = (uint8_t)input[i + 1];
      if ((c1 & 0xC0) == 0x80) {
        cp = ((uint32_t)(c0 & 0x1F) << 6) | (c1 & 0x3F);
        count = 2;
      }
    } else if ((c0 & 0xF0) == 0xE0 && i + 2 < input.length()) {
      uint8_t c1 = (uint8_t)input[i + 1];
      uint8_t c2 = (uint8_t)input[i + 2];
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
        cp = ((uint32_t)(c0 & 0x0F) << 12) |
             ((uint32_t)(c1 & 0x3F) << 6) | (c2 & 0x3F);
        count = 3;
      }
    } else if ((c0 & 0xF8) == 0xF0 && i + 3 < input.length()) {
      uint8_t c1 = (uint8_t)input[i + 1];
      uint8_t c2 = (uint8_t)input[i + 2];
      uint8_t c3 = (uint8_t)input[i + 3];
      if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
        cp = ((uint32_t)(c0 & 0x07) << 18) |
             ((uint32_t)(c1 & 0x3F) << 12) |
             ((uint32_t)(c2 & 0x3F) << 6) | (c3 & 0x3F);
        count = 4;
      }
    }

    if (count == 0) {
      output += '?';
      i++;
    } else {
      appendDisplayCodepoint(output, cp);
      i += count;
    }
  }

  return output;
}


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


void markDashboardDirty() {
  dirtyHeader = true;
  dirtyMemory = true;
  dirtyTrack = true;
  dirtyCPU = true;
  dirtyGPU = true;
  dirtyCPUHistory = true;
  dirtyGPUHistory = true;
}


void setBacklightTarget(uint8_t target) {
  backlightTarget = target;
}


void serviceBacklight() {
  unsigned long now = millis();
  if (now - lastBacklightRamp < BACKLIGHT_RAMP_INTERVAL) return;
  lastBacklightRamp = now;

  if (backlightCurrent < backlightTarget) {
    int nextValue = backlightCurrent + BACKLIGHT_RAMP_STEP;
    backlightCurrent = (uint8_t)min(nextValue, (int)backlightTarget);
    analogWrite(TFT_BL, backlightCurrent);
  }
  else if (backlightCurrent > backlightTarget) {
    int nextValue = backlightCurrent - BACKLIGHT_RAMP_STEP;
    backlightCurrent = (uint8_t)max(nextValue, (int)backlightTarget);
    analogWrite(TFT_BL, backlightCurrent);
  }
}


void updateDuckIndicator() {
  // The indicator represents manual ducking only. Automatic ducking does
  // not affect this LED. Keep it off whenever the companion is disconnected.
  const bool shouldLight = pcConnected && manualDuck;
  const uint8_t brightness = shouldLight ? DUCK_LED_BRIGHTNESS : 0;

  // Active-low wiring: LOW turns the LED on, HIGH turns it off.
  // Invert the duty cycle so brightness=0 means fully OFF.
  analogWrite(DUCK_LED_PIN, 255 - brightness);
}


void setPCConnected(bool connected) {
  if (pcConnected == connected) return;

  pcConnected = connected;

  if (pcConnected) {
    setBacklightTarget(BACKLIGHT_ONLINE_BRIGHTNESS);
    offlineSnakeInitialized = false;
    leds.clear();
    leds.show();
  } else {
    // These are deliberately reset so stale values cannot look live.
    volumeValid = false;
    volume = 0;
    normalVolume = -1;
    secondaryVolume = -1;
    manualDuck = false;
    playbackStatus = "STOPPED";
    setBacklightTarget(BACKLIGHT_OFFLINE_BRIGHTNESS);
    leds.clear();
    leds.show();
  }

  updateDuckIndicator();
  markDashboardDirty();
}


void servicePCConnection() {
  if (pcConnected && millis() - lastStateMessageMs > PC_STATE_TIMEOUT_MS) {
    setPCConnected(false);
  }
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
    return leds.Color(255 - position * 3, 0, position * 3);
  }

  if (position < 170) {
    position -= 85;
    return leds.Color(0, position * 3, 255 - position * 3);
  }

  position -= 170;
  return leds.Color(position * 3, 255 - position * 3, 0);
}


// Scale a colour without changing its hue. Used for the partially filled
// leading pixel in volume mode, so volume changes are not quantized to one
// full LED at a time.
uint32_t scaleLedColour(uint32_t colour, uint8_t brightness) {
  uint8_t red = (colour >> 16) & 0xFF;
  uint8_t green = (colour >> 8) & 0xFF;
  uint8_t blue = colour & 0xFF;

  red = (uint16_t)red * brightness / 255;
  green = (uint16_t)green * brightness / 255;
  blue = (uint16_t)blue * brightness / 255;

  return leds.Color(red, green, blue);
}


unsigned long lastPartyUpdate = 0;
uint8_t partyHue = 0;
const unsigned long partyInterval = 110;

// State for the disconnected/offline snake. Each snake keeps one random
// colour and length for a complete lap, then a new one starts immediately.
uint32_t offlineSnakeColour = 0;
uint8_t offlineSnakeLength = OFFLINE_SNAKE_MIN_LENGTH;
int offlineSnakeHead = 0;
int8_t offlineSnakeDirection = 1;
uint8_t offlineSnakeSteps = 0;
unsigned long lastOfflineAnimation = 0;


// While ducking, keep the ring at the user's remembered normal volume.
// The TFT's master bar still shows the actual (temporarily reduced) volume.
int ledDisplayVolume() {
  return (normalVolume >= 0) ? normalVolume : volume;
}


void updateLEDs() {
  leds.clear();
  const int ringVolume = ledDisplayVolume();

  if (!pcConnected || !volumeValid || ringVolume <= 0) {
    leds.show();
    return;
  }

  if (ringVolume >= 100) {
    for (int i = 0; i < LED_COUNT; i++) {
      leds.setPixelColor(i, wheelColour(partyHue));
    }
    leds.show();
    return;
  }

  // Convert volume into LED units using hundredths of one pixel.
  // The integer part gives fully lit pixels; the remainder controls the
  // brightness of the next pixel for a smooth intermediate volume display.
  const uint16_t scaledVolume = (uint16_t)constrain(ringVolume, 0, 99) * LED_COUNT;
  const uint8_t fullPixels = scaledVolume / 100;
  const uint8_t partialPercent = scaledVolume % 100;
  const uint32_t colour = volumeLedColour(ringVolume);

  for (uint8_t i = 0; i < fullPixels; i++) {
    int physicalIndex = (LED_COUNT - 1 - i + LED_SHIFT + LED_COUNT) % LED_COUNT;
    leds.setPixelColor(physicalIndex, colour);
  }

  if (partialPercent > 0 && fullPixels < LED_COUNT) {
    const uint8_t partialBrightness = (uint16_t)partialPercent * 255 / 100;
    const int physicalIndex =
        (LED_COUNT - 1 - fullPixels + LED_SHIFT + LED_COUNT) % LED_COUNT;
    leds.setPixelColor(
      physicalIndex,
      scaleLedColour(colour, partialBrightness)
    );
  }

  leds.show();
}


void servicePartyMode() {
  if (!pcConnected || !volumeValid || ledDisplayVolume() < 100) return;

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


void startOfflineSnake() {
  // Keep the maximum below the full ring so the moving segment always has
  // at least one dark pixel separating its head from its tail.
  uint8_t minLength = constrain((int)OFFLINE_SNAKE_MIN_LENGTH, 1, LED_COUNT - 1);
  uint8_t maxLength = constrain((int)OFFLINE_SNAKE_MAX_LENGTH, minLength, LED_COUNT - 1);

  offlineSnakeLength = (uint8_t)random(minLength, maxLength + 1);
  offlineSnakeColour = wheelColour((byte)random(0, 256));
  offlineSnakeHead = random(0, LED_COUNT);
  offlineSnakeDirection = (random(0, 2) == 0) ? -1 : 1;
  offlineSnakeSteps = 0;
  offlineSnakeInitialized = true;
}


void serviceOfflineAnimation() {
  if (pcConnected) {
    offlineSnakeInitialized = false;
    return;
  }

  unsigned long now = millis();
  if (now - lastOfflineAnimation < OFFLINE_ANIMATION_INTERVAL_MS) return;
  lastOfflineAnimation = now;

  if (!offlineSnakeInitialized) startOfflineSnake();

  uint8_t red = (offlineSnakeColour >> 16) & 0xFF;
  uint8_t green = (offlineSnakeColour >> 8) & 0xFF;
  uint8_t blue = offlineSnakeColour & 0xFF;

  leds.clear();

  // Draw a fading tail behind the head. The software intensity multiplier
  // keeps this animation much dimmer than the normal volume indication.
  for (uint8_t tail = 0; tail < offlineSnakeLength; tail++) {
    uint8_t tailLevel = (offlineSnakeLength <= 1)
      ? 255
      : (uint8_t)map(tail, 0, offlineSnakeLength - 1, 255, 72);

    uint8_t intensity = (uint16_t)OFFLINE_ANIMATION_INTENSITY * tailLevel / 255;

    uint8_t r = (uint16_t)red * intensity / 255;
    uint8_t g = (uint16_t)green * intensity / 255;
    uint8_t b = (uint16_t)blue * intensity / 255;

    int pixel = offlineSnakeHead - ((int)tail * offlineSnakeDirection);
    pixel = (pixel % LED_COUNT + LED_COUNT) % LED_COUNT;
    leds.setPixelColor(pixel, r, g, b);
  }

  leds.show();

  // Move one position. After one full lap, choose a new random colour,
  // length, starting point and direction without inserting a blank frame.
  offlineSnakeHead = (offlineSnakeHead + offlineSnakeDirection + LED_COUNT) % LED_COUNT;
  offlineSnakeSteps++;

  if (offlineSnakeSteps >= LED_COUNT) {
    startOfflineSnake();
  }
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
  if (pcConnected) sendCommand("volume", amount);
}


void togglePlayback() {
  if (pcConnected) sendCommand("playpause");
}


void toggleManualDuck() {
  if (pcConnected) sendCommand("duck");
}


// ============================================================
// 8. ENCODER AND BUTTON MANAGEMENT
// ============================================================

// Full-step quadrature decoder. Invalid jumps are ignored, and bounce
// transitions in the opposite direction cancel the partial movement.
const int8_t encoderTable[16] = {
   0, -1,  1,  0,
   1,  0,  0, -1,
  -1,  0,  0,  1,
   0,  1, -1,  0
};

void readEncoder() {
  uint8_t currentState =
      (digitalRead(ENC_A) << 1) |
       digitalRead(ENC_B);

  if (currentState == encoderState) return;

  uint8_t index = (encoderState << 2) | currentState;
  encoderTransition += encoderTable[index];
  encoderState = currentState;

  // Preserve the established v2.0 direction and 2% volume step.
  if (encoderTransition >= 4) {
    encoderTransition = 0;
    changeVolume(-2);
  }
  else if (encoderTransition <= -4) {
    encoderTransition = 0;
    changeVolume(2);
  }
}


// Returns true exactly once when a debounced active-low press is detected.
// Each button has its own reading, stable state and timer.
bool updateDebouncedButton(
    uint8_t pin,
    bool &lastReading,
    bool &stableState,
    unsigned long &lastChangeMs,
    unsigned long debounceMs
) {
  bool reading = digitalRead(pin);
  unsigned long now = millis();

  if (reading != lastReading) {
    lastReading = reading;
    lastChangeMs = now;
  }

  if ((now - lastChangeMs) >= debounceMs && reading != stableState) {
    stableState = reading;
    return (stableState == LOW);
  }

  return false;
}


void readButton() {
  if (updateDebouncedButton(
        ENC_SW,
        lastButtonReading,
        buttonState,
        lastButtonChangeMs,
        BUTTON_DEBOUNCE_MS
      )) {
    togglePlayback();
  }
}


void readDuckButton() {
  if (updateDebouncedButton(
        DUCK_BUTTON_PIN,
        lastDuckButtonReading,
        duckButtonState,
        lastDuckButtonChangeMs,
        DUCK_BUTTON_DEBOUNCE_MS
      )) {
    toggleManualDuck();
  }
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
    int v = value.toInt();
    if (v < 0) v = -1;
    else v = constrain(v, 0, 100);
    if (normalVolume != v) {
      normalVolume = v;
      dirtyHeader = true;
      updateLEDs();
    }
  }

  else if (key == "secondaryvol") {
    int v = value.toInt();
    if (v < 0) v = -1;
    else v = constrain(v, 0, 100);
    if (secondaryVolume != v) {
      secondaryVolume = v;
      dirtyHeader = true;
    }
  }

  else if (key == "manualduck") {
    bool v = value.toInt() != 0;
    if (manualDuck != v) {
      manualDuck = v;
      updateDuckIndicator();
    }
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
      displayArtistText = toDisplayText(currentArtist);
      dirtyTrack = true;
    }
  }

  else if (key == "title") {
    if (currentTrack != value) {
      currentTrack = value;
      displayTrackText = toDisplayText(currentTrack);
      dirtyTrack = true;
      marqueeOffset = 0;
      lastMarqueeUpdate = millis();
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
    if (decodeHistory(value, cpuHistory)) dirtyCPUHistory = true;
  }

  else if (key == "gpuhist") {
    if (decodeHistory(value, gpuHistory)) dirtyGPUHistory = true;
  }
}


void processPCMessage(const String &message) {
  if (!message.startsWith("FW2")) return;

  int separator = message.indexOf((char)FIELD_SEPARATOR);
  if (separator < 0 || message.substring(0, separator) != "FW2") return;

  String payload = message.substring(separator + 1);
  if (payload.indexOf("type=STATE") < 0) return;

  // A complete STATE packet is the companion heartbeat.
  lastStateMessageMs = millis();
  setPCConnected(true);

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
      if (!rxOverflow && incoming.length()) processPCMessage(incoming);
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
  if (!pcConnected) {
    tft.drawCircle(x + 4, y + 5, 4, UI_GREY);
  }
  else if (playbackStatus == "PLAYING") {
    tft.fillTriangle(x, y, x, y + 10, x + 8, y + 5, ST77XX_GREEN);
  }
  else if (playbackStatus == "PAUSED") {
    tft.fillRect(x, y, 3, 10, ST77XX_YELLOW);
    tft.fillRect(x + 5, y, 3, 10, ST77XX_YELLOW);
  }
  else {
    tft.drawCircle(x + 4, y + 5, 4, ST77XX_RED);
  }
}


void drawBar(int x, int y, int w, int h, int value, uint16_t colour) {
  uint16_t border = pcConnected ? UI_GREY : UI_DARK_GREY;
  tft.drawRect(x, y, w, h, border);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);

  if (pcConnected && value >= 0) {
    int fill = map(constrain(value, 0, 100), 0, 100, 0, w - 2);
    if (fill > 0) tft.fillRect(x + 1, y + 1, fill, h - 2, colour);
  }
}


void drawVerticalBar(int x, int y, int w, int h, int value, uint16_t colour) {
  uint16_t border = pcConnected ? UI_GREY : UI_DARK_GREY;
  tft.drawRect(x, y, w, h, border);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);

  if (pcConnected && value >= 0) {
    int fill = map(constrain(value, 0, 100), 0, 100, 0, h - 2);
    if (fill > 0) tft.fillRect(x + 1, y + h - 1 - fill, w - 2, fill, colour);
  }
}


uint16_t blend565(uint16_t a, uint16_t b, uint8_t amount) {
  uint8_t ar = (a >> 11) & 0x1F;
  uint8_t ag = (a >> 5) & 0x3F;
  uint8_t ab = a & 0x1F;

  uint8_t br = (b >> 11) & 0x1F;
  uint8_t bg = (b >> 5) & 0x3F;
  uint8_t bb = b & 0x1F;

  uint8_t r = ar + ((int)(br - ar) * amount) / 255;
  uint8_t g = ag + ((int)(bg - ag) * amount) / 255;
  uint8_t bl = ab + ((int)(bb - ab) * amount) / 255;

  return ((uint16_t)r << 11) | ((uint16_t)g << 5) | bl;
}


uint16_t temperatureColour(int temperature, int greenAt, int orangeAt, int redAt) {
  // Protect against accidentally equal/reversed user-configured thresholds.
  if (orangeAt <= greenAt) orangeAt = greenAt + 1;
  if (redAt <= orangeAt) redAt = orangeAt + 1;

  if (temperature <= greenAt) return TEMP_GREEN;
  if (temperature < orangeAt) {
    uint8_t amount = (uint8_t)map(temperature, greenAt, orangeAt, 0, 255);
    return blend565(TEMP_GREEN, TEMP_ORANGE, amount);
  }
  if (temperature < redAt) {
    uint8_t amount = (uint8_t)map(temperature, orangeAt, redAt, 0, 255);
    return blend565(TEMP_ORANGE, TEMP_RED, amount);
  }
  return TEMP_RED;
}


uint16_t usageColour(int value, uint16_t lowColour) {
  const uint16_t amber = 0xFD20;
  const uint16_t orange = 0xFCA0;
  const uint16_t red = 0xF800;
  value = constrain(value, 0, 100);

  if (value < 60) {
    return blend565(lowColour, amber, (uint8_t)map(value, 0, 60, 0, 255));
  }
  if (value < 82) {
    return blend565(amber, orange, (uint8_t)map(value, 60, 82, 0, 255));
  }
  return blend565(orange, red, (uint8_t)map(value, 82, 100, 0, 255));
}


void drawHistory(const uint8_t *data, int x, int y, int w, int h, uint16_t lowColour) {
  tft.drawRect(x, y, w, h, pcConnected ? UI_DARK_GREY : UI_DARK_GREY);
  tft.fillRect(x + 1, y + 1, w - 2, h - 2, ST77XX_BLACK);

  if (!pcConnected) return;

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

  tft.drawFastHLine(4, 14, 152, UI_DARK_GREY);
  // Divider sits just below the artist row. The memory bar is in the
  // separate left-hand column and therefore does not intersect this line.
  tft.drawFastHLine(29, TRACK_DIVIDER_Y, 127, UI_DARK_GREY);

  tft.setTextColor(ST77XX_GREEN);
  tft.setCursor(29, CPU_ROW_Y);
  tft.print("CPU");

  tft.setTextColor(ST77XX_CYAN);
  tft.setCursor(29, GPU_ROW_Y);
  tft.print("GPU");

  dashboardInitialized = true;
}


// ============================================================
// 12. DISPLAY SECTION: HEADER
// ============================================================

void drawMainDuckingOverlay(int bx, int by, int bw, int bh) {
  if (!pcConnected || !volumeValid || normalVolume < 0 || normalVolume == volume) return;

  const int actualX = bx + 1 + map(volume, 0, 100, 0, bw - 2);
  const int normalX = bx + 1 + map(normalVolume, 0, 100, 0, bw - 2);
  const int left = min(actualX, normalX);
  const int span = abs(normalX - actualX);

  if (span > 0) tft.fillRect(left, by + 1, span, bh - 2, 0xFD20);
  tft.drawFastVLine(normalX, by, bh, ST77XX_GREEN);
}


void drawHeader() {
  tft.fillRect(3, 0, 143, 14, ST77XX_BLACK);
  tft.setTextSize(1);

  tft.setTextColor(pcConnected ? ST77XX_GREEN : UI_GREY);
  tft.setCursor(3, 3);
  if (pcConnected && volumeValid) {
    tft.print(volume);
    tft.print('%');
  } else {
    tft.print("--");
  }

  const int bx = 31, bw = 112;
  if (pcConnected && secondaryVolume >= 0) {
    // Top = default sink/master. Bottom = second active app stream.
    drawBar(bx, 1, bw, 5, volumeValid ? volume : -1, ST77XX_GREEN);
    drawMainDuckingOverlay(bx, 1, bw, 5);
    drawBar(bx, 8, bw, 5, secondaryVolume, 0x07FF);
  } else {
    drawBar(bx, 4, bw, 7, (pcConnected && volumeValid) ? volume : -1,
            pcConnected ? ST77XX_GREEN : UI_GREY);
    drawMainDuckingOverlay(bx, 4, bw, 7);
  }

  tft.fillRect(146, 0, 12, 14, ST77XX_BLACK);
  drawPlaybackIcon(148, 2);
}


// ============================================================
// 13. DISPLAY SECTION: MEMORY
// ============================================================

void drawMemorySection() {
  // The title now spans the top of this column; only clear the memory area
  // below the title so memory refreshes cannot erase its first characters.
  tft.fillRect(2, MEMORY_VALUE_Y, 22, 124 - MEMORY_VALUE_Y, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(pcConnected ? ST77XX_BLUE : UI_GREY);
  // Align the memory percentage with the artist row, below the full-width title.
  tft.setCursor(2, MEMORY_VALUE_Y);

  if (pcConnected && memoryUsage >= 0) {
    tft.print(memoryUsage);
    tft.print('%');
  } else {
    tft.print("--");
  }

  // Keep the bottom of the memory meter aligned with the graph area.
  drawVerticalBar(4, MEMORY_BAR_Y, 18, MEMORY_BAR_HEIGHT,
                  pcConnected ? memoryUsage : -1,
                  pcConnected ? ST77XX_BLUE : UI_GREY);
}


// ============================================================
// 14. DISPLAY SECTION: TRACK INFORMATION
// ============================================================

void drawTitleLine(int x, int y, const String &value, uint16_t colour) {
  // 160px display: x=2 leaves 156px, or 26 normal-size characters.
  // The memory meter is below this row, so the title can span its full width.
  tft.fillRect(x, y, 156, 9, ST77XX_BLACK);
  tft.setTextSize(1);
  tft.setTextColor(pcConnected ? colour : UI_GREY);
  tft.setCursor(x, y);

  if (value.length() <= TITLE_LINE_CHARS) {
    tft.print(value);
    return;
  }

  const int cycleLength = value.length() + 4;
  char window[TITLE_LINE_CHARS + 1];
  for (int i = 0; i < TITLE_LINE_CHARS; i++) {
    int source = (marqueeOffset + i) % cycleLength;
    window[i] = (source < value.length()) ? value.charAt(source) : ' ';
  }
  window[TITLE_LINE_CHARS] = '\0';
  tft.print(window);
}


void drawArtistLine(int x, int y, const String &value, uint16_t colour) {
  tft.fillRect(x, y, 127, 9, ST77XX_BLACK);
  tft.setTextSize(1);
  if (value.length() == 0) return;

  tft.setTextColor(pcConnected ? colour : UI_GREY);
  tft.setCursor(x, y);
  if (value.length() > ARTIST_LINE_CHARS) {
    tft.print(value.substring(0, ARTIST_LINE_CHARS));
  } else {
    tft.print(value);
  }
}


void drawTrackSection() {
  // Title spans the full width above the memory meter (x=2..157).
  // Artist stays on the right, sharing its row with the lowered memory %.
  if (!pcConnected) {
    drawTitleLine(2, TITLE_LINE_Y, "PC offline", ST77XX_WHITE);
    drawArtistLine(29, ARTIST_LINE_Y, "", 0x9CF3);
    return;
  }

  if (displayTrackText.length() > 0) {
    drawTitleLine(2, TITLE_LINE_Y, displayTrackText, ST77XX_WHITE);
    drawArtistLine(29, ARTIST_LINE_Y, displayArtistText, 0x9CF3);
  } else {
    drawTitleLine(2, TITLE_LINE_Y, "No media", ST77XX_WHITE);
    drawArtistLine(29, ARTIST_LINE_Y, "", 0x9CF3);
  }
}


void serviceMarquee() {
  if (!pcConnected || displayTrackText.length() <= TITLE_LINE_CHARS) return;

  unsigned long now = millis();
  if (now - lastMarqueeUpdate < MARQUEE_INTERVAL_MS) return;

  lastMarqueeUpdate = now;
  marqueeOffset = (marqueeOffset + 1) % (displayTrackText.length() + 4);
  dirtyTrack = true;
}

// ============================================================
// 15. DISPLAY SECTION: CPU
// ============================================================

void drawCPUSection() {
  tft.fillRect(52, CPU_ROW_CLEAR_Y, 44, 11, ST77XX_BLACK);
  tft.setTextColor(pcConnected ? ST77XX_WHITE : UI_GREY);
  tft.setCursor(52, CPU_ROW_Y);

  if (pcConnected && cpuUsage >= 0) {
    tft.print(cpuUsage);
    tft.print('%');
  } else {
    tft.print("--");
  }

  tft.fillRect(112, CPU_ROW_CLEAR_Y, 44, 11, ST77XX_BLACK);
  tft.setTextColor(pcConnected && cpuTemp >= 0
                     ? temperatureColour(cpuTemp, CPU_TEMP_GREEN_C, CPU_TEMP_ORANGE_C, CPU_TEMP_RED_C)
                     : UI_GREY);
  tft.setCursor(112, CPU_ROW_Y);

  if (pcConnected && cpuTemp >= 0) {
    tft.print(cpuTemp);
    tft.print((char)247);
    tft.print('C');
  } else {
    tft.print("--");
  }
}


// ============================================================
// 16. DISPLAY SECTION: GPU
// ============================================================

void drawGPUSection() {
  tft.fillRect(52, GPU_ROW_CLEAR_Y, 44, 11, ST77XX_BLACK);
  tft.setTextColor(pcConnected ? ST77XX_WHITE : UI_GREY);
  tft.setCursor(52, GPU_ROW_Y);

  if (pcConnected && gpuUsage >= 0) {
    tft.print(gpuUsage);
    tft.print('%');
  } else {
    tft.print("--");
  }

  tft.fillRect(112, GPU_ROW_CLEAR_Y, 44, 11, ST77XX_BLACK);
  tft.setTextColor(pcConnected && gpuTemp >= 0
                     ? temperatureColour(gpuTemp, GPU_TEMP_GREEN_C, GPU_TEMP_ORANGE_C, GPU_TEMP_RED_C)
                     : UI_GREY);
  tft.setCursor(112, GPU_ROW_Y);

  if (pcConnected && gpuTemp >= 0) {
    tft.print(gpuTemp);
    tft.print((char)247);
    tft.print('C');
  } else {
    tft.print("--");
  }
}


// ============================================================
// 17. DISPLAY SECTION: HISTORY GRAPHS
// ============================================================

void drawCPUHistory() {
  drawHistory(cpuHistory, 29, CPU_HISTORY_Y, 127, CPU_HISTORY_HEIGHT, ST77XX_GREEN);
}


void drawGPUHistory() {
  drawHistory(gpuHistory, 29, GPU_HISTORY_Y, 127, GPU_HISTORY_HEIGHT, ST77XX_CYAN);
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
  randomSeed((unsigned long)esp_random());

  // PWM backlight. analogWrite() is supported by current ESP32 Arduino cores.
  pinMode(TFT_BL, OUTPUT);
  analogWrite(TFT_BL, 0);
  backlightCurrent = 0;
  backlightTarget = BACKLIGHT_OFFLINE_BRIGHTNESS;

  tft.initR(INITR_GREENTAB);
  tft.setRotation(1);
  tft.fillScreen(ST77XX_BLACK);

  pinMode(ENC_A, INPUT_PULLUP);
  pinMode(ENC_B, INPUT_PULLUP);
  pinMode(ENC_SW, INPUT_PULLUP);

  // Start the quadrature decoder from the encoder's actual idle state.
  encoderState =
      (digitalRead(ENC_A) << 1) |
       digitalRead(ENC_B);
  encoderTransition = 0;

  // Manual duck pushbutton and active-low PWM indicator.
  pinMode(DUCK_BUTTON_PIN, INPUT_PULLUP);
  pinMode(DUCK_LED_PIN, OUTPUT);
  analogWrite(DUCK_LED_PIN, 255);  // Start OFF.

  // Initialize each debouncer to the actual pin state at boot.
  lastButtonReading = buttonState = digitalRead(ENC_SW);
  lastDuckButtonReading = duckButtonState = digitalRead(DUCK_BUTTON_PIN);
  lastButtonChangeMs = millis();
  lastDuckButtonChangeMs = lastButtonChangeMs;

  leds.begin();
  leds.setBrightness(LED_BRIGHTNESS);
  leds.clear();
  leds.show();
  testLEDs();

  updateLEDs();
  refreshDisplay();
}


// ============================================================
// 20. MAIN LOOP
// ============================================================

void loop() {
  readPCSerial();
  servicePCConnection();

  readEncoder();
  readButton();
  readDuckButton();

  serviceOfflineAnimation();
  servicePartyMode();
  serviceMarquee();
  serviceBacklight();
  refreshDisplay();
}
