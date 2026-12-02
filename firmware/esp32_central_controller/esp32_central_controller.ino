/* ==========================================================================
   Semáforo+ · Microcontrolador Central ESP32 ("Cerebro del Cruce")
   Proyecto: TECSUP (Arequipa) · ODS 11: Ciudades y Comunidades Sostenibles
   Hardware: NodeMCU ESP32 (38 pines / WROOM-32)
   Cruce: Av. Ejército × Calle Los Arces (Yanahuara / Cayma)
   
   Funcionalidades:
     - Control de 2 Semáforos físicos (SEM-01 N–S y SEM-02 E–O)
     - Algoritmo adaptativo con límites de seguridad (15s mín / 60s máx)
     - Conmutación inmediata ante vehículos de emergencia (onda verde)
     - Respaldo solar: Monitoreo de batería LiFePO4 vía ADC (Pin 34)
     - Operación 100% LOCAL AUTÓNOMA (Sigue operando aunque caiga internet)
     - Telemetría periódica hacia servidor Spring Boot
   ========================================================================== */

#include <WiFi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>

// ---------- CONFIGURACIÓN DE RED Y VERSIÓN ----------
const char* FIRMWARE_VERSION = "2.7.0-LCD-DUAL";
const char* DEVICE_TYPE      = "ESP32-CENTRAL";
const char* WIFI_SSID        = "S24";
const char* WIFI_PASSWORD    = "122344566";

// URL Base del servidor VPS (Conexión directa por puerto estándar HTTP 80)
const String SERVER_HOST     = "http://34.122.14.13"; 
const String SERVER_URL      = SERVER_HOST + "/api/v1/iot/esp32/telemetry";
const String OTA_BIN_URL     = SERVER_HOST + "/api/v1/iot/firmware/download/" + DEVICE_TYPE;

// ---------- CONFIGURACIÓN MQTT (ECLIPSE MOSQUITTO) ----------
const char* MQTT_HOST            = "34.122.14.13";
const int   MQTT_PORT            = 1883;
const char* MQTT_USER            = "joxquin";
const char* MQTT_PASS            = "Joxquin123";
const char* MQTT_CLIENT_ID       = "esp32-central-01";
const char* MQTT_TOPIC_TELEMETRY = "semaforoplus/node-01/central/telemetry";
const char* MQTT_TOPIC_COMMAND   = "semaforoplus/node-01/central/command";
const char* MQTT_TOPIC_STATUS    = "semaforoplus/node-01/central/status";
// El gateway publica aquí el estado de los carriles y lo detectado por el ML.
const char* MQTT_TOPIC_DISPLAY   = "semaforoplus/node-01/display/state";

WiFiClient espWifiClient;
PubSubClient mqttClient(espWifiClient);
unsigned long lastMqttReconnectAttempt = 0;

// ---------- CONFIGURACIÓN DE PANTALLAS LCD I2C ----------
// Bus I2C de alta estabilidad en GPIO 21 (SDA) y GPIO 22 (SCL) - Bus Oficial ESP32
#define I2C_SDA_PIN      21
#define I2C_SCL_PIN      22

// Objetos para ambos displays. La dirección real se detecta al arrancar
// escaneando el bus I2C (sirve para PCF8574 0x20-0x27 y PCF8574A 0x38-0x3F).
LiquidCrystal_I2C lcd1(0x27, 16, 2); // SEM-01 (Norte-Sur · Av. Ejército)
LiquidCrystal_I2C lcd2(0x3F, 16, 2); // SEM-02 (Este-Oeste · Calle Los Arces)

bool lcd1Available = false;
bool lcd2Available = false;
bool singleLcdMode = false; // Si solo se conecta 1 pantalla

// Si en el central solo está conectado el LCD del Este (el del Norte se queda
// en su propia ESP32-CAM), esa única pantalla debe mostrar el SEM-02.
// Ponlo en false si prefieres el modo split (ambos semáforos en una pantalla).
#define SINGLE_LCD_SHOWS_EAST true

// Detecciones del machine learning del carril Este (CAM-02), recibidas del
// gateway por el tópico display/state. Se muestran en el LCD del Este.
int cam2DetTotal = 0;
int cam2DetAutos = 0;
int cam2DetCombis = 0;
int cam2DetEmerg = 0;
unsigned long lastCam2DetAt = 0;
const unsigned long CAM_DET_TIMEOUT_MS = 15000;

// ---------- PINES DE LOS SEMÁFOROS FÍSICOS (Reordenados para liberar I2C 21 y 22) ----------
// Semáforo 01: Av. Ejército (Carril Principal Norte-Sur)
#define PIN_SEM1_RED     23
#define PIN_SEM1_YELLOW  19
#define PIN_SEM1_GREEN   18

// Semáforo 02: Calle Los Arces (Carril Secundario Este-Oeste)
#define PIN_SEM2_RED     5
#define PIN_SEM2_YELLOW  17
#define PIN_SEM2_GREEN   16

// Sensor ADC de Batería Solar (Divisor de voltaje 1/4)
#define PIN_BATTERY_ADC  34

// ---------- LÍMITES DE SEGURIDAD ESTRICTOS ----------
const int MIN_GREEN_SEC = 15; // Mínimo de tiempo verde para cruce peatonal
const int MAX_GREEN_SEC = 60; // Máximo de tiempo verde para evitar bloqueo
const int YELLOW_SEC    = 3;  // Tiempo ámbar / amarillo
const int ALL_RED_SEC   = 2;  // Despeje de seguridad todo rojo

// ---------- ESTADOS DEL SEMÁFORO ----------
enum LightColor { COLOR_RED, COLOR_YELLOW, COLOR_GREEN };

LightColor sem1Color = COLOR_GREEN;
LightColor sem2Color = COLOR_RED;

// Indica qué carril recibe el siguiente verde durante el "todo rojo".
// Sin esta bandera el estado (ROJO, ROJO) es ambiguo y el ciclo siempre
// volvía a dar verde a SEM-02, dejando a SEM-01 en rojo para siempre.
bool allRedBeforeSem2 = true;

int currentRemainingSec = 35;
int sem1GreenSecAllocated = 35;
int sem2GreenSecAllocated = 25;
int activeYellowSec = YELLOW_SEC;
int activeAllRedSec = ALL_RED_SEC;

String controlMode = "ADAPTATIVO";
bool emergencyActive = false;
unsigned long lastCycleTick = 0;
unsigned long lastTelemetrySent = 0;

// Seguimiento de la fase calculada por el servidor (ADAPTATIVO / FIJO).
// Si el servidor deja de enviar comandos por más de SERVER_PHASE_TIMEOUT_MS,
// el ESP32 retoma su ciclo local autónomo para no quedar bloqueado.
const unsigned long SERVER_PHASE_TIMEOUT_MS = 5000;
unsigned long lastServerPhaseAt = 0;
bool serverPhaseActive = false;
int serverSem1Remaining = -1;
int serverSem2Remaining = -1;

// Protección local de seguridad: nunca apagar un verde directo a rojo.
// Si el servidor ordena un cambio brusco, el ESP32 intercala ámbar y todo rojo.
bool safetyTransitionActive = false;
int safetyTransitionStep = 0;   // 1 = ámbar, 2 = todo rojo
unsigned long safetyTransitionAt = 0;
LightColor pendingSem1 = COLOR_RED;
LightColor pendingSem2 = COLOR_RED;

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n=============================================");
  Serial.println("  Semáforo+ · ESP32 Central Iniciando...");
  Serial.println("  TECSUP Arequipa · Av. Ejército × Los Arces");
  Serial.println("=============================================");

  // Configurar pines como salidas digitales
  pinMode(PIN_SEM1_RED, OUTPUT);
  pinMode(PIN_SEM1_YELLOW, OUTPUT);
  pinMode(PIN_SEM1_GREEN, OUTPUT);

  pinMode(PIN_SEM2_RED, OUTPUT);
  pinMode(PIN_SEM2_YELLOW, OUTPUT);
  pinMode(PIN_SEM2_GREEN, OUTPUT);

  pinMode(PIN_BATTERY_ADC, INPUT);

  // Inicialización de Pantallas LCD I2C (GPIO 21 SDA, GPIO 22 SCL a 100kHz)
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN, 100000);
  delay(150);

  // Escanear el bus I2C en los dos rangos de los backpacks LCD:
  //   PCF8574  -> 0x20..0x27 (habitual 0x27)
  //   PCF8574A -> 0x38..0x3F (habitual 0x3F)
  // Así el central funciona con el LCD del Este sin importar su dirección.
  uint8_t lcdAddrs[2] = {0, 0};
  uint8_t lcdCount = 0;
  for (uint8_t addr = 0x20; addr <= 0x27 && lcdCount < 2; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      lcdAddrs[lcdCount++] = addr;
    }
  }
  for (uint8_t addr = 0x38; addr <= 0x3F && lcdCount < 2; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      lcdAddrs[lcdCount++] = addr;
    }
  }

  if (lcdCount >= 1) {
    lcd1 = LiquidCrystal_I2C(lcdAddrs[0], 16, 2);
    lcd1Available = true;
    lcd1.init();
    delay(50);
    lcd1.backlight();
    lcd1.clear();
    Serial.printf("[LCD] Pantalla detectada en 0x%02X.\n", lcdAddrs[0]);
  }
  if (lcdCount >= 2) {
    lcd2 = LiquidCrystal_I2C(lcdAddrs[1], 16, 2);
    lcd2Available = true;
    lcd2.init();
    delay(50);
    lcd2.backlight();
    lcd2.clear();
    Serial.printf("[LCD] Pantalla detectada en 0x%02X.\n", lcdAddrs[1]);
  }

  if (lcd1Available && lcd2Available) {
    lcd1.setCursor(0, 0); lcd1.print("SEM 01 AV.EJERC.");
    lcd1.setCursor(0, 1); lcd1.print("Iniciando...");
    lcd2.setCursor(0, 0); lcd2.print("SEM 02 LOS ARCES");
    lcd2.setCursor(0, 1); lcd2.print("Iniciando...");
    Serial.println("[LCD] Modo Dual Activo: 2 pantallas conectadas.");
  } else if (lcd1Available || lcd2Available) {
    singleLcdMode = true;
    LiquidCrystal_I2C &onlyLcd = lcd1Available ? lcd1 : lcd2;
    onlyLcd.setCursor(0, 0);
    onlyLcd.print("Semaforo+ CENTRAL");
    onlyLcd.setCursor(0, 1);
    onlyLcd.print("Iniciando...");
    Serial.printf("[LCD] Solo 1 pantalla (0x%02X). Modo %s.\n",
                  lcd1Available ? lcdAddrs[0] : lcdAddrs[1],
                  SINGLE_LCD_SHOWS_EAST ? "Este (SEM-02)" : "Split");
  } else {
    Serial.println("[LCD] ATENCION: Ningun LCD respondio. Verifica SDA=21, SCL=22.");
  }

  // Estado inicial seguro: SEM-01 Verde, SEM-02 Rojo
  setLightState(1, COLOR_GREEN);
  setLightState(2, COLOR_RED);
  updateDisplays();

  // Conexión WiFi no bloqueante
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Conectando a WiFi ");
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 20) {
    delay(500);
    Serial.print(".");
    tries++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[WiFi] Conectado exitosamente.");
    Serial.print("[WiFi] IP Asignada: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[WiFi] Sin conexión a internet. OPERANDO EN MODO LOCAL 100% AUTÓNOMO.");
  }

  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(512);
}

void loop() {
  unsigned long now = millis();

  if (WiFi.status() == WL_CONNECTED) {
    if (!mqttClient.connected()) {
      if (now - lastMqttReconnectAttempt >= 5000) {
        lastMqttReconnectAttempt = now;
        ensureMqttConnected();
      }
    } else {
      mqttClient.loop();
    }
  }

  // Control local por segundo (100% independiente de internet)
  if (now - lastCycleTick >= 1000) {
    lastCycleTick = now;
    tickSafetyTransition();
    tickTrafficCycle();
    updateDisplays();
    if (mqttClient.connected()) {
      lastTelemetrySent = now;
      sendTelemetryToServer();
    }
  }

  // Respaldo HTTP cada 3 segundos si MQTT no está conectado
  if (!mqttClient.connected() && now - lastTelemetrySent >= 3000) {
    lastTelemetrySent = now;
    sendTelemetryToServer();
  }
}

// ==============================================================================
// RUTINA DE AUTO-ACTUALIZACIÓN INALÁMBRICA (HTTP OTA)
// ==============================================================================
void executeOTAUpdate() {
  Serial.println("\n[OTA] ¡Orden de actualización recibida desde la VPS!");
  Serial.println("[OTA] Descargando binario y actualizando vía WiFi...");

  // Modo seguro (todo rojo) durante la actualización
  setLightState(1, COLOR_RED);
  setLightState(2, COLOR_RED);

  WiFiClient client;
  httpUpdate.setLedPin(PIN_SEM1_YELLOW, LOW);
  t_httpUpdate_return ret = httpUpdate.update(client, OTA_BIN_URL);

  switch (ret) {
    case HTTP_UPDATE_FAILED:
      Serial.printf("[OTA] Error: (%d): %s\n", httpUpdate.getLastError(), httpUpdate.getLastErrorString().c_str());
      break;
    case HTTP_UPDATE_NO_UPDATES:
      Serial.println("[OTA] Sin actualizaciones pendientes.");
      break;
    case HTTP_UPDATE_OK:
      Serial.println("[OTA] ¡Actualización exitosa! Reiniciando ESP32...");
      break;
  }
}

// Funciones auxiliares para visualización en pantallas LCD
const char* colorToString(LightColor c) {
  switch (c) {
    case COLOR_GREEN:  return "VERDE";
    case COLOR_YELLOW: return "AMBAR";
    case COLOR_RED:    return "ROJO ";
    default:           return "DESC ";
  }
}

void updateDisplays() {
  char bufLine0[17];
  char bufLine1[17];

  // Si ambas pantallas están conectadas
  if (lcd1Available && lcd2Available) {
    // LCD 1: Semáforo Norte-Sur (Av. Ejército)
    if (emergencyActive) {
      snprintf(bufLine0, sizeof(bufLine0), "N-S: SOS ALERTA ");
      snprintf(bufLine1, sizeof(bufLine1), "ESTADO: %-5s %2ds", colorToString(sem1Color), currentRemainingSec);
    } else {
      snprintf(bufLine0, sizeof(bufLine0), "SEM 01 AV.EJERC.");
      snprintf(bufLine1, sizeof(bufLine1), "%-5s T:%3ds (%02d)", colorToString(sem1Color), currentRemainingSec, sem1GreenSecAllocated);
    }
    lcd1.setCursor(0, 0);
    lcd1.print(bufLine0);
    lcd1.setCursor(0, 1);
    lcd1.print(bufLine1);

    // LCD 2: Semáforo Este-Oeste (Calle Los Arces)
    if (emergencyActive) {
      snprintf(bufLine0, sizeof(bufLine0), "E-O: SOS ALERTA ");
      snprintf(bufLine1, sizeof(bufLine1), "ESTADO: %-5s %2ds", colorToString(sem2Color), currentRemainingSec);
    } else {
      snprintf(bufLine0, sizeof(bufLine0), "SEM 02 LOS ARCES");
      snprintf(bufLine1, sizeof(bufLine1), "%-5s T:%3ds (%02d)", colorToString(sem2Color), currentRemainingSec, sem2GreenSecAllocated);
    }
    lcd2.setCursor(0, 0);
    lcd2.print(bufLine0);
    lcd2.setCursor(0, 1);
    lcd2.print(bufLine1);
  }
  // Si solo hay una pantalla conectada
  else if (singleLcdMode) {
    LiquidCrystal_I2C &targetLcd = lcd1Available ? lcd1 : lcd2;
    if (emergencyActive) {
      snprintf(bufLine0, sizeof(bufLine0), "EMERGENCIA: S%d", sem1Color == COLOR_GREEN ? 1 : 2);
      snprintf(bufLine1, sizeof(bufLine1), "TIEMPO: %3d seg ", currentRemainingSec);
#if SINGLE_LCD_SHOWS_EAST
    } else {
      // LCD del Este en el central: mostrar lo detectado por el machine
      // learning de CAM-02, igual que hacía el LCD de la cámara.
      // Si el servidor está mandando la fase, usar su tiempo real del carril Este.
      int eastRemaining = currentRemainingSec;
      if (serverPhaseActive && (millis() - lastServerPhaseAt < SERVER_PHASE_TIMEOUT_MS)
          && serverSem2Remaining >= 0) {
        eastRemaining = serverSem2Remaining;
      }
      bool detFresh = (lastCam2DetAt > 0) && (millis() - lastCam2DetAt < CAM_DET_TIMEOUT_MS);
      if (detFresh && cam2DetEmerg > 0) {
        snprintf(bufLine0, sizeof(bufLine0), "E:SOS!!  T:%3ds ", eastRemaining);
        snprintf(bufLine1, sizeof(bufLine1), "ALERTA AMBULANC.");
      } else if (detFresh) {
        snprintf(bufLine0, sizeof(bufLine0), "E:%-5s  T:%3ds ", colorToString(sem2Color), eastRemaining);
        snprintf(bufLine1, sizeof(bufLine1), "Det:%2d A:%2d C:%2d", cam2DetTotal, cam2DetAutos, cam2DetCombis);
      } else {
        // Aún no llegan datos del ML: mostrar el estado del semáforo Este.
        snprintf(bufLine0, sizeof(bufLine0), "SEM 02 LOS ARCES");
        snprintf(bufLine1, sizeof(bufLine1), "%-5s T:%3ds (%02d)", colorToString(sem2Color), eastRemaining, sem2GreenSecAllocated);
      }
    }
#else
    } else {
      snprintf(bufLine0, sizeof(bufLine0), "S1(N):%-5s %3ds", colorToString(sem1Color), currentRemainingSec);
      snprintf(bufLine1, sizeof(bufLine1), "S2(E):%-5s %3ds", colorToString(sem2Color), currentRemainingSec);
    }
#endif
    targetLcd.setCursor(0, 0);
    targetLcd.print(bufLine0);
    targetLcd.setCursor(0, 1);
    targetLcd.print(bufLine1);
  }
}
void setLightState(int semNum, LightColor color) {
  if (semNum == 1) {
    digitalWrite(PIN_SEM1_RED,    color == COLOR_RED    ? HIGH : LOW);
    digitalWrite(PIN_SEM1_YELLOW, color == COLOR_YELLOW ? HIGH : LOW);
    digitalWrite(PIN_SEM1_GREEN,  color == COLOR_GREEN  ? HIGH : LOW);
    sem1Color = color;
  } else {
    digitalWrite(PIN_SEM2_RED,    color == COLOR_RED    ? HIGH : LOW);
    digitalWrite(PIN_SEM2_YELLOW, color == COLOR_YELLOW ? HIGH : LOW);
    digitalWrite(PIN_SEM2_GREEN,  color == COLOR_GREEN  ? HIGH : LOW);
    sem2Color = color;
  }
}

// Máquina de estados del ciclo semafórico adaptativo
void tickTrafficCycle() {
  if (controlMode == "MANUAL" && !emergencyActive) {
    return;
  }
  // La transición local de seguridad tiene prioridad sobre el ciclo.
  if (safetyTransitionActive) {
    return;
  }
  // Mientras el servidor envíe la fase, él manda la secuencia.
  if (serverPhaseActive && (millis() - lastServerPhaseAt < SERVER_PHASE_TIMEOUT_MS)) {
    return;
  }
  serverPhaseActive = false;
  currentRemainingSec--;

  if (currentRemainingSec <= 0) {
    // Transición de fases
    if (sem1Color == COLOR_GREEN) {
      setLightState(1, COLOR_YELLOW);
      currentRemainingSec = activeYellowSec;
      Serial.println("[ESP32] SEM-01 Amarillo.");
    } else if (sem1Color == COLOR_YELLOW) {
      setLightState(1, COLOR_RED);
      setLightState(2, COLOR_RED);
      allRedBeforeSem2 = true;   // el próximo verde es SEM-02
      currentRemainingSec = activeAllRedSec;
      Serial.println("[ESP32] Todo Rojo de Seguridad.");
    } else if (sem1Color == COLOR_RED && sem2Color == COLOR_RED) {
      if (allRedBeforeSem2) {
        setLightState(2, COLOR_GREEN);
        currentRemainingSec = sem2GreenSecAllocated;
        Serial.print("[ESP32] SEM-02 Verde (");
        Serial.print(sem2GreenSecAllocated);
        Serial.println("s)");
      } else {
        setLightState(1, COLOR_GREEN);
        currentRemainingSec = sem1GreenSecAllocated;
        Serial.print("[ESP32] SEM-01 Verde (");
        Serial.print(sem1GreenSecAllocated);
        Serial.println("s)");
      }
    } else if (sem2Color == COLOR_GREEN) {
      setLightState(2, COLOR_YELLOW);
      currentRemainingSec = activeYellowSec;
      Serial.println("[ESP32] SEM-02 Amarillo.");
    } else if (sem2Color == COLOR_YELLOW) {
      setLightState(2, COLOR_RED);
      setLightState(1, COLOR_RED);
      allRedBeforeSem2 = false;  // el próximo verde es SEM-01
      currentRemainingSec = activeAllRedSec;
      Serial.println("[ESP32] Todo Rojo de Seguridad.");
    } else {
      setLightState(1, COLOR_GREEN);
      currentRemainingSec = sem1GreenSecAllocated;
      Serial.print("[ESP32] SEM-01 Verde (");
      Serial.print(sem1GreenSecAllocated);
      Serial.println("s)");
    }
  }
}

// Lectura de voltaje de la batería solar LiFePO4
float readBatteryVoltage() {
  int raw = analogRead(PIN_BATTERY_ADC);
  // Calibración típica con divisor 100k/33k (factor aprox 4.03)
  float voltage = (raw / 4095.0) * 3.3 * 4.03;
  if (voltage < 5.0) voltage = 13.6; // Si no hay divisor físico conectado, simular voltaje nominal
  return voltage;
}

int calculateBatteryPercent(float v) {
  // Batería LiFePO4 12V: 13.6V = 100%, 12.8V = 50%, 12.0V = 10%
  if (v >= 13.6) return 100;
  if (v <= 11.5) return 0;
  return (int)(((v - 11.5) / (13.6 - 11.5)) * 100);
}

int extractJsonInt(const String& json, const String& key) {
  String pattern = "\"" + key + "\":";
  int start = json.indexOf(pattern);
  if (start < 0) return -1;
  start += pattern.length();
  int end = start;
  while (end < (int)json.length() && (isDigit(json[end]) || json[end] == '-')) {
    end++;
  }
  if (end == start) return -1;
  return json.substring(start, end).toInt();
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

LightColor parseColor(const String& s, LightColor fallback) {
  if (s == "GREEN") return COLOR_GREEN;
  if (s == "YELLOW") return COLOR_YELLOW;
  if (s == "RED") return COLOR_RED;
  return fallback;
}

// Detecta si la orden del servidor intenta un cambio inseguro (por ejemplo
// verde -> rojo directo, o verde mientras el otro carril sigue en verde).
// Si es así, inicia una transición local: ámbar -> todo rojo -> estado pedido.
bool startSafetyTransitionIfNeeded(LightColor d1, LightColor d2) {
  bool sem1Green = (sem1Color == COLOR_GREEN);
  bool sem2Green = (sem2Color == COLOR_GREEN);
  bool sem1Yellow = (sem1Color == COLOR_YELLOW);
  bool sem2Yellow = (sem2Color == COLOR_YELLOW);

  bool green1ToRed = sem1Green && d1 == COLOR_RED;
  bool green2ToRed = sem2Green && d2 == COLOR_RED;

  bool wantGreen1 = (d1 == COLOR_GREEN);
  bool wantGreen2 = (d2 == COLOR_GREEN);
  bool conflict1 = wantGreen1 && (sem2Green || sem2Yellow) && !sem1Green;
  bool conflict2 = wantGreen2 && (sem1Green || sem1Yellow) && !sem2Green;

  if (!(green1ToRed || green2ToRed || conflict1 || conflict2)) {
    return false;
  }

  // Apagar primero con ámbar el/los carril(es) que están en verde.
  if (sem1Green) setLightState(1, COLOR_YELLOW);
  if (sem2Green) setLightState(2, COLOR_YELLOW);

  pendingSem1 = d1;
  pendingSem2 = d2;
  safetyTransitionStep = 1;
  safetyTransitionAt = millis();
  safetyTransitionActive = true;
  Serial.println("[SEGURIDAD] Cambio inseguro detectado: ambar -> todo rojo.");
  return true;
}

void tickSafetyTransition() {
  if (!safetyTransitionActive) return;

  unsigned long elapsed = millis() - safetyTransitionAt;
  int elapsedSec = (int)(elapsed / 1000UL);

  if (safetyTransitionStep == 1) {
    currentRemainingSec = activeYellowSec - elapsedSec;
    if (currentRemainingSec < 0) currentRemainingSec = 0;
    if (elapsed >= (unsigned long)activeYellowSec * 1000UL) {
      setLightState(1, COLOR_RED);
      setLightState(2, COLOR_RED);
      safetyTransitionStep = 2;
      safetyTransitionAt = millis();
      Serial.println("[SEGURIDAD] Todo rojo.");
    }
  } else if (safetyTransitionStep == 2) {
    currentRemainingSec = activeAllRedSec - elapsedSec;
    if (currentRemainingSec < 0) currentRemainingSec = 0;
    if (elapsed >= (unsigned long)activeAllRedSec * 1000UL) {
      setLightState(1, pendingSem1);
      setLightState(2, pendingSem2);
      safetyTransitionActive = false;
      safetyTransitionStep = 0;
      Serial.println("[SEGURIDAD] Transicion completada.");
    }
  }
}

// Aplica la fase calculada por el servidor y mantiene coherente el estado local
// (colores, tiempos y próximo carril) para que el fallback autónomo continúe
// sin saltos si se pierde la conexión.
void applyServerPhase(const String& msg) {
  String s1Str = extractJsonString(msg, "sem1State");
  String s2Str = extractJsonString(msg, "sem2State");
  if (s1Str.length() == 0 || s2Str.length() == 0) {
    return;
  }

  LightColor d1 = parseColor(s1Str, sem1Color);
  LightColor d2 = parseColor(s2Str, sem2Color);

  int r1 = extractJsonInt(msg, "sem1Remaining");
  int r2 = extractJsonInt(msg, "sem2Remaining");
  serverSem1Remaining = r1;
  serverSem2Remaining = r2;

  // Si ya hay una transición de seguridad en curso, solo actualizamos el
  // destino; los colores los maneja tickSafetyTransition().
  if (safetyTransitionActive) {
    pendingSem1 = d1;
    pendingSem2 = d2;
    return;
  }

  // Si el servidor pide un cambio inseguro, intercalar ámbar + todo rojo.
  if (startSafetyTransitionIfNeeded(d1, d2)) {
    return;
  }

  setLightState(1, d1);
  setLightState(2, d2);

  if (sem1Color == COLOR_GREEN || sem1Color == COLOR_YELLOW) {
    if (r1 >= 0) currentRemainingSec = r1;
    allRedBeforeSem2 = true;   // después de SEM-01 viene SEM-02
  } else if (sem2Color == COLOR_GREEN || sem2Color == COLOR_YELLOW) {
    if (r2 >= 0) currentRemainingSec = r2;
    allRedBeforeSem2 = false;  // después de SEM-02 viene SEM-01
  } else if (r1 >= 0 && r2 >= 0) {
    // Todo rojo: el menor tiempo restante corresponde al despeje actual.
    if (r1 <= r2) {
      currentRemainingSec = r1;
      allRedBeforeSem2 = false;
    } else {
      currentRemainingSec = r2;
      allRedBeforeSem2 = true;
    }
  }
}

void mqttCallback(char* topic, byte* payload, unsigned int length) {
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) {
    msg += (char)payload[i];
  }

  // El tópico display/state trae lo detectado por el machine learning.
  // No es un comando de fase: solo actualizamos los datos del LCD del Este.
  if (String(topic) == MQTT_TOPIC_DISPLAY) {
    int t = extractJsonInt(msg, "cam2Total");
    int a = extractJsonInt(msg, "cam2Autos");
    int c = extractJsonInt(msg, "cam2Combis");
    int e = extractJsonInt(msg, "cam2Emergency");
    if (t >= 0) cam2DetTotal = t;
    if (a >= 0) cam2DetAutos = a;
    if (c >= 0) cam2DetCombis = c;
    if (e >= 0) cam2DetEmerg = e;
    lastCam2DetAt = millis();
    updateDisplays();
    return;
  }

  Serial.printf("[MQTT] Comando recibido en %s: %s\n", topic, msg.c_str());

  if (msg.indexOf("\"otaUpdate\":true") >= 0) {
    executeOTAUpdate();
    return;
  }

  // Cualquier comando válido mantiene activo el seguimiento del servidor.
  serverPhaseActive = true;
  lastServerPhaseAt = millis();

  String newMode = extractJsonString(msg, "mode");
  String prevMode = controlMode;
  if (newMode == "MANUAL" || newMode == "FIJO" || newMode == "ADAPTATIVO") {
    controlMode = newMode;
  }

  int minAllowed = (controlMode == "ADAPTATIVO") ? MIN_GREEN_SEC : 5;
  int maxAllowed = (controlMode == "ADAPTATIVO") ? MAX_GREEN_SEC : 120;

  int s1Alloc = extractJsonInt(msg, "sem1AllocatedSeconds");
  if (s1Alloc >= minAllowed && s1Alloc <= maxAllowed) {
    sem1GreenSecAllocated = s1Alloc;
  }
  int s2Alloc = extractJsonInt(msg, "sem2AllocatedSeconds");
  if (s2Alloc >= minAllowed && s2Alloc <= maxAllowed) {
    sem2GreenSecAllocated = s2Alloc;
  }

  if (controlMode == "ADAPTATIVO") {
    activeYellowSec = YELLOW_SEC;
    activeAllRedSec = ALL_RED_SEC;
  } else {
    int ySec = extractJsonInt(msg, "yellowSeconds");
    if (ySec >= 1 && ySec <= 30) {
      activeYellowSec = ySec;
    }
    int rSec = extractJsonInt(msg, "allRedSeconds");
    if (rSec >= 1 && rSec <= 30) {
      activeAllRedSec = rSec;
    }
  }

  if (msg.indexOf("\"emergencyActive\":true") >= 0) {
    emergencyActive = true;
    safetyTransitionActive = false;
    safetyTransitionStep = 0;
    int pLane = extractJsonInt(msg, "priorityLane");
    if (pLane == 2) {
      setLightState(1, COLOR_RED);
      setLightState(2, COLOR_GREEN);
    } else {
      setLightState(1, COLOR_GREEN);
      setLightState(2, COLOR_RED);
    }
    currentRemainingSec = 45;
    Serial.println("[MQTT] Prioridad de emergencia ACTIVADA.");
  } else {
    if (msg.indexOf("\"emergencyActive\":false") >= 0 && emergencyActive) {
      emergencyActive = false;
      Serial.println("[MQTT] Prioridad de emergencia desactivada.");
    }

    if (controlMode == "MANUAL") {
      safetyTransitionActive = false;
      safetyTransitionStep = 0;
      String s1Str = extractJsonString(msg, "sem1State");
      String s2Str = extractJsonString(msg, "sem2State");
      setLightState(1, parseColor(s1Str, sem1Color));
      setLightState(2, parseColor(s2Str, sem2Color));
      currentRemainingSec = sem1GreenSecAllocated;
      updateDisplays();
      sendTelemetryToServer();
    } else {
      // ADAPTATIVO / FIJO: el servidor decide la fase y el ESP32 la ejecuta.
      if (prevMode == "MANUAL") {
        // Al salir de modo manual, partir de un estado seguro antes de aplicar
        // la fase que envía el servidor.
        setLightState(1, COLOR_GREEN);
        setLightState(2, COLOR_RED);
        currentRemainingSec = sem1GreenSecAllocated;
      }
      applyServerPhase(msg);
      updateDisplays();
    }
  }
}

bool ensureMqttConnected() {
  if (mqttClient.connected()) return true;
  Serial.print("[MQTT] Conectando a Mosquitto...");
  if (mqttClient.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASS, MQTT_TOPIC_STATUS, 1, true, "offline")) {
    Serial.println(" conectado.");
    mqttClient.publish(MQTT_TOPIC_STATUS, "online", true);
    mqttClient.subscribe(MQTT_TOPIC_COMMAND, 1);
    mqttClient.subscribe(MQTT_TOPIC_DISPLAY, 0);
    return true;
  }
  Serial.printf(" fallo (rc=%d).\n", mqttClient.state());
  return false;
}

// Envío de telemetría JSON vía MQTT (con respaldo HTTP si Mosquitto no está conectado)
void sendTelemetryToServer() {
  if (WiFi.status() != WL_CONNECTED) return;

  float v = readBatteryVoltage();
  int pct = calculateBatteryPercent(v);

  int sem1Rem = currentRemainingSec;
  int sem2Rem = currentRemainingSec;
  bool followingServer = serverPhaseActive && (millis() - lastServerPhaseAt < SERVER_PHASE_TIMEOUT_MS) && !safetyTransitionActive;
  if (followingServer && serverSem1Remaining >= 0 && serverSem2Remaining >= 0) {
    // El servidor ya calculó los tiempos restantes exactos de cada carril.
    sem1Rem = serverSem1Remaining;
    sem2Rem = serverSem2Remaining;
  } else if (controlMode == "MANUAL" && !emergencyActive) {
    sem1Rem = (sem1Color == COLOR_YELLOW) ? activeYellowSec : (sem1Color == COLOR_RED ? activeAllRedSec : sem1GreenSecAllocated);
    sem2Rem = (sem2Color == COLOR_YELLOW) ? activeYellowSec : (sem2Color == COLOR_RED ? activeAllRedSec : sem2GreenSecAllocated);
  } else if (sem1Color == COLOR_GREEN) {
    sem2Rem = currentRemainingSec + activeYellowSec + activeAllRedSec;
  } else if (sem1Color == COLOR_YELLOW) {
    sem2Rem = currentRemainingSec + activeAllRedSec;
  } else if (sem2Color == COLOR_GREEN) {
    sem1Rem = currentRemainingSec + activeYellowSec + activeAllRedSec;
  } else if (sem2Color == COLOR_YELLOW) {
    sem1Rem = currentRemainingSec + activeAllRedSec;
  }

  String payload = "{";
  payload += "\"deviceId\":\"ESP32-CENTRAL-01\",";
  payload += "\"nodeCode\":\"NODE-01\",";
  payload += "\"sem1State\":\"" + String(sem1Color == COLOR_GREEN ? "GREEN" : sem1Color == COLOR_YELLOW ? "YELLOW" : "RED") + "\",";
  payload += "\"sem2State\":\"" + String(sem2Color == COLOR_GREEN ? "GREEN" : sem2Color == COLOR_YELLOW ? "YELLOW" : "RED") + "\",";
  payload += "\"sem1Remaining\":" + String(sem1Rem) + ",";
  payload += "\"sem2Remaining\":" + String(sem2Rem) + ",";
  payload += "\"remainingSeconds\":" + String(currentRemainingSec) + ",";
  payload += "\"sem1AllocatedSeconds\":" + String(sem1GreenSecAllocated) + ",";
  payload += "\"sem2AllocatedSeconds\":" + String(sem2GreenSecAllocated) + ",";
  payload += "\"batteryVoltage\":" + String(v, 2) + ",";
  payload += "\"batteryPercent\":" + String(pct) + ",";
  payload += "\"powerSource\":\"HÍBRIDO (Solar LiFePO4)\",";
  payload += "\"emergencyActive\":" + String(emergencyActive ? "true" : "false") + ",";
  payload += "\"firmwareVersion\":\"" + String(FIRMWARE_VERSION) + "\"";
  payload += "}";

  if (mqttClient.connected()) {
    if (mqttClient.publish(MQTT_TOPIC_TELEMETRY, payload.c_str())) {
      return;
    }
  }

  HTTPClient http;
  http.begin(SERVER_URL);
  http.addHeader("Content-Type", "application/json");
  int httpCode = http.POST(payload);
  if (httpCode > 0) {
    String response = http.getString();
    if (response.indexOf("\"updateAvailable\":true") >= 0) {
      executeOTAUpdate();
    }
  } else {
    Serial.printf("[HTTP] Error enviando telemetría: %s\n", http.errorToString(httpCode).c_str());
  }
  http.end();
}
