#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <ArduinoJson.h>
#include <TinyGPSPlus.h>

#include <esp_system.h>
#include <mbedtls/gcm.h>

// DEMO ONLY: use a securely provisioned key in production.
// The sender and receiver must contain the same 32-byte key.
static const uint8_t ALTI_AES_KEY[32] = {
  0x41,0x4C,0x54,0x69,0x4C,0x69,0x6E,0x6B,
  0x2D,0x44,0x65,0x6D,0x6F,0x2D,0x4B,0x65,
  0x79,0x2D,0x32,0x30,0x32,0x36,0x2D,0x41,
  0x45,0x53,0x47,0x43,0x4D,0x21,0x21,0x31
};
static const size_t GCM_NONCE_LEN = 12;
static const size_t GCM_TAG_LEN = 16;
static const size_t GCM_OVERHEAD = GCM_NONCE_LEN + GCM_TAG_LEN;

// Wire format: nonce (12 bytes) || ciphertext || authentication tag (16 bytes).
bool encryptPacketGCM(const uint8_t* plaintext, size_t plaintextLen,
                      uint8_t* output, size_t outputCapacity, size_t& outputLen) {
  if (!plaintext || !output || plaintextLen == 0 ||
      outputCapacity < plaintextLen + GCM_OVERHEAD) return false;

  uint8_t nonce[GCM_NONCE_LEN];
  uint8_t tag[GCM_TAG_LEN];
  esp_fill_random(nonce, sizeof(nonce));

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, ALTI_AES_KEY, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_crypt_and_tag(
      &ctx, MBEDTLS_GCM_ENCRYPT, plaintextLen,
      nonce, sizeof(nonce), nullptr, 0,
      plaintext, output + GCM_NONCE_LEN,
      sizeof(tag), tag
    );
  }
  mbedtls_gcm_free(&ctx);
  if (rc != 0) return false;

  memcpy(output, nonce, sizeof(nonce));
  memcpy(output + GCM_NONCE_LEN + plaintextLen, tag, sizeof(tag));
  outputLen = plaintextLen + GCM_OVERHEAD;
  return true;
}

bool decryptPacketGCM(const uint8_t* input, size_t inputLen,
                      uint8_t* plaintext, size_t plaintextCapacity,
                      size_t& plaintextLen) {
  if (!input || !plaintext || inputLen <= GCM_OVERHEAD) return false;
  size_t cipherLen = inputLen - GCM_OVERHEAD;
  if (cipherLen + 1 > plaintextCapacity) return false;

  const uint8_t* nonce = input;
  const uint8_t* ciphertext = input + GCM_NONCE_LEN;
  const uint8_t* tag = input + GCM_NONCE_LEN + cipherLen;

  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, ALTI_AES_KEY, 256);
  if (rc == 0) {
    rc = mbedtls_gcm_auth_decrypt(
      &ctx, cipherLen,
      nonce, GCM_NONCE_LEN, nullptr, 0,
      tag, GCM_TAG_LEN,
      ciphertext, plaintext
    );
  }
  mbedtls_gcm_free(&ctx);
  if (rc != 0) return false;  // Includes authentication failure.

  plaintext[cipherLen] = '\0';
  plaintextLen = cipherLen;
  return true;
}


#define GROUP_ID "ALT-WEKH"
#define MEMBER_ID "M02"

// LoRa configuration
#define LORA_FREQUENCY_MHZ 866.0f
#define LORA_CS 8
#define LORA_DIO1 14
#define LORA_RST 12
#define LORA_BUSY 13
#define LORA_SCK 9
#define LORA_MISO 11
#define LORA_MOSI 10

// GPS configuration
#define GPS_RX_PIN 20
#define GPS_BAUD 9600

// SOS button
#define SOS_BUTTON_PIN 6
#define BUTTON_DEBOUNCE_MS 40
#define DOUBLE_PRESS_WINDOW_MS 600  // Two presses within this window = tamper test

// Fake GPS for demonstration
#define USE_FAKE_GPS true
#define FAKE_LATITUDE 12.7516
#define FAKE_LONGITUDE 80.1950

// LoRa radio
SX1262 radio = new Module(
  LORA_CS,
  LORA_DIO1,
  LORA_RST,
  LORA_BUSY
);

// GPS
TinyGPSPlus gps;
HardwareSerial gpsSerial(1);

// System status
bool radioReady = false;
bool haveSavedLocation = false;

// Saved coordinates
double savedLatitude = 0;
double savedLongitude = 0;

uint32_t savedLocationAt = 0;
uint32_t coordinateNumber = 0;

// Packet identifiers
String bootId;
uint32_t packetSequence = 0;

// Button debounce state
int lastButtonReading = HIGH;
int stableButtonState = HIGH;
uint32_t buttonChangedAt = 0;

// SOS button click classification: one press = valid SOS; double press = tampered SOS.
bool singlePressPending = false;
uint32_t firstPressAt = 0;


// --------------------------------------------------
// PRINT SAVED COORDINATES
// --------------------------------------------------

void printSavedLocation() {
  Serial.print(savedLatitude, 6);
  Serial.print(", ");
  Serial.println(savedLongitude, 6);
}


// --------------------------------------------------
// USE FAKE GPS WHEN NO REAL FIX HAS BEEN SAVED
// --------------------------------------------------

void useFakeGPS() {
  if (USE_FAKE_GPS && !haveSavedLocation) {
    savedLatitude = FAKE_LATITUDE;
    savedLongitude = FAKE_LONGITUDE;

    savedLocationAt = millis();
    haveSavedLocation = true;

    coordinateNumber++;

    Serial.println();
    Serial.println("Using SIMULATED GPS coordinate");

    Serial.print("Latitude: ");
    Serial.println(savedLatitude, 6);

    Serial.print("Longitude: ");
    Serial.println(savedLongitude, 6);

    Serial.println("This is not a verified live GPS fix.");
    Serial.println();
  }
}


// --------------------------------------------------
// READ REAL GPS DATA
// --------------------------------------------------

void readGPS() {
  while (gpsSerial.available()) {
    bool sentenceComplete = gps.encode(gpsSerial.read());

    if (
      sentenceComplete
      && gps.location.isUpdated()
      && gps.location.isValid()
    ) {
      uint32_t fixAge = gps.location.age();

      savedLatitude = gps.location.lat();
      savedLongitude = gps.location.lng();

      savedLocationAt = millis() - fixAge;
      haveSavedLocation = true;

      coordinateNumber++;

      Serial.print("Real GPS coordinate ");
      Serial.print(coordinateNumber);
      Serial.print(": ");

      printSavedLocation();

    }
  }
}


// --------------------------------------------------
// SEND LORA PACKET
// --------------------------------------------------

void sendPacket(const char* type, bool tamperForTest = false) {
  // Read any available real GPS data
  readGPS();

  // Use simulated coordinates if no real fix exists
  useFakeGPS();

  if (!radioReady) {
    Serial.println("Cannot send: LoRa is not ready");
    return;
  }

  bool isSOS = strcmp(type, "sos") == 0;

  uint32_t locationAgeSeconds = 0;

  if (haveSavedLocation) {
    locationAgeSeconds =
      (millis() - savedLocationAt) / 1000;
  }

  JsonDocument packet;

  packet["v"] = 1;
  packet["type"] = type;
  packet["group"] = GROUP_ID;
  packet["from"] = MEMBER_ID;
  packet["boot"] = bootId;
  packet["seq"] = ++packetSequence;

  packet["fix"] = haveSavedLocation;

  if (haveSavedLocation) {
    packet["lat"] = savedLatitude;
    packet["lon"] = savedLongitude;

    if (isSOS) {
      packet["gpsAgeSec"] = locationAgeSeconds;
      packet["coordNum"] = coordinateNumber;
    }
  }

  // Serialize JSON, then encrypt before sending over LoRa.
  String plaintext;
  serializeJson(packet, plaintext);

  uint8_t encrypted[256];
  size_t encryptedLen = 0;
  if (!encryptPacketGCM(
        reinterpret_cast<const uint8_t*>(plaintext.c_str()),
        plaintext.length(), encrypted, sizeof(encrypted), encryptedLen)) {
    Serial.println("AES-GCM encryption failed; packet not sent");
    return;
  }

  if (encryptedLen > 255) {
    Serial.println("Cannot send: encrypted packet exceeds LoRa payload limit");
    return;
  }

  // DEMO TEST ONLY: flip one ciphertext bit AFTER encryption.
  // The receiver should reject this packet because the GCM tag no longer matches.
  if (tamperForTest) {
    if (plaintext.length() == 0 || encryptedLen <= GCM_OVERHEAD) {
      Serial.println("Tamper test unavailable: empty ciphertext");
      return;
    }
    encrypted[GCM_NONCE_LEN] ^= 0x01;  // first ciphertext byte
    Serial.println("TEST MODE: ciphertext deliberately modified after encryption");
  }

  Serial.println();
  if (tamperForTest) {
    Serial.println("Sending TAMPERED encrypted SOS packet (receiver should reject)");
  } else {
    Serial.println(isSOS ? "Sending encrypted SOS packet" : "Sending encrypted position packet");
  }
  if (isSOS && haveSavedLocation) {
    Serial.print("Using coordinate: ");
    printSavedLocation();
    Serial.print("Coordinate age: ");
    Serial.print(locationAgeSeconds);
    Serial.println(" seconds");
  } else if (!isSOS) {
    Serial.print("Coordinate number: ");
    Serial.println(coordinateNumber);
  }

  Serial.print("Plaintext JSON bytes: ");
  Serial.println(plaintext.length());
  Serial.print("Encrypted payload bytes (nonce+ciphertext+tag): ");
  Serial.println(encryptedLen);

  // Wire format: 12-byte nonce || encrypted JSON || 16-byte GCM tag.
  int16_t state = radio.transmit(encrypted, encryptedLen);

  Serial.print("LoRa transmit result: ");
  Serial.println(state);

  if (state == RADIOLIB_ERR_NONE) {
    Serial.println("LoRa transmission completed");
  } else {
    Serial.println("LoRa transmission failed");
  }

  Serial.println();
}


// --------------------------------------------------
// CHECK SOS BUTTON WITH DEBOUNCING
// Single press: send a valid encrypted SOS after the double-press window.
// Double press within DOUBLE_PRESS_WINDOW_MS: send a tampered encrypted SOS.
// --------------------------------------------------
void checkButton() {
  uint32_t now = millis();
  int reading = digitalRead(SOS_BUTTON_PIN);

  if (reading != lastButtonReading) {
    lastButtonReading = reading;
    buttonChangedAt = now;
  }

  if (now - buttonChangedAt >= BUTTON_DEBOUNCE_MS &&
      reading != stableButtonState) {
    stableButtonState = reading;

    // Button press: GPIO6 is connected to GND.
    if (stableButtonState == LOW) {
      Serial.println("SOS button press detected");

      if (singlePressPending &&
          (uint32_t)(now - firstPressAt) <= DOUBLE_PRESS_WINDOW_MS) {
        // Second press arrived within the allowed window.
        singlePressPending = false;
        Serial.println("DOUBLE PRESS: sending intentionally TAMPERED SOS for security test");
        sendPacket("sos", true);
      } else {
        // Start waiting to determine whether this is a single or double press.
        singlePressPending = true;
        firstPressAt = now;
        Serial.print("First press registered; press again within ");
        Serial.print(DOUBLE_PRESS_WINDOW_MS);
        Serial.println(" ms to send a tampered test packet.");
      }
    }
  }

  // If no second press arrives before the window expires, treat it as a normal SOS.
  if (singlePressPending &&
      (uint32_t)(now - firstPressAt) > DOUBLE_PRESS_WINDOW_MS) {
    singlePressPending = false;
    Serial.println("SINGLE PRESS: sending valid encrypted SOS");
    sendPacket("sos", false);
  }
}


// --------------------------------------------------
// SETUP
// --------------------------------------------------

void setup() {
  Serial.begin(115200);
  delay(1000);

  // SOS button
  pinMode(SOS_BUTTON_PIN, INPUT_PULLUP);

  lastButtonReading = digitalRead(SOS_BUTTON_PIN);
  stableButtonState = lastButtonReading;
  buttonChangedAt = millis();

  // GPS UART
  gpsSerial.begin(
    GPS_BAUD,
    SERIAL_8N1,
    GPS_RX_PIN,
    -1
  );

  // Initialize SPI for LoRa
  SPI.begin(
    LORA_SCK,
    LORA_MISO,
    LORA_MOSI,
    LORA_CS
  );

  // Initialize LoRa radio
  int16_t state = radio.begin(
    LORA_FREQUENCY_MHZ,
    125.0,
    7,
    5,
    0x12,
    10,
    8,
    1.8,
    false
  );

  radioReady = state == RADIOLIB_ERR_NONE;

  // Unique ID for this boot session
  bootId = String(esp_random(), HEX);

  Serial.println();
  Serial.println("==================================");
  Serial.println("       ALTiLink SOS Sender");
  Serial.println("==================================");

  Serial.print("Group: ");
  Serial.println(GROUP_ID);

  Serial.print("Member: ");
  Serial.println(MEMBER_ID);

  Serial.print("Radio initialization: ");
  Serial.println(state);

  if (radioReady) {
    Serial.println("LoRa ready at 866 MHz");
  } else {
    Serial.println("LoRa initialization failed");
  }

  Serial.println("GPS RX: GPIO20");
  Serial.println("SOS button: GPIO6 to GND");
  Serial.println("Button demo: single press = valid SOS; double press within 600 ms = tampered SOS");
  Serial.println("GPS updates are displayed locally; no automatic LoRa position packets are sent.");
  if (USE_FAKE_GPS) {
    Serial.println("Fake GPS mode: ENABLED");
    useFakeGPS();
  } else {
    Serial.println("Fake GPS mode: DISABLED");
    Serial.println("Waiting for real GPS fix");
  }

  Serial.println("==================================");
  Serial.println();
}


// --------------------------------------------------
// MAIN LOOP
// --------------------------------------------------

void loop() {
  // Continuously process incoming GPS bytes
  readGPS();

  // Monitor SOS button
  checkButton();

  delay(1);
}