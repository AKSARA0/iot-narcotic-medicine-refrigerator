#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <SPI.h>
#include <MFRC522.h>

// ---------------- Pin & Hardware Config ----------------
#define DHTPIN 2
#define DHTTYPE DHT11
#define GREEN_LED 7
#define RED_LED 8
#define SS_PIN 9
#define BUZZER_PIN 10
#define RST_PIN 6

// Change to 0x3F if your I2C LCD uses PCF8574A
const uint8_t LCD_ADDR = 0x27;

// ---------------- Cold-Chain Thresholds ----------------
// Typical pharmaceutical fridge: 2.0C to 8.0C
// For DHT11 room-temp testing, you can change to 18.0C - 27.0C
const float MIN_TEMP = 2.0;
const float MAX_TEMP = 8.0;
const float TEMP_HYSTERESIS = 0.5;
const unsigned long EXCURSION_GRACE_MS = 10000; // 10s grace before CRITICAL

// ---------------- Timing ----------------
const unsigned long DHT_INTERVAL = 2000;
const unsigned long LOG_INTERVAL = 2000;

// ---------------- Objects ----------------
DHT dht(DHTPIN, DHTTYPE);
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
MFRC522 rfid(SS_PIN, RST_PIN);

// ---------------- RBAC (Role-Based Access Control) ----------------
struct AuthorizedUser {
  const char* uid;
  const char* role; // PHARMACIST, AUDITOR, ADMIN
};

// Replace these example UIDs with your real RFID cards
const AuthorizedUser USERS[] = {
  {"A1 B2 C3 D4", "PHARMACIST"},
  {"11 22 33 44", "AUDITOR"},
  {"DE AD BE EF", "ADMIN"}
};
const size_t USER_COUNT = sizeof(USERS) / sizeof(USERS[0]);

// ---------------- System State ----------------
bool simMode = true;           // Default ON for laptop/simulation testing
bool dualAuthEnabled = false;  // Require 2 distinct authorized taps
bool doorOpen = false;
bool mainsPower = true;

float simTemp = 5.0;
float simHumidity = 55.0;

float lastTemp = 5.0;
float lastHumidity = 55.0;
float lastHeatIndex = 5.0;
bool hasValidReading = false;

String lastUID = "NONE";
String lastRole = "NONE";
String firstDualUID = "";
unsigned long firstDualTime = 0;

unsigned long excursionStartMs = 0;
bool excursionActive = false;
String alarmState = "NORMAL"; // NORMAL, WARNING, CRITICAL
unsigned long eventSeq = 0;

unsigned long lastDhtRead = 0;
unsigned long lastLogMs = 0;

// ---------------- Helper Functions ----------------
const char* getUserRole(const String& uid) {
  for (size_t i = 0; i < USER_COUNT; i++) {
    if (uid == USERS[i].uid) return USERS[i].role;
  }
  return "UNKNOWN";
}

void playTonePattern(bool ok) {
  if (ok) {
    tone(BUZZER_PIN, 1800, 90);
    delay(110);
    tone(BUZZER_PIN, 2400, 110);
    delay(130);
  } else {
    tone(BUZZER_PIN, 650, 260);
    delay(280);
  }
  noTone(BUZZER_PIN);
}

void emitAuditCSV(const String& eventType, const String& details) {
  eventSeq++;
  // Format: SEQ,TIMESTAMP_MS,EVENT,TEMP_C,HUM_PCT,HI_C,ALARM,DOOR,POWER,UID,ROLE,DETAILS
  Serial.print(eventSeq);
  Serial.print(',');
  Serial.print(millis());
  Serial.print(',');
  Serial.print(eventType);
  Serial.print(',');
  Serial.print(lastTemp, 1);
  Serial.print(',');
  Serial.print(lastHumidity, 0);
  Serial.print(',');
  Serial.print(lastHeatIndex, 1);
  Serial.print(',');
  Serial.print(alarmState);
  Serial.print(',');
  Serial.print(doorOpen ? "OPEN" : "CLOSED");
  Serial.print(',');
  Serial.print(mainsPower ? "MAINS" : "BATTERY");
  Serial.print(',');
  Serial.print(lastUID);
  Serial.print(',');
  Serial.print(lastRole);
  Serial.print(',');
  Serial.println(details);
}

void printHelp() {
  Serial.println(F("=== Narcotic Fridge IoT Commands ==="));
  Serial.println(F("CSV_HEADER       : Print CSV column names"));
  Serial.println(F("STATUS           : Emit current status row"));
  Serial.println(F("SIM ON | SIM OFF : Toggle simulation mode"));
  Serial.println(F("SIM_TEMP <val>   : Set simulated temperature (e.g. SIM_TEMP 11.5)"));
  Serial.println(F("SIM_HUM <val>    : Set simulated humidity (e.g. SIM_HUM 60)"));
  Serial.println(F("DOOR OPEN|CLOSE  : Simulate door state"));
  Serial.println(F("POWER MAINS|BAT  : Simulate power source"));
  Serial.println(F("DUAL ON | OFF    : Toggle dual-custody mode"));
  Serial.println(F("TAP <UID>        : Simulate RFID tap (e.g. TAP A1 B2 C3 D4)"));
  Serial.println(F("HELP             : Show commands"));
  Serial.println(F("===================================="));
}

void processAccessAttempt(const String& uid) {
  lastUID = uid;
  String role = getUserRole(uid);
  lastRole = role;

  if (role == "UNKNOWN") {
    playTonePattern(false);
    lcd.clear();
    lcd.setCursor(0, 0); lcd.print(F("ACCESS DENIED"));
    lcd.setCursor(0, 1); lcd.print(uid);
    emitAuditCSV("ACCESS_DENIED", "Unauthorized card");
    delay(800);
    return;
  }

  if (dualAuthEnabled) {
    if (firstDualUID == "" || (millis() - firstDualTime > 10000)) {
      firstDualUID = uid;
      firstDualTime = millis();
      lcd.clear();
      lcd.setCursor(0, 0); lcd.print(F("1st Auth OK"));
      lcd.setCursor(0, 1); lcd.print(F("Need 2nd Card"));
      emitAuditCSV("DUAL_AUTH_STEP1", "Waiting for second custodian");
      playTonePattern(true);
      return;
    }
    if (uid == firstDualUID) {
      playTonePattern(false);
      emitAuditCSV("ACCESS_DENIED", "Same card used twice in dual mode");
      return;
    }
    firstDualUID = "";
    emitAuditCSV("ACCESS_GRANTED_DUAL", "Two-person custody verified");
  } else {
    emitAuditCSV("ACCESS_GRANTED", "Single-card access verified");
  }

  // Acknowledge alarm if active and user is PHARMACIST or ADMIN
  if ((alarmState == "WARNING" || alarmState == "CRITICAL") &&
      (role == "PHARMACIST" || role == "ADMIN")) {
    emitAuditCSV("ALARM_ACK", "Alarm acknowledged by authorized staff");
    excursionActive = false;
    excursionStartMs = 0;
    alarmState = "NORMAL";
  }

  playTonePattern(true);
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(F("OK: ")); lcd.print(role);
  lcd.setCursor(0, 1); lcd.print(uid);
  delay(800);
}

String readUIDString() {
  String uidStr = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uidStr += "0";
    uidStr += String(rfid.uid.uidByte[i], HEX);
    if (i < rfid.uid.size - 1) uidStr += " ";
  }
  uidStr.toUpperCase();
  return uidStr;
}

void checkRFIDHardware() {
  if (!rfid.PICC_IsNewCardPresent() || !rfid.PICC_ReadCardSerial()) return;
  String uid = readUIDString();
  processAccessAttempt(uid);
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

void updateAlarmState(float temp) {
  bool outOfRange = (temp < (MIN_TEMP - TEMP_HYSTERESIS)) || (temp > (MAX_TEMP + TEMP_HYSTERESIS));

  if (outOfRange) {
    if (!excursionActive) {
      excursionActive = true;
      excursionStartMs = millis();
      alarmState = "WARNING";
      emitAuditCSV("TEMP_EXCURSION_START", "Temperature outside safe range");
    } else if (alarmState == "WARNING" && (millis() - excursionStartMs >= EXCURSION_GRACE_MS)) {
      alarmState = "CRITICAL";
      emitAuditCSV("ALARM_ESCALATED", "Grace period exceeded");
    }
  } else if (temp >= MIN_TEMP && temp <= MAX_TEMP) {
    if (excursionActive) {
      emitAuditCSV("TEMP_EXCURSION_END", "Temperature returned to safe range");
    }
    excursionActive = false;
    excursionStartMs = 0;
    alarmState = "NORMAL";
  }

  if (alarmState == "CRITICAL") {
    digitalWrite(RED_LED, HIGH);
    digitalWrite(GREEN_LED, LOW);
    tone(BUZZER_PIN, 1200);
  } else if (alarmState == "WARNING") {
    digitalWrite(RED_LED, HIGH);
    digitalWrite(GREEN_LED, LOW);
    tone(BUZZER_PIN, 850, 150);
  } else {
    digitalWrite(RED_LED, LOW);
    digitalWrite(GREEN_LED, HIGH);
    noTone(BUZZER_PIN);
  }
}

void handleSerialCommand() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  String upper = cmd;
  upper.toUpperCase();
  if (upper.length() == 0) return;

  if (upper == "HELP") {
    printHelp();
  } else if (upper == "CSV_HEADER") {
    Serial.println(F("SEQ,TIMESTAMP_MS,EVENT,TEMP_C,HUM_PCT,HI_C,ALARM,DOOR,POWER,UID,ROLE,DETAILS"));
  } else if (upper == "STATUS") {
    emitAuditCSV("STATUS", "Manual status query");
  } else if (upper == "SIM ON") {
    simMode = true;
    emitAuditCSV("CONFIG", "Simulation mode enabled");
  } else if (upper == "SIM OFF") {
    simMode = false;
    emitAuditCSV("CONFIG", "Hardware DHT11 mode enabled");
  } else if (upper.startsWith("SIM_TEMP ")) {
    simTemp = upper.substring(9).toFloat();
    lastTemp = simTemp;
    emitAuditCSV("SIM_INPUT", "Simulated temperature updated");
  } else if (upper.startsWith("SIM_HUM ")) {
    simHumidity = upper.substring(8).toFloat();
    lastHumidity = simHumidity;
    emitAuditCSV("SIM_INPUT", "Simulated humidity updated");
  } else if (upper == "DOOR OPEN") {
    doorOpen = true;
    emitAuditCSV("DOOR_EVENT", "Door opened");
  } else if (upper == "DOOR CLOSE") {
    doorOpen = false;
    emitAuditCSV("DOOR_EVENT", "Door closed");
  } else if (upper == "POWER MAINS") {
    mainsPower = true;
    emitAuditCSV("POWER_EVENT", "Switched to mains power");
  } else if (upper == "POWER BAT") {
    mainsPower = false;
    emitAuditCSV("POWER_EVENT", "Switched to backup battery");
  } else if (upper == "DUAL ON") {
    dualAuthEnabled = true;
    emitAuditCSV("CONFIG", "Dual-custody enabled");
  } else if (upper == "DUAL OFF") {
    dualAuthEnabled = false;
    firstDualUID = "";
    emitAuditCSV("CONFIG", "Dual-custody disabled");
  } else if (upper.startsWith("TAP ")) {
    String uid = upper.substring(4);
    uid.trim();
    processAccessAttempt(uid);
  } else {
    Serial.print(F("[UNKNOWN] "));
    Serial.println(cmd);
  }
}

void setup() {
  Serial.begin(9600);
  dht.begin();
  SPI.begin();
  rfid.PCD_Init();

  pinMode(RED_LED, OUTPUT);
  pinMode(GREEN_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);

  Wire.begin();
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print(F("Narcotic Fridge"));
  lcd.setCursor(0, 1); lcd.print(simMode ? F("SIM Mode Ready") : F("HW Mode Ready"));
  delay(1200);
  lcd.clear();

  Serial.println(F("SEQ,TIMESTAMP_MS,EVENT,TEMP_C,HUM_PCT,HI_C,ALARM,DOOR,POWER,UID,ROLE,DETAILS"));
  emitAuditCSV("SYSTEM_BOOT", "Firmware initialized");
  printHelp();
}

void loop() {
  handleSerialCommand();
  if (!simMode) checkRFIDHardware();

  unsigned long now = millis();
  if (now - lastDhtRead >= DHT_INTERVAL || !hasValidReading) {
    lastDhtRead = now;
    if (simMode) {
      lastTemp = simTemp;
      lastHumidity = simHumidity;
      lastHeatIndex = dht.computeHeatIndex(lastTemp, lastHumidity, false);
      hasValidReading = true;
    } else {
      float h = dht.readHumidity();
      float t = dht.readTemperature();
      if (isnan(h) || isnan(t)) {
        hasValidReading = false;
        emitAuditCSV("SENSOR_FAULT", "DHT11 read failed");
        lcd.setCursor(0, 0); lcd.print(F("SENSOR ERROR    "));
        lcd.setCursor(0, 1); lcd.print(F("CHECK DHT11     "));
        return;
      }
      lastHumidity = h;
      lastTemp = t;
      lastHeatIndex = dht.computeHeatIndex(t, h, false);
      hasValidReading = true;
    }

    updateAlarmState(lastTemp);

    lcd.setCursor(0, 0);
    lcd.print(F("T:")); lcd.print(lastTemp, 1); lcd.print((char)223);
    lcd.print(F("C ")); lcd.print(alarmState); lcd.print(F("   "));
    lcd.setCursor(0, 1);
    lcd.print(F("H:")); lcd.print(lastHumidity, 0); lcd.print(F("% "));
    lcd.print(doorOpen ? F("OPEN  ") : F("CLOSED"));
  }

  if (now - lastLogMs >= LOG_INTERVAL) {
    lastLogMs = now;
    emitAuditCSV("TELEMETRY", "Periodic reading");
  }
}