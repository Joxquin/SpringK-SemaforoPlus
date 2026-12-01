/* ==========================================================================
   Semáforo+ · ESP32-CAM 01 (Poste Norte · Av. Ejército)
   Proyecto: TECSUP (Arequipa) · ODS 11: Ciudades y Comunidades Sostenibles
   Hardware: Módulo AI-Thinker ESP32-CAM (Sensor OV2640 + 4MB PSRAM)
   Pantalla: LCD 16x2 CON I2C (SDA -> GPIO 14, SCL -> GPIO 15, Dir 0x27/0x3F)
   
   Streaming: Protocolo UDP Ultra-Baja Latencia (Calibrado de Fábrica)
   Destino:   34.122.14.13:5005 (VPS Cloud)
   Display:   Suscrito a MQTT telemetría y tiempo de semáforo
   ========================================================================== */

#include <Arduino.h>
#include "esp_camera.h"
#include <WiFi.h>
#include <WiFiUdp.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ===========================
// Select camera model in board_config.h
// ===========================
#include "board_config.h"

// ---------- CONFIGURACIÓN DE RED Y DESTINO ----------
const char* FIRMWARE_VERSION = "2.7.0-FULL";
const char* DEVICE_TYPE      = "ESP32-CAM-NORTE";
const char* CAM_ID_STR       = "CAM-01"; // Exactamente 6 caracteres para el backend
const char* ssid             = "S24";
const char* password         = "122344566";

// Destino UDP (VPS Cloud)
const char* UDP_HOST         = "34.122.14.13";
const int   UDP_PORT         = 5005;

// ---------- CONFIGURACIÓN MQTT (DISPLAY / TELEMETRÍA) ----------
const char* MQTT_HOST          = "34.122.14.13";
const int   MQTT_PORT          = 1883;
const char* MQTT_USER          = "joxquin";
const char* MQTT_PASS          = "Joxquin123";
const char* MQTT_CLIENT_ID     = "esp32-cam-norte";
const char* MQTT_TOPIC_DISPLAY = "semaforoplus/node-01/display/state";
const char* MQTT_TOPIC_LOGS    = "semaforoplus/cam-01/logs";

WiFiClient mqttWifiClient;
PubSubClient mqttClient(mqttWifiClient);
unsigned long lastMqttReconnectAttempt = 0;

void logRemote(const String& msg) {
  Serial.println(msg);
  if (mqttClient.connected()) {
    mqttClient.publish(MQTT_TOPIC_LOGS, msg.c_str());
  }
}

// ---------- CONFIGURACIÓN LCD 16x2 I2C (GPIO 14 y 15) ----------
#define LCD_I2C_SDA   14
#define LCD_I2C_SCL   15
#define LCD_I2C_ADDR  0x27
LiquidCrystal_I2C lcd(LCD_I2C_ADDR, 16, 2);
bool lcdAvailable = false;

// Instancia UDP
WiFiUDP udp;
uint16_t currentFrameId = 0;
unsigned long lastUdpFrameTime = 0;
const unsigned long UDP_FRAME_INTERVAL_MS = 1000; // 1 FPS para reducir amperaje y evitar sobrecarga

void startCameraServer();
void setupLedFlash();

// Envío de fotograma JPEG fragmentado por datagramas UDP (MTU de 1024 bytes)
void sendFrameUDP(camera_fb_t * fb) {
  if (WiFi.status() != WL_CONNECTED || fb == NULL) return;

  const int CHUNK_SIZE = 1024;
  int totalBytes = fb->len;
  int totalParts = (totalBytes + CHUNK_SIZE - 1) / CHUNK_SIZE;
  if (totalParts > 255) return;

  currentFrameId++;

  for (int part = 0; part < totalParts; part++) {
    int offset = part * CHUNK_SIZE;
    int thisChunkLen = min(CHUNK_SIZE, totalBytes - offset);

    udp.beginPacket(UDP_HOST, UDP_PORT);

    // Cabecera binaria de 12 bytes
    udp.write((const uint8_t*)CAM_ID_STR, 6);
    udp.write((uint8_t)((currentFrameId >> 8) & 0xFF));
    udp.write((uint8_t)(currentFrameId & 0xFF));
    udp.write((uint8_t)part);
    udp.write((uint8_t)totalParts);
    udp.write((uint8_t)((thisChunkLen >> 8) & 0xFF));
    udp.write((uint8_t)(thisChunkLen & 0xFF));

    // Datos binarios JPEG del chunk
    udp.write(fb->buf + offset, thisChunkLen);
    udp.endPacket();
    delay(1);
  }
}

String extractJsonString(const String& json, const String& key) {
  String pattern = "\"" + key + "\":\"";
  int start = json.indexOf(pattern);
  if (start < 0) return "";
  start += pattern.length();
  int end = json.indexOf("\"", start);
  if (end < 0) return "";
  return json.substring(start, end);
}

int extractJsonInt(const String& json, const String& key) {
  String pattern = "\"" + key + "\":";
  int start = json.indexOf(pattern);
  if (start < 0) return 0;
  start += pattern.length();
  int end = start;
  while (end < (int)json.length() && (isDigit(json[end]) || json[end] == '-')) {
    end++;
  }
  if (end == start) return 0;
  return json.substring(start, end).toInt();
}

String translateState(const String& st) {
  if (st == "GREEN")  return "VERDE";
  if (st == "YELLOW") return "AMBAR";
  if (st == "RED")    return "ROJO ";
  return st.length() > 5 ? st.substring(0, 5) : st;
}

void updateLcdDisplay(const String& state, int remainingSec, int totalDet, int autos, int combis, int emerg) {
  if (!lcdAvailable) return;
  char line0[17];
  char line1[17];
  if (emerg > 0) {
    snprintf(line0, sizeof(line0), "N:SOS!!  T:%3ds ", remainingSec);
    snprintf(line1, sizeof(line1), "ALERTA AMBULANC.");
  } else {
    snprintf(line0, sizeof(line0), "N:%-5s  T:%3ds ", translateState(state).c_str(), remainingSec);
    snprintf(line1, sizeof(line1), "Det:%2d A:%2d C:%2d", totalDet, autos, combis);
  }
  lcd.setCursor(0, 0);
  lcd.print(line0);
  lcd.setCursor(0, 1);
  lcd.print(line1);
}

void applyDisplayJson(const String& json) {
  String laneState = extractJsonString(json, "lane1State");
  int remaining    = (json.indexOf("\"sem1Remaining\"") >= 0)
                     ? extractJsonInt(json, "sem1Remaining")
                     : extractJsonInt(json, "remainingSeconds");
  int camTotal     = extractJsonInt(json, "cam1Total");
  int camAutos     = extractJsonInt(json, "cam1Autos");
  int camCombis    = extractJsonInt(json, "cam1Combis");
  int camEmerg     = extractJsonInt(json, "cam1Emergency");

  if (laneState.length() > 0) {
    updateLcdDisplay(laneState, remaining, camTotal, camAutos, camCombis, camEmerg);
  }
}

void mqttDisplayCallback(char* topic, byte* payload, unsigned int length) {
  String json;
  json.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    json += (char)payload[i];
  }
  applyDisplayJson(json);
}

void ensureMqttConnected() {
  if (mqttClient.connected()) return;
  if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS)) {
    mqttClient.subscribe(MQTT_TOPIC_DISPLAY);
    Serial.println("[CAM-01] MQTT conectado y suscrito a display/state.");
  }
}

void setup() {
  // Desactivar Brownout detector para evitar reseteos por picos de corriente
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  Serial.begin(115200);
  Serial.setDebugOutput(true);
  Serial.println();
  Serial.println("[CAM-01] Iniciando firmware completo...");

  // Configuración de la cámara
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 16000000;
  config.frame_size = FRAMESIZE_UXGA;
  config.pixel_format = PIXFORMAT_JPEG;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.jpeg_quality = 12;
  config.fb_count = 1;
  config.jpeg_buffer_size = 0;

  if (config.pixel_format == PIXFORMAT_JPEG) {
    if (psramFound()) {
      config.jpeg_quality = 10;
      config.fb_count = 2;
      config.grab_mode = CAMERA_GRAB_LATEST;
    } else {
      config.frame_size = FRAMESIZE_SVGA;
      config.fb_location = CAMERA_FB_IN_DRAM;
    }
  }

  // Inicializar cámara
  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed with error 0x%x\n", err);
    return;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s != NULL) {
    if (s->id.PID == OV3660_PID) {
      s->set_vflip(s, 1);
      s->set_brightness(s, 1);
      s->set_saturation(s, -2);
    }
    s->set_framesize(s, FRAMESIZE_QVGA); // 320x240 óptimo para ML y Web
    s->set_vflip(s, 1);
    s->set_hmirror(s, 0);
  }

#if defined(LED_GPIO_NUM)
  setupLedFlash();
#endif

  // ---------- INICIALIZACIÓN ROBUSTA DE I2C/LCD (SDA=14, SCL=15) ----------
  // Paso 1: Rutina de desbloqueo de bus I2C (I2C Bus Clear)
  // Durante el arranque, GPIO 15 genera pulsos que pueden dejar colgado al PCF8574
  pinMode(LCD_I2C_SDA, INPUT_PULLUP);
  pinMode(LCD_I2C_SCL, OUTPUT);
  for (int i = 0; i < 16; i++) {
    digitalWrite(LCD_I2C_SCL, LOW);
    delayMicroseconds(10);
    digitalWrite(LCD_I2C_SCL, HIGH);
    delayMicroseconds(10);
  }

  // Paso 2: Iniciar Wire a 50kHz (ultra-tolerante a protoboards)
  Wire.begin(LCD_I2C_SDA, LCD_I2C_SCL, 50000);
  delay(100);

  // Paso 3: Reintentos con detección de dirección (0x27 o 0x3F)
  uint8_t addrs[] = {LCD_I2C_ADDR, 0x3F};
  for (int attempt = 1; attempt <= 6 && !lcdAvailable; attempt++) {
    for (uint8_t a = 0; a < 2; a++) {
      Wire.beginTransmission(addrs[a]);
      if (Wire.endTransmission() == 0) {
        lcdAvailable = true;
        lcd = LiquidCrystal_I2C(addrs[a], 16, 2);
        lcd.init();
        delay(50);
        lcd.backlight();
        lcd.clear();
        lcd.setCursor(0, 0);
        lcd.print("Semaforo+ NORTE ");
        lcd.setCursor(0, 1);
        lcd.print("Conectando WiFi ");
        Serial.printf("[CAM-01] LCD detectado e inicializado en 0x%02X (intento %d).\n", addrs[a], attempt);
        break;
      }
    }
    if (!lcdAvailable) {
      delay(50);
    }
  }

  if (!lcdAvailable) {
    Serial.println("[CAM-01] LCD no detectado tras 6 intentos (modo sin LCD). Verifica conexiones SDA=14, SCL=15.");
  }

  // Conexión WiFi (optimizada para menor amperaje)
  setCpuFrequencyMhz(80);
  WiFi.begin(ssid, password);
  WiFi.setTxPower(WIFI_POWER_15dBm);
  WiFi.setSleep(false);

  Serial.print("WiFi connecting");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("");
  Serial.println("WiFi connected");

  // Configurar OTA con feedback en LCD
  ArduinoOTA.setHostname("esp32-cam-norte");
  ArduinoOTA.onStart([]() {
    if (lcdAvailable) {
      lcd.clear();
      lcd.setCursor(0, 0);
      lcd.print("OTA Actualizando");
      lcd.setCursor(0, 1);
      lcd.print("Progreso: 0%    ");
    }
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    if (lcdAvailable && total > 0) {
      unsigned int pct = (progress * 100) / total;
      lcd.setCursor(0, 1);
      lcd.printf("Progreso: %3u%%  ", pct);
    }
  });
  ArduinoOTA.onEnd([]() {
    if (lcdAvailable) {
      lcd.setCursor(0, 1);
      lcd.print("OTA Completo!   ");
    }
  });
  ArduinoOTA.onError([](ota_error_t error) {
    if (lcdAvailable) {
      lcd.setCursor(0, 1);
      lcd.printf("OTA Error: %u    ", error);
    }
  });
  ArduinoOTA.begin();
  Serial.println("[CAM-01] OTA habilitado (esp32-cam-norte)");

  // Iniciar servidor web oficial local
  startCameraServer();
  Serial.print("Camera Ready! Use 'http://");
  Serial.print(WiFi.localIP());
  Serial.println("' to connect");

  if (lcdAvailable) {
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print(WiFi.localIP().toString());
    lcd.setCursor(0, 1);
    lcd.print("1FPS | OTA Listo");
    delay(1500);
  }

  // Iniciar socket UDP
  udp.begin(UDP_PORT);
  Serial.printf("[CAM-01] Streaming UDP activo hacia %s:%d\n", UDP_HOST, UDP_PORT);

  // Iniciar cliente MQTT
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setCallback(mqttDisplayCallback);
  mqttClient.setBufferSize(512);
  mqttClient.setSocketTimeout(2);
  ensureMqttConnected();
  logRemote("[CAM-01] Online IP=" + WiFi.localIP().toString() + " RSSI=" + String(WiFi.RSSI()) + "dBm 1FPS OTA=ON");

  if (lcdAvailable) {
    lcd.setCursor(0, 1);
    lcd.print("Online: Conectad");
  }
}

void loop() {
  if (WiFi.status() == WL_CONNECTED) {
    ArduinoOTA.handle();

    unsigned long now = millis();
    if (now - lastUdpFrameTime >= UDP_FRAME_INTERVAL_MS) {
      lastUdpFrameTime = now;
      camera_fb_t *fb = esp_camera_fb_get();
      if (fb) {
        sendFrameUDP(fb);
        esp_camera_fb_return(fb);
      }
    }

    if (!mqttClient.connected()) {
      if (now - lastMqttReconnectAttempt >= 5000) {
        lastMqttReconnectAttempt = now;
        ensureMqttConnected();
  logRemote("[CAM-01] Online IP=" + WiFi.localIP().toString() + " RSSI=" + String(WiFi.RSSI()) + "dBm 1FPS OTA=ON");
      }
    } else {
      mqttClient.loop();
    }
  }
  delay(5);
}
