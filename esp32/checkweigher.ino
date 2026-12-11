#include <WiFi.h>
#include <PubSubClient.h>
#include <SPI.h>
#include <MFRC522.h>
#include <ESP32Servo.h>
#include <HX711.h>
#include <ArduinoJson.h>
#include <time.h>
#include <math.h>

// Konfigurasi jaringan WiFi, broker MQTT, dan sinkronisasi waktu NTP.
const char* WIFI_SSID = "YTAA";
const char* WIFI_PASS = "123456789";
const int   WIFI_CHANNEL = 6;

const char* MQTT_HOST = "broker.hivemq.com";
const int   MQTT_PORT = 1883;

const char* NTP_SERVER = "pool.ntp.org";
const long  GMT_OFFSET = 25200;
bool ntpSynced = false;

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

// Pemetaan pin GPIO ESP32 untuk driver motor, encoder, sensor IR, servo, RFID, dan HX711.
const int ENA = 25;
const int IN1 = 26;
const int IN2 = 33;

const int ENC_A = 4;
const int ENC_B = 32;

const int PIN_IR_SENSOR = 27;
const int IR_ACTIVE_STATE = LOW;

const int PIN_SERVO = 13;

const int PIN_RFID_SS   = 5;
const int PIN_RFID_SCK  = 18;
const int PIN_RFID_MISO = 19;
const int PIN_RFID_MOSI = 23;
const int PIN_RFID_RST  = 22;

const int PIN_HX711_DT  = 16;
const int PIN_HX711_SCK = 17;

// Parameter kalibrasi loadcell, ambang batas toleransi berat, dan durasi sortir.
float CALIBRATION_FACTOR = 428.90;
long  zero_offset        = 0;
const float MIN_ITEM_G        = 5.0;
const unsigned long SETTLE_MS = 500;
const int WEIGHT_SAMPLES      = 5;

float toleranceMin = 300.0;
float toleranceMax = 1000.0;

const int SERVO_STRAIGHT = 0;
const int SERVO_DIVERT   = 90;

const unsigned long TIMEOUT_ITEM_ON_SCALE = 15000;
const unsigned long TIMEOUT_TRAVEL        = 20000;
const unsigned long TIMEOUT_CLEAR         = 15000;
const unsigned long CLEAR_DELAY_MS        = 600;
const unsigned long SERVO_MIN_HOLD_MS     = 2000;

// Konstanta encoder, parameter PID kecepatan motor, dan objek perangkat.
volatile long encoderValue = 0;
const int PULSES_PER_MOTOR_REV = 11;
const float GEAR_RATIO = 90.0;
const float PULSES_PER_SHAFT_REV = PULSES_PER_MOTOR_REV * GEAR_RATIO;

const int freq = 5000;
const int resolution = 8;
const int PWM_MAX = 255;

float setpointRPM = 60.0;
const float MAX_RPM_LIMIT = 200.0;

float Kp = 2.0;
float Ki = 5.0;
float Kd = 0.05;

const unsigned long PID_INTERVAL_MS = 100;
const float RPM_FILTER_ALPHA = 0.3;
const float PWM_START = 120.0;

float rpmFiltered = 0;
float pidIntegral = 0;
float pidPrevMeas = 0;
int   pwmOut = 0;

MFRC522 rfid(PIN_RFID_SS, PIN_RFID_RST);
Servo sortingServo;
HX711 scale;

// Definisi state machine dan variabel status siklus checkweigher.
enum State {
  WAIT_RFID,
  WAIT_ITEM_ON_SCALE,
  WEIGHING,
  CONVEYOR_RUN,
  SORTING,
  WAIT_CLEAR
};
const char* STATE_NAMES[] = {
  "WAIT_RFID", "WAIT_ITEM_ON_SCALE", "WEIGHING",
  "CONVEYOR_RUN", "SORTING", "WAIT_CLEAR"
};

State state = WAIT_RFID;
unsigned long stateStart = 0;

String currentUID = "";
float currentWeightG = 0;
String currentCategory = "";
bool conveyorRunning = false;

float weightSum = 0;
int weightCount = 0;

bool irClearSeen = false;
unsigned long irClearTime = 0;

bool tareRequested = false;
bool pendingWeighingPublish = false;
unsigned long conveyorCycleStartMs = 0;
float cycleRpmSum = 0.0;
int cycleRpmCount = 0;

bool irDetected();
void startConveyor();
void stopConveyor();
void resetCycle();

// Membaca 7 sampel raw HX711 lalu mengambil rata-rata 3 nilai tengah untuk meredam lonjakan pembacaan.
long bacaRawStabil() {
  const int jumlahSampel = 7;
  long data[jumlahSampel];

  // Ambil 7 sampel raw dari HX711 dengan batas waktu tunggu 200 ms per sampel.
  for (int i = 0; i < jumlahSampel; i++) {
    unsigned long waitStart = millis();
    while (!scale.is_ready()) {
      if (millis() - waitStart > 200) return zero_offset;
      delay(1);
    }
    data[i] = scale.read();
  }

  // Urutkan sampel untuk membuang noise lonjakan ekstrem di ujung bawah dan atas.
  for (int i = 0; i < jumlahSampel - 1; i++) {
    for (int j = i + 1; j < jumlahSampel; j++) {
      if (data[i] > data[j]) {
        long temp = data[i];
        data[i] = data[j];
        data[j] = temp;
      }
    }
  }

  return (data[2] + data[3] + data[4]) / 3;
}

// Mengonversi nilai mentah loadcell menjadi gram berdasarkan zero offset dan faktor kalibrasi.
float getWeightGram() {
  if (fabs(CALIBRATION_FACTOR) < 0.0001) return 0.0;
  long rawSekarang = bacaRawStabil();
  float beratGram = (float)(rawSekarang - zero_offset) / CALIBRATION_FACTOR;

  if (fabs(beratGram) < 0.2) {
    beratGram = 0.0;
  }
  return beratGram;
}

// Mengunci ulang titik nol timbangan dalam kondisi tanpa beban.
void prosesTare() {
  Serial.println("[LOADCELL] Melakukan Tare (Nol-kan timbangan), pastikan kosong...");
  delay(500);
  zero_offset = bacaRawStabil();
  Serial.printf("[LOADCELL] Tare selesai! Zero Offset: %ld\n", zero_offset);
}

// Menjalankan prosedur kalibrasi interaktif melalui Serial Monitor menggunakan beban referensi.
void runInteractiveCalibration() {
  stopConveyor();
  Serial.println("\n==================================================");
  Serial.println("[KALIBRASI] Mode Kalibrasi LoadCell HX711");
  Serial.println("Langkah 1: KOSONGKAN platform timbangan sekarang!");
  Serial.println("Menunggu 3 detik untuk mengunci titik nol (Tare)...");
  delay(3000);

  // Tahap 1: Ambil nilai titik nol (tare) saat timbangan kosong.
  zero_offset = bacaRawStabil();
  Serial.printf("[KALIBRASI] Tare selesai! Zero Offset terkunci di: %ld\n", zero_offset);
  Serial.println("\nLangkah 2: Letakkan barang uji di atas load cell,");
  Serial.println("lalu KETIK berat asli barang dalam gram (contoh: 65 atau 314.7) dan tekan ENTER:");

  while (Serial.available()) Serial.read();

  // Tahap 2: Tunggu input berat referensi (gram) dari Serial Monitor.
  String input = "";
  while (true) {
    if (Serial.available() > 0) {
      input = Serial.readStringUntil('\n');
      input.trim();
      if (input.length() > 0) break;
    }
    delay(20);
  }

  float knownWeight = input.toFloat();
  if (knownWeight <= 0) {
    Serial.println("[KALIBRASI] Input tidak valid (harus > 0), kalibrasi dibatalkan.\n");
    return;
  }

  Serial.printf("[KALIBRASI] Mengukur beban %.1f g, jangan sentuh load cell...\n", knownWeight);
  delay(1000);

  // Hitung faktor kalibrasi baru dari selisih pembacaan raw beban terhadap titik nol.
  long rawBeban = bacaRawStabil();
  long selisihRaw = rawBeban - zero_offset;

  if (abs(selisihRaw) < 100) {
    Serial.println("[KALIBRASI] ERROR: Perubahan raw terlalu kecil! Pastikan benda sudah diletakkan.\n");
    return;
  }

  CALIBRATION_FACTOR = (float)selisihRaw / knownWeight;

  Serial.println("--------------------------------------------------");
  Serial.printf("Raw Kosong (Offset) : %ld\n", zero_offset);
  Serial.printf("Raw Dengan Beban    : %ld\n", rawBeban);
  Serial.printf("Berat Referensi     : %.1f g\n", knownWeight);
  Serial.printf("CALIBRATION_FACTOR  : %.4f\n", CALIBRATION_FACTOR);
  Serial.printf("Hasil Cek Timbang   : %.1f g\n", getWeightGram());
  Serial.println("--------------------------------------------------");
  Serial.println("SALIN baris berikut ke kode Anda agar tersimpan permanen:");
  Serial.printf("float CALIBRATION_FACTOR = %.4f;\n", CALIBRATION_FACTOR);
  Serial.println("==================================================\n");
}

// Mengembalikan timestamp waktu lokal WIB dalam format RFC3339 apabila NTP tersinkronisasi.
String getTimestamp() {
  if (!ntpSynced) return "";
  struct tm t;
  if (!getLocalTime(&t)) return "";
  char buf[30];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S+07:00", &t);
  return String(buf);
}

// Mengirim payload ke topik MQTT ketika koneksi broker aktif.
void mqttPublish(const char* topic, const char* payload, bool retain = false) {
  if (mqtt.connected()) {
    mqtt.publish(topic, payload, retain);
  }
}

// Mengirim data hasil penimbangan barang, UID RFID, dan kecepatan konveyor ke broker MQTT.
void publishWeighing(float conveyorSpeed) {
  JsonDocument doc;
  doc["rfid_uid"] = currentUID;
  doc["weight"] = currentWeightG;
  doc["conveyor_speed"] = conveyorSpeed;
  String ts = getTimestamp();
  if (ts.length() > 0) doc["timestamp"] = ts;

  char buf[256];
  serializeJson(doc, buf, sizeof(buf));
  mqttPublish("checkweigher/weighing", buf);
  Serial.printf("[MQTT] Publish weighing: %s\n", buf);
}

// Mengirim data telemetri kecepatan RPM dan nilai PWM motor ke broker MQTT.
void publishConveyorRPM() {
  JsonDocument doc;
  doc["actual_rpm"] = rpmFiltered;
  doc["pwm_value"] = pwmOut;
  String ts = getTimestamp();
  if (ts.length() > 0) doc["timestamp"] = ts;

  char buf[200];
  serializeJson(doc, buf, sizeof(buf));
  mqttPublish("checkweigher/conveyor/rpm", buf);
}

// Menangani pesan kontrol, threshold toleransi, dan setpoint RPM yang masuk dari broker MQTT.
void mqttCallback(char* topicName, byte* payload, unsigned int len) {
  // Salin payload ke buffer null-terminated agar aman diparsing.
  char msg[256];
  unsigned int n = len < sizeof(msg) - 1 ? len : sizeof(msg) - 1;
  memcpy(msg, payload, n);
  msg[n] = '\0';

  String t = String(topicName);
  Serial.printf("[MQTT] Pesan masuk topik=%s payload=%s\n", topicName, msg);

  // Proses perintah kontrol motor dan tare dari dashboard.
  if (t == "checkweigher/command") {
    JsonDocument doc;
    if (deserializeJson(doc, msg) != DeserializationError::Ok) return;

    String cmd = doc["command"].as<String>();
    cmd.toUpperCase();

    if (cmd == "TARE") {
      tareRequested = true;
      Serial.println("[CMD] TARE diterima dari dashboard");
    } else if (cmd == "START") {
      Serial.println("[CMD] START diterima dari dashboard");
      startConveyor();
    } else if (cmd == "STOP") {
      Serial.println("[CMD] STOP diterima dari dashboard");
      resetCycle();
    }
  }
  // Perbarui batas toleransi berat ringan dan maksimum.
  else if (t == "checkweigher/config/threshold") {
    JsonDocument doc;
    if (deserializeJson(doc, msg) != DeserializationError::Ok) return;

    if (!doc["tolerance_min"].isNull()) toleranceMin = doc["tolerance_min"].as<float>();
    if (!doc["tolerance_max"].isNull()) toleranceMax = doc["tolerance_max"].as<float>();
    Serial.printf("[CMD] Threshold update dari web: min=%.1f max=%.1f\n", toleranceMin, toleranceMax);
  }
  // Perbarui target kecepatan setpoint RPM konveyor.
  else if (t == "checkweigher/config/setpoint") {
    JsonDocument doc;
    if (deserializeJson(doc, msg) != DeserializationError::Ok) return;

    if (!doc["setpoint_rpm"].isNull()) {
      setpointRPM = constrain(doc["setpoint_rpm"].as<float>(), 0.0, MAX_RPM_LIMIT);
      Serial.printf("[CMD] Setpoint RPM update dari web: %.2f\n", setpointRPM);
    }
  }
}

// Menghubungkan ESP32 ke broker MQTT serta mendaftarkan langganan topik perintah dan konfigurasi.
void connectMqtt() {
  String clientId = "esp32-checkweigher-" + String((uint32_t)ESP.getEfuseMac(), HEX);

  Serial.print("[MQTT] Menghubungkan ke broker... ");
  if (mqtt.connect(clientId.c_str())) {
    Serial.println("terhubung.");

    mqtt.subscribe("checkweigher/command");
    mqtt.subscribe("checkweigher/config/threshold");
    mqtt.subscribe("checkweigher/config/setpoint");

    Serial.println("[MQTT] Subscribe: command, config/threshold, config/setpoint");
  } else {
    Serial.printf("gagal, rc=%d\n", mqtt.state());
  }
}

// Menjaga koneksi klien MQTT tetap aktif dan mencoba menyambung ulang tiap 5 detik jika terputus.
void mqttLoop() {
  static unsigned long lastTry = 0;
  if (WiFi.status() != WL_CONNECTED) return;

  if (!mqtt.connected()) {
    if (millis() - lastTry > 5000) {
      lastTry = millis();
      connectMqtt();
    }
  } else {
    mqtt.loop();
  }
}

// Mengirim data telemetri RPM konveyor sesuai interval waktu status motor.
void telemetryLoop() {
  static unsigned long lastRPM = 0;
  unsigned long rpmInterval = conveyorRunning ? 1000 : 5000;
  if (millis() - lastRPM >= rpmInterval) {
    lastRPM = millis();
    publishConveyorRPM();
  }
}

// Menghitung pertambahan atau pengurangan pulsa rotary encoder melalui interrupt GPIO.
void IRAM_ATTR handleEncoder() {
  if (digitalRead(ENC_B) > 0) encoderValue++;
  else encoderValue--;
}

// Memperbarui state mesin aktif dan mencatat waktu transisi state.
void changeState(State s) {
  state = s;
  stateStart = millis();
  Serial.printf("[STATE] -> %s\n", STATE_NAMES[s]);
}

// Memeriksa status deteksi objek pada sensor inframerah.
bool irDetected() {
  return digitalRead(PIN_IR_SENSOR) == IR_ACTIVE_STATE;
}

// Menyalakan motor penggerak konveyor dengan nilai PWM awal.
void startConveyor() {
  digitalWrite(IN1, HIGH);
  digitalWrite(IN2, LOW);
  pidIntegral = PWM_START;
  pidPrevMeas = rpmFiltered;
  pwmOut = (int)PWM_START;
  ledcWrite(ENA, pwmOut);
  conveyorRunning = true;
}

// Menghentikan motor konveyor dan mereset akumulasi integral PID.
void stopConveyor() {
  ledcWrite(ENA, 0);
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  pwmOut = 0;
  pidIntegral = 0;
  conveyorRunning = false;
}

// Mengklasifikasikan berat barang menjadi kategori RINGAN, BERAT, atau ERROR.
String determineCategory(float weight) {
  if (weight < toleranceMin) return "RINGAN";
  if (weight > toleranceMax) return "ERROR";
  return "BERAT";
}

// Menghitung kecepatan RPM aktual dari encoder dan memperbarui output PWM motor via kontrol PID.
void updatePID() {
  static unsigned long lastT = 0;
  static long lastPulses = 0;

  unsigned long now = millis();
  if (now - lastT < PID_INTERVAL_MS) return;
  float dt = (now - lastT) / 1000.0;
  lastT = now;

  // Baca jumlah pulsa encoder secara atomik agar tidak bentrok dengan interrupt.
  noInterrupts();
  long pulses = encoderValue;
  interrupts();
  long delta = pulses - lastPulses;
  lastPulses = pulses;

  // Konversi pulsa ke RPM lalu haluskan dengan Exponential Moving Average.
  float rpmRaw = ((float)abs(delta) / PULSES_PER_SHAFT_REV) / dt * 60.0;
  rpmFiltered = RPM_FILTER_ALPHA * rpmRaw + (1.0 - RPM_FILTER_ALPHA) * rpmFiltered;
  // Potong nilai sangat kecil ke nol agar tidak terjebak di subnormal float32 saat berhenti.
  if (rpmRaw == 0.0 && rpmFiltered < 0.05) {
    rpmFiltered = 0.0;
  }

  if (!conveyorRunning) return;

  // Kumpulkan sampel RPM untuk rata-rata siklus setelah masa akselerasi 500 ms.
  if (pendingWeighingPublish && (now - conveyorCycleStartMs >= 500)) {
    cycleRpmSum += rpmFiltered;
    cycleRpmCount++;
  }

  // Hitung komponen P, I (dengan batas anti-windup), dan D untuk output PWM motor.
  float error = setpointRPM - rpmFiltered;
  float pTerm = Kp * error;

  pidIntegral += Ki * error * dt;
  pidIntegral = constrain(pidIntegral, 0.0, (float)PWM_MAX);

  float dTerm = -Kd * (rpmFiltered - pidPrevMeas) / dt;
  pidPrevMeas = rpmFiltered;

  float out = pTerm + pidIntegral + dTerm;
  pwmOut = (int)constrain(out, 0.0, (float)PWM_MAX);

  ledcWrite(ENA, pwmOut);
}

// Mengirim data penimbangan tertunda jika ada, menghentikan konveyor, lalu mereset siklus ke WAIT_RFID.
void resetCycle() {
  if (pendingWeighingPublish) {
    float avgSpeed = (cycleRpmCount > 0) ? (cycleRpmSum / cycleRpmCount) : rpmFiltered;
    publishWeighing(avgSpeed);
    pendingWeighingPublish = false;
  }
  stopConveyor();
  sortingServo.write(SERVO_STRAIGHT);
  currentUID = "";
  currentWeightG = 0;
  currentCategory = "";
  weightSum = 0;
  weightCount = 0;
  cycleRpmSum = 0.0;
  cycleRpmCount = 0;
  irClearSeen = false;
  changeState(WAIT_RFID);
  Serial.println("\n[INFO] Siap! Silakan scan RFID barang (atau ketik 'k' kalibrasi / 't' tare).");
}

// Membaca perintah teks dari Serial Monitor untuk tare ('t'), kalibrasi ('k'), atau cek berat ('w').
void handleSerialCommand() {
  if (Serial.available() > 0) {
    String input = Serial.readStringUntil('\n');
    input.trim();

    if (input.equalsIgnoreCase("t")) {
      tareRequested = true;
    } else if (input.equalsIgnoreCase("k")) {
      runInteractiveCalibration();
      resetCycle();
    } else if (input.equalsIgnoreCase("w")) {
      long r = bacaRawStabil();
      float g = getWeightGram();
      Serial.printf("[CEK] Raw: %ld | Berat: %.1f g | CalFactor: %.4f\n", r, g, CALIBRATION_FACTOR);
    }
  }
}

// Menginisialisasi seluruh pin hardware, sensor, koneksi WiFi, NTP, dan konfigurasi MQTT.
void setup() {
  Serial.begin(115200);
  while (!Serial);

  // Konfigurasi servo sortir dan arahkan ke jalur lurus awal.
  ESP32PWM::allocateTimer(0);
  sortingServo.setPeriodHertz(50);
  sortingServo.attach(PIN_SERVO, 500, 2400);
  sortingServo.write(SERVO_STRAIGHT);

  // Konfigurasi driver motor L298N dan kanal PWM.
  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  ledcAttachChannel(ENA, freq, resolution, 8);
  stopConveyor();

  // Konfigurasi pin encoder dengan interrupt RISING dan pin sensor IR.
  pinMode(ENC_A, INPUT_PULLUP);
  pinMode(ENC_B, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(ENC_A), handleEncoder, RISING);

  pinMode(PIN_IR_SENSOR, INPUT);

  // Inisialisasi antarmuka SPI dan pembaca kartu RFID MFRC522.
  SPI.begin(PIN_RFID_SCK, PIN_RFID_MISO, PIN_RFID_MOSI, PIN_RFID_SS);
  rfid.PCD_Init();

  // Inisialisasi loadcell HX711 dan lakukan tare awal saat boot.
  scale.begin(PIN_HX711_DT, PIN_HX711_SCK);
  while (!scale.is_ready()) {
    Serial.println("[LOADCELL] Menunggu modul HX711 siap...");
    delay(500);
  }
  Serial.println("[LOADCELL] Pastikan timbangan KOSONG saat boot untuk tare (nol)...");
  prosesTare();

  // Hubungkan ESP32 ke jaringan WiFi dan sinkronkan waktu melalui NTP.
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS, WIFI_CHANNEL);
  Serial.print("[WIFI] Menghubungkan");
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
    delay(250);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(" terhubung, IP: ");
    Serial.println(WiFi.localIP());

    configTime(GMT_OFFSET, 0, NTP_SERVER);
    struct tm t;
    if (getLocalTime(&t, 5000)) {
      ntpSynced = true;
      Serial.println("[NTP] Waktu tersinkronisasi.");
    } else {
      Serial.println("[NTP] Gagal sinkronisasi.");
    }
  } else {
    Serial.println(" gagal (lanjut tanpa MQTT).");
  }

  // Konfigurasi alamat broker, callback, dan batas buffer MQTT.
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setCallback(mqttCallback);
  mqtt.setBufferSize(1024);
  mqtt.setSocketTimeout(3);

  Serial.println("==================================================");
  Serial.println(" Sistem Checkweigher IoT (Anti-Spike Filter)");
  Serial.println(" - Ketik 'k' + Enter : Kalibrasi berat barang");
  Serial.println(" - Ketik 't' + Enter : Tare (nol-kan) ulang");
  Serial.println(" - Ketik 'w' + Enter : Cek Raw ADC & Berat saat ini");
  Serial.println("==================================================");

  resetCycle();
}

// Menjalankan rutinitas background dan alur state machine checkweigher secara terus-menerus.
void loop() {
  // Jalankan tugas background non-blocking: MQTT, telemetri, PID, dan perintah serial.
  mqttLoop();
  telemetryLoop();
  updatePID();
  handleSerialCommand();

  if (tareRequested) {
    tareRequested = false;
    prosesTare();
  }

  switch (state) {

    // Tahap 1: Tunggu kartu/tag RFID dipindai dan baca UID-nya.
    case WAIT_RFID: {
      if (rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial()) {
        currentUID = "";
        for (byte i = 0; i < rfid.uid.size; i++) {
          if (rfid.uid.uidByte[i] < 0x10) currentUID += "0";
          currentUID += String(rfid.uid.uidByte[i], HEX);
        }
        currentUID.toUpperCase();
        rfid.PICC_HaltA();
        rfid.PCD_StopCrypto1();

        Serial.print("\n[RFID] Barang terdaftar. UID: ");
        Serial.println(currentUID);

        if (scale.is_ready() && fabs(getWeightGram()) > MIN_ITEM_G) {
          Serial.println("[LOADCELL] Barang sudah terdeteksi di timbangan, langsung menimbang...");
          weightSum = 0;
          weightCount = 0;
          changeState(WEIGHING);
        } else {
          Serial.println("[INFO] Silakan letakkan barang di loadcell...");
          changeState(WAIT_ITEM_ON_SCALE);
        }
      }
      break;
    }

    // Tahap 2: Tunggu barang diletakkan di atas loadcell hingga melewati ambang berat minimum.
    case WAIT_ITEM_ON_SCALE: {
      static unsigned long lastDbg = 0;

      if (scale.is_ready()) {
        float w = fabs(getWeightGram());

        if (millis() - lastDbg > 500) {
          lastDbg = millis();
          Serial.printf("[DEBUG] Berat terbaca: %.1f g\n", w);
        }

        if (w > MIN_ITEM_G) {
          Serial.println("[LOADCELL] Barang terdeteksi, menunggu stabil...");
          weightSum = 0;
          weightCount = 0;
          changeState(WEIGHING);
          break;
        }
      } else if (millis() - lastDbg > 500) {
        lastDbg = millis();
        Serial.println("[DEBUG] HX711 belum ready, cek wiring DT/SCK");
      }

      if (millis() - stateStart > TIMEOUT_ITEM_ON_SCALE) {
        Serial.println("[WARNING] Barang tidak diletakkan di loadcell (timeout).");
        resetCycle();
      }
      break;
    }

    // Tahap 3: Tunggu stabilisasi beban, hitung rata-rata berat, tentukan kategori, lalu jalankan konveyor.
    case WEIGHING: {
      if (millis() - stateStart < SETTLE_MS) break;

      if (scale.is_ready()) {
        weightSum += fabs(getWeightGram());
        weightCount++;
      }

      if (weightCount >= WEIGHT_SAMPLES) {
        currentWeightG = weightSum / weightCount;

        if (currentWeightG < MIN_ITEM_G) {
          Serial.println("[WARNING] Barang diangkat saat penimbangan. Ulangi.");
          resetCycle();
          break;
        }

        currentCategory = determineCategory(currentWeightG);

        Serial.printf("[LOADCELL] Berat: %.1f g -> Kategori: %s\n",
                      currentWeightG, currentCategory.c_str());

        if (currentCategory == "ERROR") {
          publishWeighing(0.0);
          Serial.println("[ERROR] Berat melebihi toleransi maksimum! Konveyor TIDAK dijalankan.");
          Serial.println("[INFO] Angkat barang, lalu siklus akan reset.");
          resetCycle();
          break;
        }

        pendingWeighingPublish = true;
        cycleRpmSum = 0.0;
        cycleRpmCount = 0;

        Serial.println("[CONVEYOR] Conveyor dijalankan...");
        startConveyor();
        conveyorCycleStartMs = millis();
        changeState(CONVEYOR_RUN);
      }
      break;
    }

    // Tahap 4: Pantau sensor IR hingga barang mencapai titik sortir atau batas waktu perjalanan habis.
    case CONVEYOR_RUN: {
      if (irDetected()) {
        Serial.println("[IR] Barang tiba di tempat sortir.");
        changeState(SORTING);
        break;
      }
      if (millis() - stateStart > TIMEOUT_TRAVEL) {
        Serial.println("[WARNING] Barang tidak sampai ke sensor IR (timeout).");
        resetCycle();
      }
      break;
    }

    // Tahap 5: Gerakkan servo ke sudut sortir jika barang RINGAN, atau biarkan lurus jika BERAT.
    case SORTING: {
      if (currentCategory == "RINGAN") {
        Serial.println("[SERVO] RINGAN -> servo 90 derajat (belok ke wadah sortir).");
        sortingServo.write(SERVO_DIVERT);
      } else {
        Serial.println("[SERVO] BERAT -> servo tetap (jalur lurus).");
        sortingServo.write(SERVO_STRAIGHT);
      }
      irClearSeen = false;
      changeState(WAIT_CLEAR);
      break;
    }

    // Tahap 6: Tunggu sensor IR bebas dari barang selama jeda aman sebelum mereset siklus.
    case WAIT_CLEAR: {
      if (!irDetected()) {
        if (!irClearSeen) {
          irClearSeen = true;
          irClearTime = millis();
        }
        if (millis() - irClearTime >= CLEAR_DELAY_MS &&
            millis() - stateStart >= SERVO_MIN_HOLD_MS) {
          Serial.println("[INFO] Barang sudah melewati tempat sortir.");
          resetCycle();
        }
      } else {
        irClearSeen = false;
      }

      if (millis() - stateStart > TIMEOUT_CLEAR) {
        Serial.println("[INFO] Sensor IR masih aktif terlalu lama, siklus diakhiri paksa.");
        resetCycle();
      }
      break;
    }
  }
}