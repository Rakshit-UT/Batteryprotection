#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESP32Servo.h>
#include <Adafruit_INA219.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>
#include <math.h>

constexpr int SDA_PIN = 21;
constexpr int SCL_PIN = 22;
constexpr int DHT_PIN = 4;
constexpr int RELAY_1_PIN = 26;
constexpr int RELAY_2_PIN = 27;
constexpr int SERVO_PIN = 14;

constexpr uint8_t INA_ADDRESS = 0x40;
constexpr uint8_t OLED_ADDRESS = 0x3C;
constexpr bool RELAY_ACTIVE_LOW = true;

// Project cutoff limits for a 3S Li-ion pack with 4.2 V cells.
// Adjust to match your pack and BMS protection limits.
constexpr float LOW_TRIP = 10.0f;
constexpr float HIGH_TRIP = 12.6f;
constexpr float LOW_RECOVER = 10.5f;
constexpr float HIGH_RECOVER = 12.4f;
constexpr int RECOVERY_SAMPLES = 3;
constexpr unsigned long SAMPLE_MS = 2000;

constexpr int SERVO_MIN = 30;
constexpr int SERVO_MAX = 150;
constexpr int SERVO_PARK = 90;
constexpr unsigned long SERVO_STEP_MS = 40;
bool loadRequested = true;
bool servoRequested = true;
bool outputsAllowed = false;
bool servoSweeping = false;

Adafruit_INA219 ina219(INA_ADDRESS);
Adafruit_SSD1306 display(128, 64, &Wire, -1);
DHT dht(DHT_PIN, DHT11);
Servo sweepServo;
WebServer server(80);

bool inaOK = false;
bool oledOK = false;
bool servoOK = false;
bool wifiOK = false;
bool loadEnabled = false;

float voltage = NAN;
float current = NAN;
float temperature = NAN;
float humidity = NAN;
float soc = NAN;

int recoveryCount = 0;
int servoAngle = SERVO_PARK;
int servoStep = 1;
unsigned long lastSample = 0;
unsigned long lastServoMove = 0;
const char* statusText = "STARTING";

void setRelay(int pin, bool on) {
  digitalWrite(pin, (on != RELAY_ACTIVE_LOW) ? HIGH : LOW);
}

bool deviceFound(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

float estimateSOC(float measuredV) {
  // Approximate open-circuit/resting SOC curve for a 3S Li-ion pack (9.0V - 12.6V).
  const float volts[] = {9.0f, 9.9f, 10.5f, 11.1f, 11.7f, 12.6f};
  const float percent[] = {0, 15, 35, 60, 85, 100};

  if (measuredV <= volts[0]) return 0.0f;
  if (measuredV >= volts[5]) return 100.0f;

  for (int i = 0; i < 5; i++) {
    if (measuredV <= volts[i + 1]) {
      float fraction = (measuredV - volts[i]) / (volts[i + 1] - volts[i]);
      return percent[i] + fraction * (percent[i + 1] - percent[i]);
    }
  }
  return NAN;
}

void readBattery() {
  voltage = current = soc = NAN;

  if (!deviceFound(INA_ADDRESS)) {
    inaOK = false;
    return;
  }

  if (!inaOK) inaOK = ina219.begin();
  if (!inaOK) return;

  float measuredV = ina219.getBusVoltage_V()
                  + ina219.getShuntVoltage_mV() / 1000.0f;

  if (!isfinite(measuredV) || measuredV < 0 || measuredV > 26.0f) {
    inaOK = false;
    return;
  }

  voltage = measuredV;
  current = ina219.getCurrent_mA();
  soc = estimateSOC(voltage);
}

void updateRelays() {
  if (!inaOK || !isfinite(voltage) || voltage <= LOW_TRIP || voltage >= HIGH_TRIP) {
    outputsAllowed = false;
    recoveryCount = 0;

    if (!inaOK || !isfinite(voltage)) {
      statusText = "SENSOR FAULT";
    } else if (voltage <= LOW_TRIP) {
      statusText = "UNDER VOLTAGE";
    } else {
      statusText = "OVER VOLTAGE";
    }
  } else {
    if (!outputsAllowed) {
      if (voltage >= LOW_RECOVER && voltage <= HIGH_RECOVER) {
        recoveryCount++;
        if (recoveryCount >= RECOVERY_SAMPLES) outputsAllowed = true;
      } else {
        recoveryCount = 0;
      }
    }
    statusText = !outputsAllowed ? "WAIT / LOAD OFF"
                                : loadRequested ? "NORMAL" : "LOAD OFF";
  }

  loadEnabled = outputsAllowed && loadRequested;
  servoSweeping = loadEnabled && servoRequested && servoOK;
  setRelay(RELAY_1_PIN, loadEnabled);
  setRelay(RELAY_2_PIN, loadEnabled);
}

void updateServo(unsigned long now) {
  if (!servoOK) return;

  if (!servoSweeping) {
    if (servoAngle != SERVO_PARK) {
      servoAngle = SERVO_PARK;
      sweepServo.write(servoAngle);
    }
    servoStep = 1;
    return;
  }

  if (now - lastServoMove < SERVO_STEP_MS) return;
  lastServoMove = now;

  servoAngle += servoStep;
  if (servoAngle >= SERVO_MAX) {
    servoAngle = SERVO_MAX;
    servoStep = -1;
  } else if (servoAngle <= SERVO_MIN) {
    servoAngle = SERVO_MIN;
    servoStep = 1;
  }

  sweepServo.write(servoAngle);
}

void printValue(Print& output, const char* label, float value,
                int decimals, const char* unit) {
  output.print(label);
  if (isfinite(value)) {
    output.print(value, decimals);
    output.println(unit);
  } else {
    output.println("N/A");
  }
}

void printReadings(Print& output) {
  output.println(statusText);
  printValue(output, "Voltage: ", voltage, 2, " V");
  printValue(output, "Current: ", current, 1, " mA");
  printValue(output, "SOC est: ", soc, 0, "%");
  printValue(output, "Temp: ", temperature, 1, " C");
  printValue(output, "Humidity: ", humidity, 0, "%");
  output.print("Servo: ");
  output.println(!servoOK ? "PWM ERROR" : servoSweeping ? "SWEEP" : "PARK");
}

void sampleSensors() {
  readBattery();
  updateRelays();

  temperature = dht.readTemperature();
  humidity = dht.readHumidity();

  Serial.println();
  printReadings(Serial);

  if (oledOK) {
    display.clearDisplay();
    display.setCursor(0, 0);
    printReadings(display);
    display.display();
  }
}

String jsonNumber(float value, int decimals) {
  return isfinite(value) ? String(value, decimals) : String("null");
}

void sendStatus() {
  String body;
  body.reserve(220);

  body = "{\"voltage\":";
  body += jsonNumber(voltage, 3);
  body += ",\"current\":";
  body += jsonNumber(current, 1);
  body += ",\"soc\":";
  body += jsonNumber(soc, 1);
  body += ",\"temperature\":";
  body += jsonNumber(temperature, 1);
  body += ",\"humidity\":";
  body += jsonNumber(humidity, 1);
  body += ",\"ina_ok\":";
  body += inaOK ? "true" : "false";
  body += ",\"relay1_on\":";
  body += loadEnabled ? "true" : "false";
  body += ",\"relay2_on\":";
  body += loadEnabled ? "true" : "false";
  body += ",\"status\":\"";
  body += statusText;
  body += "\",\"controls\":true";
  body += ",\"load_requested\":";
  body += loadRequested ? "true" : "false";
  body += ",\"servo_requested\":";
  body += servoRequested ? "true" : "false";
  body += ",\"servo_sweeping\":";
  body += servoSweeping ? "true" : "false";
  body += "}";

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", body);
}

void handleControl() {
  if (server.header("X-VoltGuard") != "1") {
    server.send(403, "text/plain", "Missing control header");
    return;
  }
  const String target = server.arg("target");
  const String value = server.arg("on");
  if ((target != "load" && target != "servo") ||
      (value != "0" && value != "1")) {
    server.send(400, "text/plain", "Invalid control");
    return;
  }
  const bool on = value == "1";
  if (target == "load") loadRequested = on;
  else servoRequested = on;
  // Apply against the latest sample without counting a command as a recovery sample.
  loadEnabled = outputsAllowed && loadRequested;
  servoSweeping = loadEnabled && servoRequested && servoOK;
  if (outputsAllowed) statusText = loadEnabled ? "NORMAL" : "LOAD OFF";
  setRelay(RELAY_1_PIN, loadEnabled);
  setRelay(RELAY_2_PIN, loadEnabled);
  sendStatus();
}

void setup() {
  setRelay(RELAY_1_PIN, false);
  setRelay(RELAY_2_PIN, false);
  pinMode(RELAY_1_PIN, OUTPUT);
  pinMode(RELAY_2_PIN, OUTPUT);
  setRelay(RELAY_1_PIN, false);
  setRelay(RELAY_2_PIN, false);

  Serial.begin(115200);
  Wire.begin(SDA_PIN, SCL_PIN);
  Wire.setClock(100000);
  dht.begin();

  if (deviceFound(OLED_ADDRESS)) {
    oledOK = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS, false, false);
    if (oledOK) {
      display.setTextSize(1);
      display.setTextColor(SSD1306_WHITE);
      display.setTextWrap(false);
    }
  }

  sweepServo.setPeriodHertz(50);
  sweepServo.attach(SERVO_PIN, 1000, 2000);
  servoOK = sweepServo.attached();
  if (servoOK) {
    sweepServo.write(SERVO_PARK);
  } else {
    Serial.println("Servo setup failed");
  }

  WiFi.mode(WIFI_AP);
  wifiOK = WiFi.softAP("VoltGuard", "voltguard123");
  if (wifiOK) {
    const char* headers[] = {"X-VoltGuard"};
    server.collectHeaders(headers, 1);
    server.on("/api/status", HTTP_GET, sendStatus);
    server.on("/api/control", HTTP_POST, handleControl);
    server.begin();
    Serial.print("VoltGuard app IP: ");
    Serial.println(WiFi.softAPIP());
  } else {
    Serial.println("VoltGuard Wi-Fi hotspot failed to start");
  }

  sampleSensors();
  lastSample = millis();
}

void loop() {
  unsigned long now = millis();

  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    sampleSensors();
  }

  updateServo(now);
  if (wifiOK) server.handleClient();
  delay(1);
}
