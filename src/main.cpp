
#include <Arduino.h>
#include <STM32FreeRTOS.h>
#include <LiquidCrystal.h>
#include <SPI.h>
#include <Servo.h>
#include <queue.h>
#include <string.h>

// =========================================================
// 1. PIN DEFINITIONS
// =========================================================

// LCD1602 - 4-bit parallel mode
const int LCD_RS = D14;
const int LCD_EN = D15;
const int LCD_D4 = A5;
const int LCD_D5 = PC2;
const int LCD_D6 = PC3;
const int LCD_D7 = PC8;

// RC522 RFID reader
#define RFID_SS_PIN  D10
#define RFID_RST_PIN A2

// Laser receiver
const int LASER_RX_PIN = A3;
const int LASER_BLOCKED_THRESHOLD = 10;

// LEDs and servo
const int RED_LED_PIN = A0;
const int GREEN_LED_PIN = A1;
const int SERVO_PIN = A4;

// Servo positions
const int SERVO_LOCKED_POS = 0;
const int SERVO_UNLOCKED_POS = 90;

// =========================================================
// 2. PUZZLE SETTINGS
// =========================================================

const String SECRET_PIN = "1234";

// Authorized key fob
const byte AUTHORIZED_UID[4] = {
  0x33, 0xD8, 0x11, 0x2D
};

// Fake RFID card (decoy)
const byte DECOY_UID[4] = {
  0xAB, 0x95, 0xF9, 0x03
};

// Countdown duration
#define GAME_TIME_SECONDS 180

// Servo commands
#define SERVO_LOCK 0
#define SERVO_UNLOCK 1

// =========================================================
// 3. HARDWARE OBJECTS
// =========================================================

LiquidCrystal lcd(
  LCD_RS, LCD_EN,
  LCD_D4, LCD_D5, LCD_D6, LCD_D7
);

Servo vaultServo;

// 3x4 keypad
const byte ROWS = 4;
const byte COLS = 3;

char keys[ROWS][COLS] = {
  {'1', '2', '3'},
  {'4', '5', '6'},
  {'7', '8', '9'},
  {'*', '0', '#'}
};

// Keypad wiring
const byte rowPins[ROWS] = {
  D3, D8, D7, D5
};

const byte colPins[COLS] = {
  D4, D2, D6
};

// =========================================================
// 4. GAME STATE
// =========================================================

enum VaultStage {
  STAGE_PIN = 0,
  STAGE_LASER = 1,
  STAGE_RFID = 2,
  STAGE_UNLOCKED = 3,
  STAGE_EXPIRED = 4
};

static VaultStage currentStage = STAGE_PIN;
static String enteredPin = "";

// FreeRTOS objects
SemaphoreHandle_t lcdMutex = nullptr;
SemaphoreHandle_t stateMutex = nullptr;
SemaphoreHandle_t serialMutex = nullptr;

QueueHandle_t servoQueue = nullptr;

// Countdown start
TickType_t gameStartTick = 0;

// =========================================================
// 5. LOGGING AND STATE HELPERS
// =========================================================

const char* stageName(VaultStage stage) {
  switch (stage) {
    case STAGE_PIN: return "STAGE_1_PIN";
    case STAGE_LASER: return "STAGE_2_LASER";
    case STAGE_RFID: return "STAGE_3_RFID";
    case STAGE_UNLOCKED: return "STAGE_4_UNLOCKED";
    case STAGE_EXPIRED: return "STAGE_EXPIRED";
    default: return "UNKNOWN";
  }
}

void logLine(const char* tag, const char* msg) {
  if (serialMutex != nullptr &&
      xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    Serial.print("[");
    Serial.print(millis());
    Serial.print(" ms][");
    Serial.print(tag);
    Serial.print("] ");
    Serial.println(msg);

    xSemaphoreGive(serialMutex);
  }
}

VaultStage getCurrentStage() {
  VaultStage stage = STAGE_PIN;

  if (stateMutex != nullptr &&
      xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    stage = currentStage;
    xSemaphoreGive(stateMutex);
  }

  return stage;
}

void setStage(VaultStage nextStage, const char* reason) {
  VaultStage previousStage = STAGE_PIN;
  bool changed = false;

  if (stateMutex != nullptr &&
      xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    previousStage = currentStage;
    changed = previousStage != nextStage;

    currentStage = nextStage;

    if (nextStage != STAGE_PIN) {
      enteredPin = "";
    }

    xSemaphoreGive(stateMutex);
  }

  if (changed) {
    if (serialMutex != nullptr &&
        xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

      Serial.print("[STAGE] ");
      Serial.print(stageName(previousStage));
      Serial.print(" -> ");
      Serial.print(stageName(nextStage));

      if (reason != nullptr) {
        Serial.print(" (");
        Serial.print(reason);
        Serial.print(")");
      }

      Serial.println();

      xSemaphoreGive(serialMutex);
    }
  }
}

bool advanceStageIf(
  VaultStage expectedStage,
  VaultStage nextStage,
  const char* reason
) {
  bool transitioned = false;

  if (stateMutex != nullptr &&
      xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    if (currentStage == expectedStage) {
      currentStage = nextStage;

      if (nextStage != STAGE_PIN) {
        enteredPin = "";
      }

      transitioned = true;
    }

    xSemaphoreGive(stateMutex);
  }

  if (transitioned) {
    if (serialMutex != nullptr &&
        xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

      Serial.print("[STAGE] ");
      Serial.print(stageName(expectedStage));
      Serial.print(" -> ");
      Serial.print(stageName(nextStage));

      if (reason != nullptr) {
        Serial.print(" (");
        Serial.print(reason);
        Serial.print(")");
      }

      Serial.println();

      xSemaphoreGive(serialMutex);
    }
  }

  return transitioned;
}

// =========================================================
// 6. LCD DISPLAY HELPERS
// =========================================================

void printPadded16(const char* text) {
  char buffer[17];

  size_t length = text != nullptr ? strlen(text) : 0;

  if (length > 16) {
    length = 16;
  }

  for (size_t i = 0; i < length; i++) {
    buffer[i] = text[i];
  }

  for (size_t i = length; i < 16; i++) {
    buffer[i] = ' ';
  }

  buffer[16] = '\0';

  lcd.print(buffer);
}

void updateDisplay(const char* line1, const char* line2) {
  if (lcdMutex != nullptr &&
      xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(250)) == pdTRUE) {

    lcd.setCursor(0, 0);
    printPadded16(line1);

    lcd.setCursor(0, 1);
    printPadded16(line2);

    xSemaphoreGive(lcdMutex);
  }

  if (serialMutex != nullptr &&
      xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    Serial.print("[LCD] \"");
    Serial.print(line1 ? line1 : "");
    Serial.print("\" | \"");
    Serial.print(line2 ? line2 : "");
    Serial.println("\"");

    xSemaphoreGive(serialMutex);
  }
}

// =========================================================
// 7. SERVO COMMAND HELPER
// =========================================================

void sendServoCommand(uint8_t command) {
  if (servoQueue != nullptr) {
    xQueueOverwrite(servoQueue, &command);
  }
}

// =========================================================
// 8. LOCK AND UNLOCK FUNCTIONS
// =========================================================

void lockVault(const char* reason) {
  if (stateMutex != nullptr &&
      xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    currentStage = STAGE_PIN;
    enteredPin = "";

    gameStartTick = xTaskGetTickCount();

    xSemaphoreGive(stateMutex);
  }

  digitalWrite(RED_LED_PIN, HIGH);
  digitalWrite(GREEN_LED_PIN, LOW);

  sendServoCommand(SERVO_LOCK);

  logLine("VAULT", reason);

  updateDisplay("STAGE 1: PIN", "Code: ____");
}

void unlockVault(const char* reason) {
  digitalWrite(RED_LED_PIN, LOW);
  digitalWrite(GREEN_LED_PIN, HIGH);

  sendServoCommand(SERVO_UNLOCK);

  setStage(STAGE_UNLOCKED, reason);

  updateDisplay("VAULT UNLOCKED!", "Press * to Lock");
}

// =========================================================
// 9. COUNTDOWN EXPIRATION
// =========================================================

void expireGame() {
  bool expired = false;

  if (stateMutex != nullptr &&
      xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

    if (currentStage != STAGE_UNLOCKED &&
        currentStage != STAGE_EXPIRED) {

      currentStage = STAGE_EXPIRED;
      enteredPin = "";
      expired = true;
    }

    xSemaphoreGive(stateMutex);
  }

  if (expired) {
    logLine("GAME", "Time expired! Vault is locked.");

    digitalWrite(RED_LED_PIN, HIGH);
    digitalWrite(GREEN_LED_PIN, LOW);

    sendServoCommand(SERVO_LOCK);

    updateDisplay("TIME EXPIRED!", "Press * to Retry");
  }
}

// =========================================================
// 10. KEYPAD SCANNING
// =========================================================

char scanKeypadRaw() {
  for (byte r = 0; r < ROWS; r++) {
    digitalWrite(rowPins[r], LOW);
    delayMicroseconds(100);

    for (byte c = 0; c < COLS; c++) {
      if (digitalRead(colPins[c]) == LOW) {
        char detected = keys[r][c];

        digitalWrite(rowPins[r], HIGH);

        return detected;
      }
    }

    digitalWrite(rowPins[r], HIGH);
  }

  return '\0';
}

char getDebouncedKey() {
  static char lastRawKey = '\0';
  static char stableKey = '\0';
  static TickType_t rawChangeTick = 0;

  char rawKey = scanKeypadRaw();
  TickType_t now = xTaskGetTickCount();

  if (rawKey != lastRawKey) {
    lastRawKey = rawKey;
    rawChangeTick = now;
  }

  if ((now - rawChangeTick) >= pdMS_TO_TICKS(40) &&
      rawKey != stableKey) {

    stableKey = rawKey;

    if (stableKey != '\0') {
      return stableKey;
    }
  }

  return '\0';
}


// =========================================================
// 11. FREERTOS TASK: KEYPAD
// =========================================================

void TaskKeypad(void *pvParameters) {
  (void) pvParameters;

  logLine("TASK", "TaskKeypad started");

  for (;;) {
    char key = getDebouncedKey();

    if (key) {
      VaultStage stageNow = getCurrentStage();

      if (serialMutex != nullptr &&
          xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

        Serial.print("[KEYPAD] Key='");
        Serial.print(key);
        Serial.print("' in ");
        Serial.println(stageName(stageNow));

        xSemaphoreGive(serialMutex);
      }

      // =====================================================
      // EMERGENCY RELEASE WITH #
      // Works during any puzzle stage, including expiration.
      // =====================================================
      if (key == '#') {
        logLine("EMERGENCY", "Emergency release activated using #");

        unlockVault("EMERGENCY RELEASE via #");
      }

      // =====================================================
      // RESET AND RELOCK WITH *
      // =====================================================
      else if (key == '*') {
        if (stageNow == STAGE_UNLOCKED ||
            stageNow == STAGE_EXPIRED) {

          lockVault("reset via * key");
        }

        else if (stageNow == STAGE_PIN) {
          if (stateMutex != nullptr &&
              xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

            enteredPin = "";

            xSemaphoreGive(stateMutex);
          }

          logLine("KEYPAD", "PIN entry cleared");

          updateDisplay("STAGE 1: PIN", "Code: ____");
        }
      }

      // =====================================================
      // NORMAL PIN ENTRY
      // =====================================================
      else if (stageNow == STAGE_PIN && isDigit(key)) {
        String pinSnapshot = "";
        bool completedPin = false;

        if (stateMutex != nullptr &&
            xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

          if (currentStage == STAGE_PIN &&
              enteredPin.length() < 4) {

            enteredPin += key;
            pinSnapshot = enteredPin;

            completedPin = enteredPin.length() == 4;
          }

          xSemaphoreGive(stateMutex);
        }

        if (pinSnapshot.length() > 0) {
          char mask[17] = "Code: ____";

          for (unsigned int i = 0;
               i < pinSnapshot.length(); i++) {

            mask[6 + i] = '*';
          }

          updateDisplay("STAGE 1: PIN", mask);
        }

        if (completedPin) {
          vTaskDelay(pdMS_TO_TICKS(250));

          bool pinCorrect = pinSnapshot == SECRET_PIN;

          if (pinCorrect) {
            if (advanceStageIf(
                  STAGE_PIN,
                  STAGE_LASER,
                  "valid PIN entered")) {

              updateDisplay("PIN ACCEPTED!", "Stage 2: Laser");

              vTaskDelay(pdMS_TO_TICKS(1200));

              if (getCurrentStage() == STAGE_LASER) {
                updateDisplay(
                  "STAGE 2: LASER",
                  "Break the Beam!"
                );
              }
            }
          }

          else {
            logLine("KEYPAD", "Incorrect PIN entered");

            if (stateMutex != nullptr &&
                xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

              if (currentStage == STAGE_PIN) {
                enteredPin = "";
              }

              xSemaphoreGive(stateMutex);
            }

            updateDisplay("ACCESS DENIED", "Try Again...");

            vTaskDelay(pdMS_TO_TICKS(1200));

            if (getCurrentStage() == STAGE_PIN) {
              updateDisplay("STAGE 1: PIN", "Code: ____");
            }
          }
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

// =========================================================
// 12. FREERTOS TASK: LASER
// =========================================================

void TaskLaser(void *pvParameters) {
  (void) pvParameters;

  logLine("TASK", "TaskLaser started");

  bool beamSeen = false;

  uint8_t blockedSamples = 0;
  const uint8_t REQUIRED_BLOCKED_SAMPLES = 3;

  for (;;) {
    VaultStage stage = getCurrentStage();

    if (stage != STAGE_LASER) {
      beamSeen = false;
      blockedSamples = 0;
    }

    else {
      uint32_t total = 0;

      for (uint8_t i = 0; i < 5; i++) {
        total += analogRead(LASER_RX_PIN);
        vTaskDelay(pdMS_TO_TICKS(2));
      }

      int averageReading = total / 5;

      bool beamBlocked =
        averageReading > LASER_BLOCKED_THRESHOLD;

      if (!beamBlocked) {
        beamSeen = true;
        blockedSamples = 0;
      }

      else if (beamSeen) {
        if (blockedSamples < REQUIRED_BLOCKED_SAMPLES) {
          blockedSamples++;
        }

        if (blockedSamples >= REQUIRED_BLOCKED_SAMPLES &&
            advanceStageIf(
              STAGE_LASER,
              STAGE_RFID,
              "laser beam disconnected on A3")) {

          logLine("LASER", "Beam disconnected");

          updateDisplay("BEAM BROKEN!", "Stage 3: RFID");

          vTaskDelay(pdMS_TO_TICKS(1200));

          if (getCurrentStage() == STAGE_RFID) {
            updateDisplay(
              "STAGE 3: RFID",
              "Scan Key Fob..."
            );
          }
        }
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// =========================================================
// 13. MANUAL RFID SPI FUNCTIONS
// =========================================================

// MFRC522 register addresses
const byte CommandReg = 0x01;
const byte ComIrqReg = 0x04;
const byte ErrorReg = 0x06;
const byte FIFODataReg = 0x09;
const byte FIFOLevelReg = 0x0A;
const byte ControlReg = 0x0C;
const byte BitFramingReg = 0x0D;
const byte ModeReg = 0x11;
const byte TxControlReg = 0x14;
const byte TxASKReg = 0x15;
const byte TModeReg = 0x2A;
const byte TPrescalerReg = 0x2B;
const byte TReloadRegH = 0x2C;
const byte TReloadRegL = 0x2D;

// Read a register
byte rfidReadRegister(byte address) {
  SPI.beginTransaction(
    SPISettings(100000, MSBFIRST, SPI_MODE0)
  );

  digitalWrite(RFID_SS_PIN, LOW);

  SPI.transfer(
    0x80 | ((address << 1) & 0x7E)
  );

  byte value = SPI.transfer(0x00);

  digitalWrite(RFID_SS_PIN, HIGH);

  SPI.endTransaction();

  return value;
}

// Write a register
void rfidWriteRegister(byte address, byte value) {
  SPI.beginTransaction(
    SPISettings(100000, MSBFIRST, SPI_MODE0)
  );

  digitalWrite(RFID_SS_PIN, LOW);

  SPI.transfer((address << 1) & 0x7E);
  SPI.transfer(value);

  digitalWrite(RFID_SS_PIN, HIGH);

  SPI.endTransaction();
}

// Initialize RFID without PCD_Init()
void initializeRFID() {
  pinMode(RFID_SS_PIN, OUTPUT);
  digitalWrite(RFID_SS_PIN, HIGH);

  pinMode(RFID_RST_PIN, OUTPUT);
  digitalWrite(RFID_RST_PIN, HIGH);

  SPI.setMOSI(D11);
  SPI.setMISO(D12);
  SPI.setSCLK(D13);

  SPI.begin();

  // Hardware reset
  digitalWrite(RFID_RST_PIN, LOW);
  delay(10);

  digitalWrite(RFID_RST_PIN, HIGH);
  delay(50);

  // Soft reset
  rfidWriteRegister(CommandReg, 0x0F);
  delay(50);

  // Timer configuration
  rfidWriteRegister(TModeReg, 0x8D);
  rfidWriteRegister(TPrescalerReg, 0x3E);
  rfidWriteRegister(TReloadRegH, 0x00);
  rfidWriteRegister(TReloadRegL, 0x1E);

  // Transmitter configuration
  rfidWriteRegister(TxASKReg, 0x40);
  rfidWriteRegister(ModeReg, 0x3D);

  // Enable antenna
  byte antenna = rfidReadRegister(TxControlReg);

  if ((antenna & 0x03) != 0x03) {
    rfidWriteRegister(
      TxControlReg,
      antenna | 0x03
    );
  }

  delay(50);

  logLine("RFID", "Manual SPI initialization complete");
}

// Send a command and receive a response
bool rfidTransceive(
  const byte* sendData,
  byte sendLength,
  byte validBits,
  byte* receiveData,
  byte* receiveLength,
  byte* lastBits
) {
  rfidWriteRegister(CommandReg, 0x00);

  rfidWriteRegister(ComIrqReg, 0x7F);
  rfidWriteRegister(FIFOLevelReg, 0x80);

  for (byte i = 0; i < sendLength; i++) {
    rfidWriteRegister(FIFODataReg, sendData[i]);
  }

  rfidWriteRegister(BitFramingReg, validBits);

  // Transceive command
  rfidWriteRegister(CommandReg, 0x0C);

  // Start transmission
  rfidWriteRegister(
    BitFramingReg,
    0x80 | validBits
  );

  unsigned long startTime = millis();
  byte irq = 0;

  while (millis() - startTime < 30) {
    irq = rfidReadRegister(ComIrqReg);

    if (irq & 0x30) {
      break;
    }
  }

  // Stop transmission
  rfidWriteRegister(BitFramingReg, validBits);

  if ((irq & 0x30) == 0) {
    return false;
  }

  byte error = rfidReadRegister(ErrorReg);

  if (error & 0x1B) {
    return false;
  }

  byte fifoCount = rfidReadRegister(FIFOLevelReg);

  if (fifoCount > 64) {
    return false;
  }

  *receiveLength = fifoCount;

  for (byte i = 0; i < fifoCount; i++) {
    receiveData[i] = rfidReadRegister(FIFODataReg);
  }

  *lastBits = rfidReadRegister(ControlReg) & 0x07;

  return true;
}

// Request a nearby tag and read its 4-byte UID
bool readRFIDUID(byte* uid) {
  byte requestCommand = 0x26;

  byte response[10] = {0};
  byte responseLength = 0;
  byte lastBits = 0;

  // REQA request
  if (!rfidTransceive(
        &requestCommand,
        1,
        7,
        response,
        &responseLength,
        &lastBits
      )) {
    return false;
  }

  if (responseLength != 2) {
    return false;
  }

  // Anti-collision command
  byte antiCollisionCommand[2] = {
    0x93,
    0x20
  };

  responseLength = 0;
  lastBits = 0;

  if (!rfidTransceive(
        antiCollisionCommand,
        2,
        0,
        response,
        &responseLength,
        &lastBits
      )) {
    return false;
  }

  // Four UID bytes plus BCC checksum
  if (responseLength != 5) {
    return false;
  }

  byte checksum =
    response[0] ^
    response[1] ^
    response[2] ^
    response[3];

  if (checksum != response[4]) {
    return false;
  }

  for (byte i = 0; i < 4; i++) {
    uid[i] = response[i];
  }

  return true;
}

// Compare scanned UID with expected UID
bool uidMatches(
  const byte* scanned,
  const byte* expected
) {
  for (byte i = 0; i < 4; i++) {
    if (scanned[i] != expected[i]) {
      return false;
    }
  }

  return true;
}

// =========================================================
// 14. FREERTOS TASK: RFID
// =========================================================

void TaskRFID(void *pvParameters) {
  (void) pvParameters;

  logLine("TASK", "TaskRFID started");

  byte scannedUID[4];

  for (;;) {
    if (getCurrentStage() == STAGE_RFID) {

      if (readRFIDUID(scannedUID)) {

        // Print UID to Serial Monitor
        if (serialMutex != nullptr &&
            xSemaphoreTake(serialMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

          Serial.print("[RFID] Scanned UID: ");

          for (byte i = 0; i < 4; i++) {
            if (scannedUID[i] < 0x10) {
              Serial.print("0");
            }

            Serial.print(scannedUID[i], HEX);

            if (i < 3) {
              Serial.print(" ");
            }
          }

          Serial.println();

          xSemaphoreGive(serialMutex);
        }

        if (getCurrentStage() == STAGE_RFID) {

          // Correct key fob
          if (uidMatches(scannedUID, AUTHORIZED_UID)) {
            logLine("RFID", "Authorized key fob accepted");

            updateDisplay(
              "CORRECT KEY!",
              "ACCESS GRANTED"
            );

            vTaskDelay(pdMS_TO_TICKS(1000));

            if (getCurrentStage() == STAGE_RFID) {
              unlockVault("authorized key fob");
            }
          }

          // Fake card
          else if (uidMatches(scannedUID, DECOY_UID)) {
            logLine("RFID", "Decoy card detected - wrong key");

            updateDisplay(
              "WRONG KEY!",
              "ACCESS DENIED"
            );

            vTaskDelay(pdMS_TO_TICKS(1500));

            if (getCurrentStage() == STAGE_RFID) {
              updateDisplay(
                "STAGE 3: RFID",
                "Scan Key Fob..."
              );
            }
          }

          // Any other tag
          else {
            logLine("RFID", "Unknown tag rejected");

            updateDisplay(
              "INVALID TAG!",
              "ACCESS DENIED"
            );

            vTaskDelay(pdMS_TO_TICKS(1500));

            if (getCurrentStage() == STAGE_RFID) {
              updateDisplay(
                "STAGE 3: RFID",
                "Scan Key..."
              );
            }
          }
        }

        // Wait before trying another scan.
        vTaskDelay(pdMS_TO_TICKS(1000));

        // Reinitialize the reader after a successful UID read
        // to prepare it for another scan.
        initializeRFID();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =========================================================
// 15. FREERTOS TASK: SERVO
// =========================================================

void TaskServo(void *pvParameters) {
  (void) pvParameters;

  logLine("TASK", "TaskServo started");

  uint8_t command;

  for (;;) {
    if (xQueueReceive(
          servoQueue,
          &command,
          portMAX_DELAY
        ) == pdTRUE) {

      if (command == SERVO_LOCK) {
        vaultServo.write(SERVO_LOCKED_POS);

        logLine("SERVO", "Vault locked");
      }

      else if (command == SERVO_UNLOCK) {
        vaultServo.write(SERVO_UNLOCKED_POS);

        logLine("SERVO", "Vault unlocked");
      }
    }
  }
}

// =========================================================
// 16. FREERTOS TASK: GAME COUNTDOWN
// =========================================================

void TaskGame(void *pvParameters) {
  (void) pvParameters;

  logLine("TASK", "TaskGame started");

  const TickType_t gameDuration =
    pdMS_TO_TICKS(GAME_TIME_SECONDS * 1000UL);

  for (;;) {
    TickType_t startTick;
    VaultStage stage;

    if (stateMutex != nullptr &&
        xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {

      stage = currentStage;
      startTick = gameStartTick;

      xSemaphoreGive(stateMutex);
    }

    else {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (stage == STAGE_UNLOCKED ||
        stage == STAGE_EXPIRED) {

      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    TickType_t elapsedTicks =
      xTaskGetTickCount() - startTick;

    if (elapsedTicks >= gameDuration) {
      expireGame();
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =========================================================
// 17. SETUP
// =========================================================

void setup() {
  Serial.begin(115200);
  delay(200);

  Serial.println("Initializing Vault Controller");

  // Create FreeRTOS mutexes
  serialMutex = xSemaphoreCreateMutex();
  stateMutex = xSemaphoreCreateMutex();
  lcdMutex = xSemaphoreCreateMutex();

  // Create servo queue
  servoQueue = xQueueCreate(1, sizeof(uint8_t));

  if (serialMutex == nullptr ||
      stateMutex == nullptr ||
      lcdMutex == nullptr ||
      servoQueue == nullptr) {

    Serial.println("ERROR: FreeRTOS object creation failed!");

    while (1) {
      delay(1000);
    }
  }

  // Configure LEDs
  pinMode(RED_LED_PIN, OUTPUT);
  pinMode(GREEN_LED_PIN, OUTPUT);

  // Configure laser receiver
  pinMode(LASER_RX_PIN, INPUT);

  // Configure keypad rows
  for (byte r = 0; r < ROWS; r++) {
    pinMode(rowPins[r], OUTPUT);
    digitalWrite(rowPins[r], HIGH);
  }

  // Configure keypad columns
  for (byte c = 0; c < COLS; c++) {
    pinMode(colPins[c], INPUT_PULLUP);
  }

  // Initialize LCD
  Serial.println("Initializing LCD");

  lcd.begin(16, 2);
  lcd.clear();

  lcd.setCursor(0, 0);
  printPadded16("STAGE 1: PIN");

  lcd.setCursor(0, 1);
  printPadded16("Code: ____");

  // Initialize RFID
  Serial.println("Initializing RFID");

  initializeRFID();

  Serial.print("RFID Version Register: 0x");
  Serial.println(
    rfidReadRegister(0x37),
    HEX
  );

  // Attach servo
  Serial.println("Attaching servo");

  vaultServo.attach(SERVO_PIN);

  // Initialize game
  currentStage = STAGE_PIN;
  enteredPin = "";

  gameStartTick = xTaskGetTickCount();

  digitalWrite(RED_LED_PIN, HIGH);
  digitalWrite(GREEN_LED_PIN, LOW);

  // Queue initial lock command
  sendServoCommand(SERVO_LOCK);

  // Create FreeRTOS tasks
  Serial.println("Creating FreeRTOS tasks");

  xTaskCreate(
    TaskKeypad,
    "Keypad",
    512,
    NULL,
    2,
    NULL
  );

  xTaskCreate(
    TaskLaser,
    "Laser",
    512,
    NULL,
    2,
    NULL
  );

  xTaskCreate(
    TaskRFID,
    "RFID",
    768,
    NULL,
    2,
    NULL
  );

  xTaskCreate(
    TaskServo,
    "Servo",
    512,
    NULL,
    2,
    NULL
  );

  xTaskCreate(
    TaskGame,
    "Game",
    512,
    NULL,
    2,
    NULL
  );

  Serial.println("Starting FreeRTOS scheduler");

  vTaskStartScheduler();

  Serial.println("ERROR: Scheduler failed!");

  while (1) {
    delay(1000);
  }
}

// =========================================================
// 18. MAIN LOOP
// =========================================================

void loop() {
  // FreeRTOS handles the application tasks.
}
