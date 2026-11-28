#include <Arduino.h>
#include <ArduinoJson.h>
#include <max6675.h>
#include <math.h>
#include <string.h>

// ============================================================
// POWERGuard 5B - CONTROL HIBRIDO: CALENTAMIENTO + PID
//
// Etapa 1: BOOST, demanda 100% hasta SP - 1.5 C.
// Etapa 2: PID, regulacion por ventanas de 10 segundos.
//
// Compatible con FastAPI / React y protocolo PGCTRL1.
//
// ADVERTENCIA:
// GPIO18 puede activar la etapa de potencia de 120 V.
// Se requiere corte termico independiente, protecciones
// electricas y desconexion fisica de emergencia.
// ============================================================


// ------------------------------------------------------------
// 1. CONEXIONES
// ------------------------------------------------------------

constexpr uint8_t PIN_SO = 19;
constexpr uint8_t PIN_CS = 5;
constexpr uint8_t PIN_CLK = 22;
constexpr uint8_t PIN_CONTROL = 18;
constexpr float HYSTERESIS_C = 2.0f;

bool heatingAllowed = true;

MAX6675 sensor(
  PIN_CLK,
  PIN_CS,
  PIN_SO
);


// ------------------------------------------------------------
// 2. TIEMPOS
// ------------------------------------------------------------

constexpr unsigned long SAMPLE_MS = 1000UL;
constexpr unsigned long WINDOW_MS = 10000UL;

constexpr unsigned long MANUAL_MAX_MS = 2000UL;
constexpr unsigned long SENSOR_STALE_MS = 3000UL;


// ------------------------------------------------------------
// 3. LIMITES DE TEMPERATURA
// ------------------------------------------------------------

constexpr float SP_MIN = 20.0f;
constexpr float SP_MAX = 100.0f;

constexpr float TEMP_MIN = 10.0f;
constexpr float TEMP_MAX = 150.0f;

// Limite absoluto de software, no proteccion independiente.
constexpr float TEMP_FAULT = 69.0f;


// ------------------------------------------------------------
// 4. CONTROL HIBRIDO
// ------------------------------------------------------------

// Al llegar a SP - 1.5 C, pasar de BOOST a PID.
constexpr float PID_ENTRY_BELOW_SP = 1.5f;

// Si cae mas de 2 C bajo SP, volver a BOOST.
// La diferencia evita cambios constantes por ruido.
constexpr float BOOST_RETURN_BELOW_SP = 2.0f;

// No solicitar calentamiento al superar SP + 1.5 C.
constexpr float STOP_ABOVE_SP = 1.5f;


// ------------------------------------------------------------
// 5. PID - VALORES EXPERIMENTALES
// ------------------------------------------------------------

constexpr float KP = 3.0f;

// Se aumenta la accion integral respecto a la version previa.
// Todavia requiere calibracion experimental.
constexpr float KI = 0.08f;

constexpr float KD = 8.0f;

constexpr float TEMP_ALPHA = 0.35f;
constexpr float SLOPE_ALPHA = 0.30f;

// Demanda inicial al cambiar BOOST -> PID.
// Valor provisional para evitar pasar bruscamente
// de 100% a aproximadamente 5%.
constexpr float PID_ENTRY_OUTPUT = 65.0f;


// ------------------------------------------------------------
// 6. LIMITES DEL CALENTAMIENTO CONTINUO
// ------------------------------------------------------------

// Verificar que la temperatura progrese cada 5 minutos.
constexpr unsigned long BOOST_PROGRESS_MS = 300000UL;

// Aumento minimo exigido en cada intervalo de progreso.
constexpr float BOOST_MIN_RISE_C = 0.75f;

// Tiempo maximo de una fase BOOST.
constexpr unsigned long BOOST_MAX_MS = 2700000UL;

// Conservar el comportamiento de salida del firmware previo.
// Usar solo con protecciones fisicas independientes.
constexpr bool BENCH_OUTPUT_ENABLED = true;


// ------------------------------------------------------------
// 7. ESTADOS
// ------------------------------------------------------------

enum Mode {
  AUTO_MODE,
  MANUAL_MODE
};

enum AutoPhase {
  BOOST_PHASE,
  PID_PHASE
};

Mode mode = MANUAL_MODE;
AutoPhase autoPhase = BOOST_PHASE;

float setpoint = 65.0f;

float temp = NAN;
float tempFiltered = NAN;
float tempPrevious = NAN;
float slopeFiltered = 0.0f;

float integral = 0.0f;
float pidPercent = 0.0f;

bool filterReady = false;
bool sensorOK = false;

bool alarmLatched = false;
bool safeOffLatched = false;

bool commandOn = false;
bool manualPulse = false;
bool physicalOn = false;

const char* fault = "NONE";

unsigned long lastSample = 0;
unsigned long lastValidReading = 0;

unsigned long windowStart = 0;

unsigned long manualPulseStart = 0;
unsigned long manualPulseLength = 0;

unsigned long boostStart = 0;
unsigned long boostProgressStart = 0;

float boostProgressTemp = NAN;

char commandLine[256];
size_t commandLength = 0;
bool discardOversizedLine = false;


// ------------------------------------------------------------
// 8. FUNCIONES AUXILIARES
// ------------------------------------------------------------

float clampf(
  float value,
  float minimum,
  float maximum
) {
  return fmaxf(
    minimum,
    fminf(maximum, value)
  );
}


void forceOff() {
  physicalOn = false;
  digitalWrite(PIN_CONTROL, LOW);
}


void latchFault(const char* reason) {

  if (!alarmLatched) {
    fault = reason;
  }

  alarmLatched = true;

  pidPercent = 0.0f;
  integral = 0.0f;

  commandOn = false;
  manualPulse = false;

  forceOff();
}


void resetController(unsigned long now) {

  integral = 0.0f;
  pidPercent = 0.0f;

  commandOn = false;
  manualPulse = false;

  autoPhase = BOOST_PHASE;

  boostStart = now;
  boostProgressStart = now;

  boostProgressTemp =
    filterReady ? tempFiltered : NAN;

  windowStart = now;

  heatingAllowed =
  !isfinite(temp) || temp < setpoint;

  forceOff();
}


const char* modeName() {

  if (alarmLatched) {
    return "FAULT";
  }

  if (safeOffLatched) {
    return "SAFE_OFF";
  }

  return mode == AUTO_MODE
    ? "AUTO"
    : "MANUAL";
}


const char* phaseName() {

  if (mode != AUTO_MODE) {
    return "MANUAL";
  }

  return autoPhase == BOOST_PHASE
    ? "BOOST"
    : "PID";
}


// ------------------------------------------------------------
// 9. RESPUESTAS A FASTAPI
// ------------------------------------------------------------

void sendAck(
  long id,
  bool ok,
  const char* message
) {

  JsonDocument doc;

  doc["ack"] = id;
  doc["ok"] = ok;
  doc["message"] = message;

  serializeJson(doc, Serial);
  Serial.println();
}


void updateOutput(unsigned long now);


// ------------------------------------------------------------
// 10. COMANDOS DESDE EL DASHBOARD
// ------------------------------------------------------------

void handleCommand(const char* line) {

  JsonDocument doc;

  if (
    deserializeJson(doc, line) ||
    !doc["id"].is<long>() ||
    !doc["cmd"].is<const char*>()
  ) {
    return;
  }

  long id = doc["id"].as<long>();

  const char* cmd =
    doc["cmd"].as<const char*>();


  // PARADA ENCLAVADA

  if (strcmp(cmd, "SAFE_OFF") == 0) {

    safeOffLatched = true;

    resetController(millis());

    sendAck(
      id,
      true,
      "SAFE_OFF: GPIO18 LOW, bloqueo hasta reinicio."
    );

    return;
  }


  // LOW: permitir solicitar apagado incluso con alarma.

  if (
    strcmp(cmd, "MANUAL_PULSE") == 0 &&
    doc["value"].is<JsonObject>()
  ) {

    JsonObject value =
      doc["value"].as<JsonObject>();

    const char* requested =
      value["output"] | "";

    if (strcmp(requested, "LOW") == 0) {

      if (mode == AUTO_MODE) {
        safeOffLatched = true;
      }

      manualPulse = false;
      commandOn = false;
      pidPercent = 0.0f;

      forceOff();

      sendAck(
        id,
        true,
        "GPIO18 LOW solicitado."
      );

      return;
    }
  }


  if (
    alarmLatched ||
    safeOffLatched ||
    !sensorOK
  ) {

    sendAck(
      id,
      false,
      "Control bloqueado por sensor, alarma o SAFE_OFF."
    );

    return;
  }


  // CAMBIAR SETPOINT

  if (strcmp(cmd, "SET_SETPOINT") == 0) {

    if (
      !doc["value"].is<float>() &&
      !doc["value"].is<int>() &&
      !doc["value"].is<double>()
    ) {

      sendAck(
        id,
        false,
        "Setpoint no numerico."
      );

      return;
    }

    float requested =
      doc["value"].as<float>();

    if (
      !isfinite(requested) ||
      requested < SP_MIN ||
      requested > SP_MAX
    ) {

      sendAck(
        id,
        false,
        "Setpoint fuera del rango 30-65 C."
      );

      return;
    }

    setpoint = requested;

    resetController(millis());

    sendAck(
      id,
      true,
      "Setpoint actualizado."
    );

    return;
  }


  // CAMBIAR MODO

  if (strcmp(cmd, "SET_MODE") == 0) {

    const char* requested =
      doc["value"] | "";

    if (strcmp(requested, "AUTO") == 0) {

      mode = AUTO_MODE;

    } else if (
      strcmp(requested, "MANUAL") == 0
    ) {

      mode = MANUAL_MODE;

    } else {

      sendAck(
        id,
        false,
        "Modo no valido."
      );

      return;
    }

    resetController(millis());

    sendAck(
      id,
      true,
      "Modo actualizado."
    );

    return;
  }


  // PULSO HIGH MANUAL

  if (strcmp(cmd, "MANUAL_PULSE") == 0) {

    if (
      mode != MANUAL_MODE ||
      !doc["value"].is<JsonObject>()
    ) {

      sendAck(
        id,
        false,
        "Selecciona modo MANUAL."
      );

      return;
    }

    JsonObject value =
      doc["value"].as<JsonObject>();

    const char* requested =
      value["output"] | "";

    if (strcmp(requested, "HIGH") != 0) {

      sendAck(
        id,
        false,
        "Comando manual no valido."
      );

      return;
    }

    unsigned long duration =
      value["duration_ms"] | 0UL;

    if (
      duration == 0UL ||
      duration > MANUAL_MAX_MS ||
      temp >= setpoint ||
      temp >= 65.0f
    ) {

      sendAck(
        id,
        false,
        "HIGH rechazado por tiempo o temperatura."
      );

      return;
    }

    manualPulse = true;

    manualPulseStart = millis();
    manualPulseLength = duration;

    commandOn = true;

    updateOutput(millis());

    sendAck(
      id,
      true,
      "HIGH manual limitado a 2 segundos."
    );

    return;
  }


  sendAck(
    id,
    false,
    "Comando desconocido."
  );
}


// ------------------------------------------------------------
// 11. RECEPCION SERIAL
// ------------------------------------------------------------

void receiveSerial() {

  while (Serial.available() > 0) {

    char ch =
      static_cast<char>(Serial.read());

    if (ch == '\r') {
      continue;
    }

    if (ch == '\n') {

      if (
        !discardOversizedLine &&
        commandLength > 0
      ) {

        commandLine[commandLength] = '\0';

        handleCommand(commandLine);
      }

      commandLength = 0;
      discardOversizedLine = false;

    } else if (discardOversizedLine) {

      continue;

    } else if (
      commandLength < sizeof(commandLine) - 1
    ) {

      commandLine[commandLength++] = ch;

    } else {

      commandLength = 0;
      discardOversizedLine = true;
    }
  }
}


// ------------------------------------------------------------
// 12. FILTRADO DE TEMPERATURA
// ------------------------------------------------------------

void updateFilteredTemperature() {

  if (!filterReady) {

    tempFiltered = temp;
    tempPrevious = temp;
    slopeFiltered = 0.0f;

    filterReady = true;

    return;
  }

  tempPrevious = tempFiltered;

  tempFiltered +=
    TEMP_ALPHA * (temp - tempFiltered);

  float slope =
    (tempFiltered - tempPrevious) /
    (SAMPLE_MS / 1000.0f);

  slopeFiltered +=
    SLOPE_ALPHA * (slope - slopeFiltered);
}


// ------------------------------------------------------------
// 13. INICIAR FASE BOOST
// ------------------------------------------------------------

void startBoost(unsigned long now) {

  autoPhase = BOOST_PHASE;

  integral = 0.0f;

  boostStart = now;
  boostProgressStart = now;
  boostProgressTemp = tempFiltered;

  pidPercent = 100.0f;
  windowStart = now;
}


// ------------------------------------------------------------
// 14. CAMBIO SUAVE BOOST -> PID
// ------------------------------------------------------------

void startPid(unsigned long now) {

  autoPhase = PID_PHASE;

  float error =
    setpoint - tempFiltered;

  float proportional =
    KP * error;

  float derivative =
    -KD * slopeFiltered;

  integral = clampf(
    PID_ENTRY_OUTPUT -
    proportional -
    derivative,
    0.0f,
    100.0f
  );

  windowStart = now;
}


// ------------------------------------------------------------
// 15. CONTROL PID
// ------------------------------------------------------------

void calculatePid() {

  const float error =
    setpoint - tempFiltered;

  const float p =
    KP * error;

  const float d =
    -KD * slopeFiltered;

  const float candidateIntegral =
    clampf(
      integral +
      KI * error * (SAMPLE_MS / 1000.0f),
      0.0f,
      100.0f
    );

  const float candidateOutput =
    p + candidateIntegral + d;

  // Anti-windup condicional.

  if (
    !(
      (candidateOutput > 100.0f && error > 0.0f) ||
      (candidateOutput < 0.0f && error < 0.0f)
    )
  ) {

    integral = candidateIntegral;
  }

  pidPercent = clampf(
    p + integral + d,
    0.0f,
    100.0f
  );

  // Limitar calentamiento sobre el objetivo.

  if (
    temp >= setpoint + STOP_ABOVE_SP ||
    tempFiltered >= setpoint + STOP_ABOVE_SP
  ) {

    pidPercent = 0.0f;
  }
}


// ------------------------------------------------------------
// 16. CONTROL AUTOMATICO HIBRIDO
// ------------------------------------------------------------

void updateAutomatic(unsigned long now) {

  // FASE 1: BOOST

  if (autoPhase == BOOST_PHASE) {

    // Transicion al entrar en la banda de 1.5 C.

    if (
      temp >= setpoint - PID_ENTRY_BELOW_SP ||
      tempFiltered >= setpoint - PID_ENTRY_BELOW_SP
    ) {

      startPid(now);
      calculatePid();

      return;
    }

    // Tiempo maximo de calentamiento continuo.

    if (
      (unsigned long)(now - boostStart) >=
      BOOST_MAX_MS
    ) {

      latchFault("BOOST_TIMEOUT");

      return;
    }

    // Verificar progreso del calentamiento.

    if (
      (unsigned long)(
        now - boostProgressStart
      ) >= BOOST_PROGRESS_MS
    ) {

      if (
        !isfinite(boostProgressTemp) ||
        tempFiltered - boostProgressTemp <
        BOOST_MIN_RISE_C
      ) {

        latchFault("NO_HEATING_RESPONSE");

        return;
      }

      boostProgressStart = now;
      boostProgressTemp = tempFiltered;
    }

    // Demanda completa mientras estamos lejos del SP.

    pidPercent = 100.0f;

    return;
  }


  // FASE 2: PID

  // Volver al calentamiento completo si se enfria
  // mas alla del umbral de retorno.

  if (
    tempFiltered <=
      setpoint - BOOST_RETURN_BELOW_SP &&
    temp <
      setpoint - PID_ENTRY_BELOW_SP
  ) {

    startBoost(now);

    return;
  }

  calculatePid();
}


// ------------------------------------------------------------
// 17. LEER MAX6675
// ------------------------------------------------------------

void sampleSensor(unsigned long now) {

  temp = sensor.readCelsius();

  sensorOK =
    isfinite(temp) &&
    temp >= TEMP_MIN &&
    temp <= TEMP_MAX;

  if (!sensorOK) {

    latchFault("SENSOR_ERROR");

    return;
  }

  lastValidReading = now;

  updateFilteredTemperature();

  if (temp >= TEMP_FAULT) {

    latchFault("OVER_TEMPERATURE");

    return;
  }

// =================================================
// HISTÉRESIS TÉRMICA DE 4 GRADOS
// =================================================

if (
  mode == AUTO_MODE &&
  !alarmLatched &&
  !safeOffLatched
) {

  // Apagar exactamente al alcanzar el setpoint.
  if (temp >= setpoint) {

    heatingAllowed = false;

    // Suspender el PID mientras se enfría.
    pidPercent = 0.0f;
    integral = 0.0f;
  }

  // Volver a permitir calentamiento únicamente
  // al llegar a setpoint - 4 grados.
  else if (
    !heatingAllowed &&
    temp <= setpoint - HYSTERESIS_C
  ) {

    heatingAllowed = true;

    // Reiniciar fase de calentamiento y temporizadores.
    startBoost(now);
  }
}

  if (
  !alarmLatched &&
  !safeOffLatched &&
  mode == AUTO_MODE &&
  heatingAllowed
) {

  updateAutomatic(now);
}
}


// ------------------------------------------------------------
// 18. CONTROL FISICO GPIO18
// ------------------------------------------------------------

void updateOutput(unsigned long now) {

  if (
    alarmLatched ||
    safeOffLatched ||
    !sensorOK ||
    (unsigned long)(
      now - lastValidReading
    ) > SENSOR_STALE_MS
  ) {

    commandOn = false;
    forceOff();

    return;
  }


  // MANUAL

  if (mode == MANUAL_MODE) {

    if (
      manualPulse &&
      (unsigned long)(
        now - manualPulseStart
      ) < manualPulseLength &&
      temp < setpoint &&
      temp < 65.0f
    ) {

      commandOn = true;

    } else {

      manualPulse = false;
      commandOn = false;
    }

  } else {

    
// AUTOMATICO

const unsigned long elapsed =
  (now - windowStart) % WINDOW_MS;

// Solo permitir salida HIGH cuando la
// histéresis autorice el calentamiento.
commandOn =
  heatingAllowed &&
  (
    (autoPhase == BOOST_PHASE) ||
    (
      elapsed <
      (pidPercent / 100.0f) * WINDOW_MS
    )
  );

    // Prioridad al limite superior de temperatura.

    if (
      temp >= setpoint + STOP_ABOVE_SP ||
      temp >= TEMP_FAULT
    ) {

      commandOn = false;
    }
  }


  physicalOn =
    commandOn && BENCH_OUTPUT_ENABLED;

  digitalWrite(
    PIN_CONTROL,
    physicalOn ? HIGH : LOW
  );
}


// ------------------------------------------------------------
// 19. TELEMETRIA POWERGUARD
// ------------------------------------------------------------

void sendTelemetry(unsigned long now) {

  JsonDocument doc;

  if (sensorOK) {

    doc["temp"] =
      roundf(temp * 100.0f) / 100.0f;

  } else {

    doc["temp"] = nullptr;
  }

  doc["sensor_ok"] = sensorOK;
  doc["uptime_ms"] = now;
  doc["setpoint"] = setpoint;

  doc["heater_on"] = physicalOn;
  doc["pid_percent"] = pidPercent;
  doc["command_on"] = commandOn;

  if (sensorOK && filterReady) {

    doc["temperature_filtered"] =
      tempFiltered;

  } else {

    doc["temperature_filtered"] = nullptr;
  }

  doc["slope_c_per_s"] =
    (sensorOK && filterReady)
      ? slopeFiltered
      : 0.0f;

  doc["mode"] = modeName();
  doc["alarm"] = alarmLatched;
  doc["fault"] = fault;

  // Mantener compatibilidad con FastAPI.
  doc["control_protocol"] = "PGCTRL1";

  doc["bench_interlock"] =
    BENCH_OUTPUT_ENABLED;

  // Campo informativo adicional.
  // El backend actual puede ignorarlo.
  doc["control_phase"] = phaseName();

  serializeJson(doc, Serial);
  Serial.println();
}


// ------------------------------------------------------------
// 20. SETUP
// ------------------------------------------------------------

void setup() {

  digitalWrite(PIN_CONTROL, LOW);
  pinMode(PIN_CONTROL, OUTPUT);

  forceOff();

  Serial.begin(115200);

  delay(1000);

  unsigned long now = millis();

  lastSample = now - SAMPLE_MS;

  windowStart = now;
  boostStart = now;
  boostProgressStart = now;
}


// ------------------------------------------------------------
// 21. LOOP
// ------------------------------------------------------------

void loop() {

  receiveSerial();

  unsigned long now = millis();

  if (
    (unsigned long)(
      now - lastSample
    ) >= SAMPLE_MS
  ) {

    lastSample = now;

    sampleSensor(now);
    updateOutput(now);
    sendTelemetry(now);
  }

  updateOutput(millis());
}
