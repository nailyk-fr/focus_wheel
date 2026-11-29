
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_NeoPixel.h>

// =====================================================
// FOCUS WHEEL - FIRMWARE V2
// ESP32-WROOM-32
// FWSP2 KEY-VALUE SERIAL PROTOCOL
// =====================================================

// ---------------- TFT ----------------

#define TFT_CS   13
#define TFT_DC   27
#define TFT_RST  26
#define TFT_BL   16

Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);

// ---------------- ENCODER ----------------

#define ENC_A  32
#define ENC_B  33
#define ENC_SW 25

int lastA = HIGH;

bool lastButtonReading = HIGH;
bool buttonState = HIGH;

unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 40;

unsigned long lastEncoderEvent = 0;
const unsigned long encoderDebounce = 5;

// ---------------- LED RING ----------------

#define LED_PIN 4
#define LED_COUNT 7
#define LED_BRIGHTNESS 35

Adafruit_NeoPixel leds(
  LED_COUNT,
  LED_PIN,
  NEO_GRB + NEO_KHZ800
);

// ---------------- PROTOCOL ----------------

#define FIELD_SEPARATOR 0x1C
#define MESSAGE_END     0x1D
#define MAX_MESSAGE     512

String incoming = "";
bool rxOverflow = false;

// ---------------- SYSTEM STATE ----------------

int volume = 0;
bool volumeValid = false;

String currentArtist = "";
String currentTrack = "";
String playbackStatus = "STOPPED";

bool displayDirty = true;

unsigned long lastPCMessage = 0;
const unsigned long connectionTimeout = 3500;

bool pcConnected = false;

// =====================================================
// UTF-8 PERCENT DECODING
// =====================================================

int hexValue(char c) {

  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;

  return -1;
}

String decodeValue(String value) {

  String result = "";

  for (int i = 0; i < value.length(); i++) {

    if (value[i] == '%' && i + 2 < value.length()) {

      int hi = hexValue(value[i + 1]);
      int lo = hexValue(value[i + 2]);

      if (hi >= 0 && lo >= 0) {

        result += (char)((hi << 4) | lo);
        i += 2;
        continue;
      }
    }

    result += value[i];
  }

  return result;
}

// =====================================================
// LED COLOURS
// =====================================================

uint32_t getLEDColour(int index) {

  if (index <= 2) {
    return leds.Color(0, 255, 0);
  }

  if (index <= 4) {
    return leds.Color(255, 180, 0);
  }

  return leds.Color(255, 0, 0);
}

// =====================================================
// UPDATE LED RING
// =====================================================

void updateLEDs() {

  leds.clear();

  if (!volumeValid) {
    leds.show();
    return;
  }

  int activeLEDs = map(volume, 0, 100, 0, LED_COUNT);

  if (volume >= 100) {
    activeLEDs = LED_COUNT;
  }

  for (int i = 0; i < activeLEDs; i++) {

    // Reverse physical LED order.
    int physicalIndex = LED_COUNT - 1 - i;

    leds.setPixelColor(
      physicalIndex,
      getLEDColour(i)
    );
  }

  leds.show();
}

// =====================================================
// STARTUP LED TEST
// =====================================================

void testLEDs() {

  for (int i = 0; i < LED_COUNT; i++) {

    leds.clear();

    leds.setPixelColor(
      i,
      leds.Color(255, 255, 255)
    );

    leds.show();

    delay(150);
  }

  leds.clear();
  leds.show();
}

// =====================================================
// SEND COMMAND TO LINUX
// =====================================================

void sendCommand(String action, int delta = 0) {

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

// =====================================================
// VOLUME CONTROL
// =====================================================

void changeVolume(int amount) {

  sendCommand("volume", amount);
}

// =====================================================
// PLAYBACK CONTROL
// =====================================================

void togglePlayback() {

  sendCommand("playpause");
}

// =====================================================
// READ ENCODER
// =====================================================

void readEncoder() {

  int currentA = digitalRead(ENC_A);

  if (currentA != lastA && currentA == LOW) {

    unsigned long now = millis();

    if (now - lastEncoderEvent >= encoderDebounce) {

      lastEncoderEvent = now;

      // Preserve confirmed working direction.

      if (digitalRead(ENC_B) != currentA) {

        changeVolume(-2);

      } else {

        changeVolume(2);
      }
    }
  }

  lastA = currentA;
}

// =====================================================
// READ BUTTON
// =====================================================

void readButton() {

  bool reading = digitalRead(ENC_SW);

  if (reading != lastButtonReading) {

    lastDebounceTime = millis();
  }

  if (millis() - lastDebounceTime > debounceDelay) {

    if (reading != buttonState) {

      buttonState = reading;

      if (buttonState == LOW) {

        togglePlayback();
      }
    }
  }

  lastButtonReading = reading;
}

// =====================================================
// PROCESS KEY-VALUE FIELD
// =====================================================

void processField(String field) {

  int equalsPosition = field.indexOf('=');

  if (equalsPosition < 1) {
    return;
  }

  String key = field.substring(0, equalsPosition);
  String value = decodeValue(
    field.substring(equalsPosition + 1)
  );

  if (key == "volume") {

    int newVolume = value.toInt();

    volume = constrain(newVolume, 0, 100);
    volumeValid = true;

  } else if (key == "status") {

    playbackStatus = value;

  } else if (key == "artist") {

    currentArtist = value;

  } else if (key == "title") {

    currentTrack = value;
  }
}

// =====================================================
// PROCESS COMPLETE PC MESSAGE
// =====================================================

void processPCMessage(String message) {

  if (!message.startsWith("FW2")) {
    return;
  }

  int separator = message.indexOf(FIELD_SEPARATOR);

  if (separator < 0) {
    return;
  }

  String version = message.substring(0, separator);

  if (version != "FW2") {
    return;
  }

  String payload = message.substring(separator + 1);

  int position = 0;

  bool isState = false;

  while (position <= payload.length()) {

    int next = payload.indexOf(
      FIELD_SEPARATOR,
      position
    );

    String field;

    if (next < 0) {

      field = payload.substring(position);

    } else {

      field = payload.substring(position, next);
    }

    if (field.startsWith("type=")) {

      if (field.substring(5) == "STATE") {
        isState = true;
      }
    }

    if (next < 0) {
      break;
    }

    position = next + 1;
  }

  if (!isState) {
    return;
  }

  int oldVolume = volume;
  bool oldVolumeValid = volumeValid;

  String oldStatus = playbackStatus;
  String oldArtist = currentArtist;
  String oldTrack = currentTrack;

  // Parse all fields.

  position = 0;

  while (position <= payload.length()) {

    int next = payload.indexOf(
      FIELD_SEPARATOR,
      position
    );

    String field;

    if (next < 0) {

      field = payload.substring(position);

    } else {

      field = payload.substring(position, next);
    }

    processField(field);

    if (next < 0) {
      break;
    }

    position = next + 1;
  }

  lastPCMessage = millis();

  if (!pcConnected) {
    pcConnected = true;
    displayDirty = true;
  }

  if (volume != oldVolume ||
      volumeValid != oldVolumeValid) {

    updateLEDs();
    displayDirty = true;
  }

  if (playbackStatus != oldStatus ||
      currentArtist != oldArtist ||
      currentTrack != oldTrack) {

    displayDirty = true;
  }
}

// =====================================================
// READ SERIAL PROTOCOL
// =====================================================

void readPCSerial() {

  while (Serial.available()) {

    uint8_t c = Serial.read();

    if (c == MESSAGE_END) {

      if (!rxOverflow && incoming.length() > 0) {

        processPCMessage(incoming);
      }

      incoming = "";
      rxOverflow = false;

    } else if (c == '\r' || c == '\n') {

      // Ignore line endings.

    } else {

      if (!rxOverflow) {

        if (incoming.length() < MAX_MESSAGE) {

          incoming += (char)c;

        } else {

          incoming = "";
          rxOverflow = true;
        }
      }
    }
  }
}

// =====================================================
// TFT DASHBOARD
// =====================================================

void drawDashboard() {

  tft.fillScreen(ST77XX_BLACK);
  tft.setTextWrap(false);

  // HEADER

  tft.setTextSize(1);
  tft.setTextColor(ST77XX_CYAN);

  tft.setCursor(5, 4);
  tft.print("FOCUS WHEEL");

  // CONNECTION INDICATOR

  tft.setCursor(119, 4);

  if (pcConnected) {

    tft.setTextColor(ST77XX_GREEN);
    tft.print("PC OK");

  } else {

    tft.setTextColor(ST77XX_RED);
    tft.print("WAIT PC");
  }

  tft.drawFastHLine(
    5, 16, 150, ST77XX_BLUE
  );

  // TRACK

  tft.setTextColor(ST77XX_WHITE);

  tft.setCursor(5, 23);
  tft.print("NOW PLAYING");

  tft.setTextColor(ST77XX_YELLOW);

  tft.setCursor(5, 36);

  if (currentTrack.length() == 0) {

    tft.print("No media detected");

  } else {

    tft.print(currentTrack.substring(0, 24));
  }

  // ARTIST

  tft.setTextColor(0xC618);
  tft.setCursor(5, 50);

  if (currentArtist.length() == 0) {

    tft.print("Unknown artist");

  } else {

    tft.print(currentArtist.substring(0, 24));
  }

  // PLAYBACK STATUS

  tft.setTextColor(ST77XX_CYAN);
  tft.setCursor(5, 67);
  tft.print("STATUS:");

  tft.setCursor(55, 67);

  if (playbackStatus == "PLAYING") {

    tft.setTextColor(ST77XX_GREEN);

  } else if (playbackStatus == "PAUSED") {

    tft.setTextColor(ST77XX_YELLOW);

  } else {

    tft.setTextColor(ST77XX_RED);
  }

  tft.print(playbackStatus);

  // VOLUME

  tft.setTextColor(ST77XX_WHITE);

  tft.setCursor(5, 87);
  tft.print("SYSTEM VOLUME");

  tft.setTextSize(2);
  tft.setTextColor(ST77XX_GREEN);

  tft.setCursor(5, 101);

  if (volumeValid) {

    tft.print(volume);
    tft.print("%");

  } else {

    tft.print("--%");
  }

  // VOLUME BAR

  tft.drawRect(
    75, 101, 80, 13, ST77XX_WHITE
  );

  if (volumeValid) {

    int barWidth = map(
      volume, 0, 100, 0, 78
    );

    if (barWidth > 0) {

      tft.fillRect(
        76, 102,
        barWidth, 11,
        ST77XX_GREEN
      );
    }
  }
}

// =====================================================
// SETUP
// =====================================================

void setup() {

  Serial.begin(115200);

  pinMode(TFT_BL, OUTPUT);
  digitalWrite(TFT_BL, HIGH);

  tft.initR(INITR_GREENTAB);
  tft.setRotation(1);

  tft.fillScreen(ST77XX_BLACK);

  pinMode(ENC_A, INPUT_PULLUP);
  pinMode(ENC_B, INPUT_PULLUP);
  pinMode(ENC_SW, INPUT_PULLUP);

  lastA = digitalRead(ENC_A);

  leds.begin();
  leds.setBrightness(LED_BRIGHTNESS);
  leds.clear();
  leds.show();

  testLEDs();

  updateLEDs();
  drawDashboard();

  displayDirty = false;
}

// =====================================================
// MAIN LOOP
// =====================================================

void loop() {

  readPCSerial();

  readEncoder();

  readButton();

  // Detect Linux disconnection.

  if (pcConnected &&
      millis() - lastPCMessage > connectionTimeout) {

    pcConnected = false;

    displayDirty = true;

    updateLEDs();
  }

  if (displayDirty) {

    drawDashboard();

    displayDirty = false;
  }
}

