/*
  Kotak Amal Pintar berbasis ESP32
  Pin:
    I2C SDA  -> GPIO21 (TCS34725 + LCD I2C)
    I2C SCL  -> GPIO22
    FC-51 OUT-> GPIO32
    Servo    -> GPIO25

  Library (Library Manager):
    - Adafruit TCS34725 (+ Adafruit BusIO)
    - LiquidCrystal I2C (Frank de Brabander)
    - ESP32Servo
  Board: ESP32 Dev Module
*/

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <Adafruit_TCS34725.h>
#include <LiquidCrystal_I2C.h>
#include <ESP32Servo.h>

// ================== KONFIGURASI ==================
const char* WIFI_SSID = "zamipot";
const char* WIFI_PASS = "putrisaljudantujuhkurcaci";

// Tanpa slash di akhir, contoh: https://proyek-anda-default-rtdb.firebaseio.com
const char* FIREBASE_URL = "https://PROJECT_ID-default-rtdb.firebaseio.com";
const char* NODE_ID      = "kotak_amal_01";
// Jika rules butuh auth, isi database secret / token, jika tidak kosongkan.
const char* FIREBASE_AUTH = "";

// Telegram: token dari @BotFather, chat id dari getUpdates.
// JANGAN upload file ini ke GitHub/publik jika token sudah terisi.
const bool  USE_TELEGRAM = true;
const char* TG_TOKEN     = "9000048911:AAEkWAtOVY7hZzb8yomtLxgEpz75JndiCHA";
const char* TG_CHAT_ID   = "1145817188";


#define PIN_SDA    21
#define PIN_SCL    22
#define PIN_IR     32
#define PIN_SERVO  25

#define LCD_ADDR   0x27   // cek dengan I2C scanner (bisa 0x3F)

#define SERVO_OPEN_ANGLE   0    // uang jatuh
#define SERVO_CLOSE_ANGLE  90   // uang tertahan di posisi baca

// true  = hanya cetak nilai RGB ternormalisasi ke Serial (untuk kalibrasi)
// false = mode normal (klasifikasi + kirim data)
const bool CALIBRATION_MODE = false;

// ================== REFERENSI WARNA ==================
// ISI SETELAH KALIBRASI. Nilai di bawah hanya PLACEHOLDER.
// Format: {nominal, r/c, g/c, b/c}
// Format: {nominal, label, r/c, g/c, b/c}
// Satu nominal boleh punya BANYAK entri (uang lama, uang baru, emisi lain).
// Semua angka di bawah PLACEHOLDER. Isi dari hasil kalibrasi tiap lembar asli.
// Tambah baris sebanyak emisi yang ingin dikenali.
struct Ref { int nominal; const char* label; float r, g, b; };
Ref REFS[] = {
  { 0,      "0 kertas",    0.3100f, 0.3500f, 0.3000f },  // PLACEHOLDER, belum diukur
  { 1000,   "1000 baru",   0.5435f, 0.4898f, 0.3536f },  // median dataset
  { 2000,   "2000 baru",   0.5276f, 0.4826f, 0.3584f },  // median dataset
  { 5000,   "5000 baru",   0.5150f, 0.3908f, 0.2551f },  // median dataset
  { 10000,  "10000 baru",  0.5391f, 0.4457f, 0.3340f },  // median dataset
  { 20000,  "20000 baru",  0.4744f, 0.4535f, 0.2893f },  // median dataset
  { 50000,  "50000 baru",  0.4170f, 0.4407f, 0.3377f },  // SEMENTARA: rata-rata 3 bacaan live
  { 100000, "100000 baru", 0.5089f, 0.3215f, 0.2020f },  // LAMA, asal tidak diketahui
};
const int NUM_REFS = sizeof(REFS) / sizeof(REFS[0]);
const float DIST_THRESHOLD = 0.10f;
// ================== OBJEK ==================
Adafruit_TCS34725 tcs(TCS34725_INTEGRATIONTIME_50MS, TCS34725_GAIN_4X);
LiquidCrystal_I2C lcd(LCD_ADDR, 16, 2);
Servo gate;

// ================== STATE ==================
long totalSaldo = 0;
int  lastNominal = 0;

struct Pending { char waktu[20]; int nominal; };
const int QUEUE_MAX = 100;
Pending queueBuf[QUEUE_MAX];
int queueCount = 0;

unsigned long lastFlush = 0;

// ================== UTIL ==================
String firebaseUrl(const String& path) {
  String url = String(FIREBASE_URL) + "/" + NODE_ID + "/" + path + ".json";
  if (strlen(FIREBASE_AUTH) > 0) url += "?auth=" + String(FIREBASE_AUTH);
  return url;
}

void getTimeString(char* out, size_t len) {
  struct tm t;
  if (getLocalTime(&t, 200)) {
    strftime(out, len, "%Y-%m-%d %H:%M:%S", &t);
  } else {
    strncpy(out, "waktu-belum-sinkron", len);
    out[len - 1] = 0;
  }
}

void showLCD(const String& l1, const String& l2) {
  lcd.clear();
  lcd.setCursor(0, 0); lcd.print(l1.substring(0, 16));
  lcd.setCursor(0, 1); lcd.print(l2.substring(0, 16));
}

void showStatus() {
  String l1 = lastNominal > 0 ? "Last:" + String(lastNominal) : "Siap";
  showLCD(l1, "Total:" + String(totalSaldo));
}

// ================== WIFI & FIREBASE ==================
// wait=true  : dipakai di setup, menunggu sampai 15 detik.
// wait=false : dipakai di loop, tidak memblokir; coba ulang tiap 30 detik.
void connectWiFi(bool wait) {
  if (WiFi.status() == WL_CONNECTED) return;
  static unsigned long lastTry = 0;
  if (!wait && millis() - lastTry < 30000) return;
  lastTry = millis();
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);
    WiFi.config(IPAddress(192, 168, 137, 200), IPAddress(192, 168, 137, 1),
              IPAddress(255, 255, 255, 0), IPAddress(8, 8, 8, 8), IPAddress(1, 1, 1, 1));
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  if (wait) {
    unsigned long t0 = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) delay(250);
  }
}

// Untuk prototipe. Produksi: pakai sertifikat root yang valid.
bool httpRequest(const char* method, const String& url, const String& body, String* resp = nullptr) {
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) return false;
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, body);
  if (resp && code > 0) *resp = http.getString();
  http.end();
  return code >= 200 && code < 300;
}

bool sendTransaction(const char* waktu, int nominal, long total) {
  String body = String("{\"waktu\":\"") + waktu + "\",\"nominal\":" + nominal + "}";
  if (!httpRequest("POST", firebaseUrl("log"), body)) return false;
  if (!httpRequest("PUT", firebaseUrl("total"), String(total))) return false;
  if (!httpRequest("PUT", firebaseUrl("terakhir"), String(nominal))) return false;
  return true;
}

void flushQueue() {
  if (queueCount == 0 || WiFi.status() != WL_CONNECTED) return;
  // Kirim dari yang paling lama. Jika gagal, berhenti dan coba lagi nanti.
  while (queueCount > 0) {
    if (!sendTransaction(queueBuf[0].waktu, queueBuf[0].nominal, totalSaldo)) return;
    for (int i = 1; i < queueCount; i++) queueBuf[i - 1] = queueBuf[i];
    queueCount--;
  }
}

void enqueue(const char* waktu, int nominal) {
  if (queueCount >= QUEUE_MAX) return;  // antrean penuh: data baru terbuang
  strncpy(queueBuf[queueCount].waktu, waktu, 19);
  queueBuf[queueCount].waktu[19] = 0;
  queueBuf[queueCount].nominal = nominal;
  queueCount++;
}

// Pesan Telegram: gunakan \n untuk baris baru, hindari tanda kutip ganda.
// Tidak diantrekan saat offline (pesan yang gagal terkirim hilang).
String tgMsg = "";

bool sendTelegram(const String& text) {
  if (!USE_TELEGRAM) return false;
  if (WiFi.status() != WL_CONNECTED) { Serial.println("[TG] WiFi tidak tersambung"); return false; }
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + TG_TOKEN + "/sendMessage";
  String body = String("{\"chat_id\":\"") + TG_CHAT_ID + "\",\"text\":\"" + text + "\"}";
  if (!http.begin(client, url)) { Serial.println("[TG] begin gagal"); return false; }
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  String resp = (code > 0) ? http.getString() : "";
  Serial.printf("[TG] kode %d %s\n", code, resp.substring(0, 100).c_str());
  http.end();
  return code >= 200 && code < 300;
}

void restoreTotalFromCloud() {
  String resp;
  if (httpRequest("GET", firebaseUrl("total"), "", &resp)) {
    resp.trim();
    if (resp != "null" && resp.length() > 0) totalSaldo = resp.toInt();
  }
}

// ================== SENSOR WARNA ==================
bool readColor(float& rn, float& gn, float& bn) {
  const int N = 5;
  float sr = 0, sg = 0, sb = 0;
  for (int i = 0; i < N; i++) {
    uint16_t r, g, b, c;
    tcs.getRawData(&r, &g, &b, &c);
    if (c == 0) return false;
    sr += (float)r / c; sg += (float)g / c; sb += (float)b / c;
    delay(60);
  }
  rn = sr / N; gn = sg / N; bn = sb / N;
  return true;
}

// Mengembalikan indeks entri REFS terdekat, atau -1 jika tidak dikenali.
int classify(float r, float g, float b, float& bestDist) {
  int best = -1;
  bestDist = 1e9;
  for (int i = 0; i < NUM_REFS; i++) {
    float d = sqrt(sq(r - REFS[i].r) + sq(g - REFS[i].g) + sq(b - REFS[i].b));
    if (d < bestDist) { bestDist = d; best = i; }
  }
  return (bestDist <= DIST_THRESHOLD) ? best : -1;
}
void cekInternet() {
  Serial.printf("[Net] IP %s, gateway %s, DNS %s, sinyal %d dBm\n",
                WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                WiFi.dnsIP().toString().c_str(), WiFi.RSSI());
  IPAddress ip;
    if (WiFi.hostByName("api.telegram.org", ip) && ip != IPAddress(0, 0, 0, 0))
    Serial.printf("[Net] DNS OK: %s\n", ip.toString().c_str());
  else { Serial.println("[Net] DNS GAGAL"); return; }
  WiFiClientSecure c;
  c.setInsecure();
  c.setTimeout(8);
  if (c.connect("api.telegram.org", 443)) { Serial.println("[Net] HTTPS ke Telegram OK"); c.stop(); }
  else Serial.println("[Net] HTTPS ke Telegram GAGAL");
}

// ================== SETUP ==================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_IR, INPUT);

  Wire.begin(PIN_SDA, PIN_SCL);
  lcd.init();
  lcd.backlight();
  showLCD("Kotak Amal", "Memulai...");

  gate.setPeriodHertz(50);
  gate.attach(PIN_SERVO, 500, 2400);
  gate.write(SERVO_OPEN_ANGLE);

  if (!tcs.begin()) {
    showLCD("TCS34725 ERROR", "Cek kabel I2C");
    Serial.println("TCS34725 tidak terdeteksi");
    while (true) delay(1000);
  }

  connectWiFi(true);
  Serial.println(WiFi.status() == WL_CONNECTED
                   ? "WiFi OK: " + WiFi.localIP().toString()
                   : "WiFi GAGAL (cek SSID/password, harus 2,4 GHz)");
  configTime(7 * 3600, 0, "pool.ntp.org", "time.google.com");  // WIB
  if (!CALIBRATION_MODE) restoreTotalFromCloud();

  showStatus();
  Serial.println(CALIBRATION_MODE ? "MODE KALIBRASI" : "MODE NORMAL");

    if (WiFi.status() == WL_CONNECTED) cekInternet();
}

// ================== LOOP ==================
void loop() {
  // Reconnect & kirim ulang antrean secara berkala
  if (millis() - lastFlush > 5000) {
    lastFlush = millis();
    connectWiFi(false);
    if (!CALIBRATION_MODE) flushQueue();
  }

  // FC-51: LOW = ada objek
  if (digitalRead(PIN_IR) == LOW) {
    delay(30);                                  // debounce
    if (digitalRead(PIN_IR) != LOW) return;

    gate.write(SERVO_CLOSE_ANGLE);              // tahan uang
    showLCD("Membaca uang...", "");
    delay(400);                                 // beri waktu uang diam

    float r, g, b;
    if (!readColor(r, g, b)) {
      showLCD("Sensor error", "");
    } else if (CALIBRATION_MODE) {
      Serial.printf("RGB norm: %.3f, %.3f, %.3f\n", r, g, b);
      showLCD("Kalibrasi", String(r, 2) + " " + String(g, 2) + " " + String(b, 2));
    } else {
      float dist;
      int idx = classify(r, g, b, dist);
      int nominal = (idx >= 0) ? REFS[idx].nominal : 0;
      char waktu[20];
      getTimeString(waktu, sizeof(waktu));
      Serial.printf("RGB %.3f %.3f %.3f | dist %.3f | %s\n", r, g, b, dist,
                    idx >= 0 ? REFS[idx].label : "tidak dikenali");

      if (nominal > 0) {
        totalSaldo += nominal;
        lastNominal = nominal;
        showStatus();
        if (!sendTransaction(waktu, nominal, totalSaldo)) enqueue(waktu, nominal);
        tgMsg = String("Uang masuk: Rp") + nominal + "\\nTotal saldo: Rp" + totalSaldo +
                "\\nWaktu: " + waktu;
      } else {
        tgMsg = String("Peringatan: uang tidak dikenali\\nWaktu: ") + waktu;
        showLCD("Tidak dikenali", "Saldo tetap");
        String body = String("{\"waktu\":\"") + waktu + "\",\"r\":" + String(r, 3) +
                      ",\"g\":" + String(g, 3) + ",\"b\":" + String(b, 3) + "}";
        httpRequest("POST", firebaseUrl("log_tidak_dikenali"), body);
      }
    }

    delay(500);
    gate.write(SERVO_OPEN_ANGLE);               // lepas uang

    if (tgMsg.length() > 0 && !CALIBRATION_MODE) {
      if (!sendTelegram(tgMsg)) Serial.println("Telegram gagal terkirim");
    }
    tgMsg = "";

    // Tunggu sensor bebas agar 1 lembar tidak terhitung ganda
    unsigned long t0 = millis();
    while (digitalRead(PIN_IR) == LOW && millis() - t0 < 3000) delay(20);
    delay(500);

    if (!CALIBRATION_MODE) showStatus();
  }
}
