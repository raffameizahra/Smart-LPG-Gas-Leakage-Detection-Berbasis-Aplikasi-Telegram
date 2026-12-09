/*
 * ESP32 MQ-2 Gas Detection System - Multicore + Telegram
 *
 * Pembagian task:
 *   core 1 : sensorTask  -> baca MQ-2, kontrol buzzer (realtime, tidak pernah
 *                           tertahan oleh jaringan)
 *   core 1 : statusTask  -> indikator LED status WiFi + alarm gas
 *   core 0 : telegramTask-> WiFi + polling perintah bot + kirim notifikasi
 *
 * Alasan dipisah: handshake TLS dan request HTTPS ke Telegram bisa menahan
 * eksekusi sampai beberapa detik. Kalau satu loop, buzzer jadi lambat bereaksi.
 *
 * Catatan LED: saat gas bahaya terdeteksi, LED indikator ikut DIMATIKAN
 * (buzzer bunyi + LED mati = kondisi bahaya).
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>

// ---------- Konfigurasi ----------
#define WIFI_SSID "RAFFAMEIZAHRA3"
#define WIFI_PASSWORD "rameeyza1277"

// Ganti dengan token bot sendiri dari BotFather dan chat id tujuan
#define BOT_TOKEN "9211053881:AAGbiWIDE7Js5WQtaH2UuSycT8NAOgInQPI"
#define CHAT_ID "8433590967"

#define MQ2_PIN 34
#define BUZZER_PIN 23
#define LED_PIN 4

// Ambang batas deteksi gas (nilai ADC mentah 0-4095)
#define GAS_THRESHOLD 1500

// Histeresis supaya alarm tidak kedip-kedip di sekitar ambang batas
#define GAS_HYSTERESIS 150

#define WARMUP_MS 10000          // pemanasan sensor MQ-2
#define SENSOR_INTERVAL_MS 100   // periode baca sensor
#define DEBOUNCE_SAMPLES 3       // jumlah bacaan sama sebelum state diterima
#define BOT_POLL_INTERVAL_MS 1000
#define WIFI_RETRY_INTERVAL_MS 10000

// ---------- Tipe data ----------
enum AlarmMode {
  MODE_AUTO,        // buzzer mengikuti sensor gas
  MODE_MANUAL_ON,   // dipaksa bunyi dari Telegram (uji buzzer)
  MODE_MANUAL_OFF   // dibisukan dari Telegram
};

struct GasState {
  AlarmMode mode;
  bool alarmOn;
  bool gasDetected;
  bool warmingUp;
  int gasValue;
  bool wifiConnected;
};

struct Notification {
  char text[160];
};

// ---------- State bersama antar task ----------
static GasState state = { MODE_AUTO, false, false, true, 0, false };
static SemaphoreHandle_t stateMutex;
static QueueHandle_t notifyQueue;

WiFiClientSecure client;
UniversalTelegramBot bot(BOT_TOKEN, client);

const char GAS_KEYBOARD[] = "[[\"/on\",\"/off\"],[\"/auto\",\"/status\"]]";

// ---------- Akses state (selalu lewat mutex) ----------
GasState getState() {
  GasState copy;
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  copy = state;
  xSemaphoreGive(stateMutex);
  return copy;
}

void setMode(AlarmMode mode) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  state.mode = mode;
  xSemaphoreGive(stateMutex);
}

void setWifiConnected(bool connected) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  state.wifiConnected = connected;
  xSemaphoreGive(stateMutex);
}

// Titipkan pesan ke telegramTask. Tidak memblokir sensorTask kalau queue penuh.
void notify(const String &text) {
  Notification item;
  strncpy(item.text, text.c_str(), sizeof(item.text) - 1);
  item.text[sizeof(item.text) - 1] = '\0';
  xQueueSend(notifyQueue, &item, 0);
}

// ---------- Hardware ----------
void setBuzzer(bool on) {
  digitalWrite(BUZZER_PIN, on ? HIGH : LOW);
}

String modeLabel(AlarmMode mode) {
  switch (mode) {
    case MODE_MANUAL_ON: return "Manual ON";
    case MODE_MANUAL_OFF: return "Manual OFF (bisu)";
    default: return "Otomatis";
  }
}

String uptimeLabel() {
  unsigned long seconds = millis() / 1000;
  unsigned long hours = seconds / 3600;
  unsigned long minutes = (seconds % 3600) / 60;
  return String(hours) + " jam " + String(minutes) + " menit";
}

// ---------- Task sensor: core 1 ----------
void sensorTask(void *parameter) {
  bool stableReading = false;
  bool lastReading = false;
  int sampleCount = 0;
  bool firstRun = true;

  Serial.println("[sensor] warming up MQ-2...");
  vTaskDelay(pdMS_TO_TICKS(WARMUP_MS));

  xSemaphoreTake(stateMutex, portMAX_DELAY);
  state.warmingUp = false;
  xSemaphoreGive(stateMutex);

  Serial.println("[sensor] sensor siap");
  notify("Sensor MQ-2 selesai pemanasan, pemantauan gas aktif.");

  for (;;) {
    int gasValue = analogRead(MQ2_PIN);

    // Histeresis: ambang naik dan ambang turun dibedakan
    bool reading = stableReading
                     ? (gasValue >= GAS_THRESHOLD - GAS_HYSTERESIS)
                     : (gasValue >= GAS_THRESHOLD);

    // Debounce: bacaan analog MQ-2 sering berosilasi di sekitar ambang
    if (reading == lastReading) {
      if (sampleCount < DEBOUNCE_SAMPLES) sampleCount++;
    } else {
      lastReading = reading;
      sampleCount = 1;
    }

    if (sampleCount >= DEBOUNCE_SAMPLES) {
      stableReading = lastReading;
    }

    bool gasDetected = stableReading;

    xSemaphoreTake(stateMutex, portMAX_DELAY);
    bool gasChanged = (state.gasDetected != gasDetected);
    state.gasDetected = gasDetected;
    state.gasValue = gasValue;

    bool desiredAlarm;
    switch (state.mode) {
      case MODE_MANUAL_ON: desiredAlarm = true; break;
      case MODE_MANUAL_OFF: desiredAlarm = false; break;
      default: desiredAlarm = gasDetected; break;
    }

    bool alarmChanged = (state.alarmOn != desiredAlarm);
    state.alarmOn = desiredAlarm;
    AlarmMode mode = state.mode;
    xSemaphoreGive(stateMutex);

    if (alarmChanged || firstRun) {
      setBuzzer(desiredAlarm);
      Serial.printf("[sensor] alarm=%s gas=%d mode=%s core=%d\n",
                    desiredAlarm ? "ON" : "OFF",
                    gasValue,
                    modeLabel(mode).c_str(),
                    xPortGetCoreID());
    }

    // Notifikasi hanya untuk perubahan kondisi gas saat mode otomatis
    if (gasChanged && !firstRun && mode == MODE_AUTO) {
      if (gasDetected) {
        notify("BAHAYA! Gas terdeteksi (nilai " + String(gasValue) +
               "), buzzer dinyalakan.");
      } else {
        notify("Udara kembali normal (nilai " + String(gasValue) +
               "), buzzer dimatikan.");
      }
    }

    firstRun = false;
    vTaskDelay(pdMS_TO_TICKS(SENSOR_INTERVAL_MS));
  }
}

// ---------- Task indikator: core 1 ----------
void statusTask(void *parameter) {
  bool ledOn = false;

  for (;;) {
    GasState snapshot = getState();

    if (snapshot.gasDetected) {
      // Gas bahaya: LED ikut dimatikan
      ledOn = false;
      digitalWrite(LED_PIN, LOW);
      vTaskDelay(pdMS_TO_TICKS(100));
    } else if (snapshot.wifiConnected) {
      // WiFi tersambung dan udara normal: LED menyala tetap
      digitalWrite(LED_PIN, HIGH);
      vTaskDelay(pdMS_TO_TICKS(500));
    } else {
      // Belum tersambung: LED berkedip
      ledOn = !ledOn;
      digitalWrite(LED_PIN, ledOn ? HIGH : LOW);
      vTaskDelay(pdMS_TO_TICKS(250));
    }
  }
}

// ---------- Telegram ----------
void sendStatus() {
  GasState snapshot = getState();

  String msg = "*Status Deteksi Gas*\n";
  msg += "Buzzer : " + String(snapshot.alarmOn ? "BUNYI" : "MATI") + "\n";
  msg += "Udara  : " + String(snapshot.gasDetected ? "BAHAYA" : "Normal") + "\n";
  msg += "Nilai  : " + String(snapshot.gasValue) +
         " (ambang " + String(GAS_THRESHOLD) + ")\n";
  msg += "Sensor : " + String(snapshot.warmingUp ? "Pemanasan" : "Siap") + "\n";
  msg += "Mode   : " + modeLabel(snapshot.mode) + "\n";
  msg += "WiFi   : " + String(WiFi.RSSI()) + " dBm\n";
  msg += "Aktif  : " + uptimeLabel();

  bot.sendMessageWithReplyKeyboard(CHAT_ID, msg, "Markdown", GAS_KEYBOARD, true);
}

void sendMenu() {
  String msg = "Selamat datang di pemantau gas MQ-2.\n\n";
  msg += "/on - bunyikan buzzer (uji manual)\n";
  msg += "/off - bisukan buzzer (manual)\n";
  msg += "/auto - kembalikan ke mode otomatis sensor gas\n";
  msg += "/status - lihat kondisi perangkat";

  bot.sendMessageWithReplyKeyboard(CHAT_ID, msg, "", GAS_KEYBOARD, true);
}

void handleNewMessages(int messageCount) {
  for (int i = 0; i < messageCount; i++) {
    String chatId = String(bot.messages[i].chat_id);

    if (chatId != CHAT_ID) {
      bot.sendMessage(chatId, "Maaf, Anda tidak punya akses ke perangkat ini.", "");
      continue;
    }

    String text = bot.messages[i].text;
    Serial.println("[telegram] command > " + text);

    if (text == "/on") {
      setMode(MODE_MANUAL_ON);
      bot.sendMessage(CHAT_ID, "Buzzer dibunyikan (mode manual).", "");
    } else if (text == "/off") {
      setMode(MODE_MANUAL_OFF);
      bot.sendMessage(CHAT_ID, "Buzzer dibisukan (mode manual).", "");
    } else if (text == "/auto") {
      setMode(MODE_AUTO);
      bot.sendMessage(CHAT_ID, "Mode otomatis aktif, buzzer mengikuti sensor gas.", "");
    } else if (text == "/status") {
      sendStatus();
    } else if (text == "/start" || text == "/help") {
      sendMenu();
    } else {
      bot.sendMessage(CHAT_ID, "Perintah tidak dikenal. Kirim /help untuk daftar perintah.", "");
    }
  }
}

// Kirim semua notifikasi yang menumpuk dari sensorTask
void flushNotifications() {
  Notification item;
  while (xQueueReceive(notifyQueue, &item, 0) == pdTRUE) {
    bot.sendMessage(CHAT_ID, String(item.text), "");
  }
}

bool connectWifi() {
  Serial.println("[wifi] connecting...");
  WiFi.mode(WIFI_STA);

  // Daya pancar diturunkan dari 19.5 dBm (default) ke 11 dBm. Peak arus TX
  // berkurang cukup banyak, penting karena heater MQ-2 sudah menarik ~150 mA.
  // Kalau jarak ke router jauh dan sinyal jadi lemah, naikkan lagi bertahap.
  WiFi.setTxPower(WIFI_POWER_11dBm);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long startTime = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startTime < 15000) {
    vTaskDelay(pdMS_TO_TICKS(500));
  }

  bool connected = (WiFi.status() == WL_CONNECTED);
  setWifiConnected(connected);

  if (connected) {
    Serial.print("[wifi] connected, IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("[wifi] connect failed, will retry");
  }

  return connected;
}

// ---------- Task Telegram: core 0 ----------
void telegramTask(void *parameter) {
  client.setCACert(TELEGRAM_CERTIFICATE_ROOT);

  // Tunggu pemanasan sensor selesai dulu. Inrush heater MQ-2 paling besar di
  // detik-detik awal; kalau WiFi ikut menyala di saat yang sama, tegangan drop
  // dan brownout detector mereset board.
  while (getState().warmingUp) {
    vTaskDelay(pdMS_TO_TICKS(200));
  }

  bool greeted = false;
  unsigned long lastWifiRetry = 0;
  unsigned long lastPoll = 0;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      setWifiConnected(false);

      if (millis() - lastWifiRetry > WIFI_RETRY_INTERVAL_MS) {
        lastWifiRetry = millis();
        WiFi.disconnect();
        connectWifi();
      }

      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    setWifiConnected(true);

    if (!greeted) {
      greeted = true;
      bot.sendMessageWithReplyKeyboard(
        CHAT_ID, "Perangkat deteksi gas sudah online.", "", GAS_KEYBOARD, true);
    }

    // Notifikasi dulu supaya kejadian sensor tidak tertunda oleh polling
    flushNotifications();

    if (millis() - lastPoll > BOT_POLL_INTERVAL_MS) {
      lastPoll = millis();

      int messageCount = bot.getUpdates(bot.last_message_received + 1);
      while (messageCount) {
        handleNewMessages(messageCount);
        messageCount = bot.getUpdates(bot.last_message_received + 1);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void setup() {
  Serial.begin(115200);

  pinMode(MQ2_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);

  setBuzzer(false);
  digitalWrite(LED_PIN, LOW);

  stateMutex = xSemaphoreCreateMutex();
  notifyQueue = xQueueCreate(8, sizeof(Notification));

  if (stateMutex == NULL || notifyQueue == NULL) {
    Serial.println("Failed to create mutex/queue, halting");
    for (;;) delay(1000);
  }

  Serial.println("ESP32 MQ-2 Gas Detection System - Multicore + Telegram");

  // Sensor dan indikator di core 1, jaringan di core 0
  xTaskCreatePinnedToCore(sensorTask, "sensorTask", 2560, NULL, 3, NULL, 1);
  xTaskCreatePinnedToCore(statusTask, "statusTask", 1536, NULL, 1, NULL, 1);
  xTaskCreatePinnedToCore(telegramTask, "telegramTask", 12288, NULL, 2, NULL, 0);
}

void loop() {
  // Semua pekerjaan ada di task, loop dibiarkan idle
  vTaskDelay(pdMS_TO_TICKS(1000));
}
