#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <esp_timer.h>
#include <TM1637Display.h>

#include "StrictController.h"
#include "MirrorController.h"

const uint8_t LAMP_PINS[2][3] = {
    {25, 26, 27}, // North/South: red, yellow, green
    {18, 19, 21}  // East/West
};

enum class ControllerMode {
    Queue,
    Mirror
};

StrictController queueController;
MirrorController mirrorController;
portMUX_TYPE controllerMux = portMUX_INITIALIZER_UNLOCKED;
TM1637Display direction1Display(4, 5);
TM1637Display direction2Display(16, 17);

String backend;
String deviceId;
String token;
String ssid;
String password;
String ca;
String bootId;
ControllerMode controllerMode = ControllerMode::Queue;

uint64_t nowMs() {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;
}

const char* phaseName(Phase phase) {
    switch (phase) {
        case Phase::Green:
            return "green";
        case Phase::Yellow:
            return "yellow";
        case Phase::Clearance:
            return "clearance";
        default:
            return "waiting";
    }
}

void applyLamps(const uint8_t phases[2]) {
    for (uint8_t group = 0; group < 2; ++group) {
        digitalWrite(LAMP_PINS[group][0], phases[group] == 0 ? HIGH : LOW);
        digitalWrite(LAMP_PINS[group][1], phases[group] == 1 ? HIGH : LOW);
        digitalWrite(LAMP_PINS[group][2], phases[group] == 2 ? HIGH : LOW);
    }
}

void applyQueueLamps() {
    uint8_t phases[2] = {0, 0};
    if (queueController.phase == Phase::Green) {
        phases[queueController.active.redNorthSouth ? 1 : 0] = 2;
    } else if (queueController.phase == Phase::Yellow) {
        phases[queueController.active.redNorthSouth ? 1 : 0] = 1;
    } else if (queueController.phase == Phase::Clearance) {
        // Both directions red during the clearance interval.
    }
    applyLamps(phases);
}

void applyMirrorLamps() {
    uint8_t phases[2] = {
        mirrorController.phases[0],
        mirrorController.phases[1]
    };
    applyLamps(phases);
}

void updateCountdownDisplays(uint32_t now) {
    uint32_t northSouthSeconds = 0;
    uint32_t eastWestSeconds = 0;

    portENTER_CRITICAL(&controllerMux);
    if (controllerMode == ControllerMode::Queue) {
        northSouthSeconds =
            (queueController.remainingForDirection(true, now) + 999U) / 1000U;
        eastWestSeconds =
            (queueController.remainingForDirection(false, now) + 999U) / 1000U;
    }
    portEXIT_CRITICAL(&controllerMux);

    direction1Display.setBrightness(0x0f);
    direction2Display.setBrightness(0x0f);
    direction1Display.showNumberDec(
        northSouthSeconds > 9999U ? 9999U : northSouthSeconds,
        false
    );
    direction2Display.showNumberDec(
        eastWestSeconds > 9999U ? 9999U : eastWestSeconds,
        false
    );
}

void configure(const String& line) {
    StaticJsonDocument<8192> doc;
    if (deserializeJson(doc, line)) {
        Serial.println("Invalid JSON configuration.");
        return;
    }

    portENTER_CRITICAL(&controllerMux);
    bool idle = controllerMode == ControllerMode::Queue
        ? queueController.phase == Phase::Waiting && !queueController.active.id
        : mirrorController.deadline == 0;
    portEXIT_CRITICAL(&controllerMux);

    if (!idle) {
        Serial.println("Configuration is locked while a phase is active.");
        return;
    }

    String url = doc["server"] | "";
    String id = doc["deviceId"] | "";
    String key = doc["token"] | "";
    String root = doc["ca"] | "";
    String mode = doc["mode"] | "queue";
    if (
        (!url.startsWith("http://") && !url.startsWith("https://")) ||
        id.length() != 36 ||
        key.length() != 64 ||
        (mode != "queue" && mode != "simulation_mirror") ||
        (url.startsWith("https://") && root.isEmpty())
    ) {
        Serial.println(
            "Supply server, deviceId, token and mode. HTTPS needs ca."
        );
        return;
    }

    while (url.endsWith("/")) url.remove(url.length() - 1);

    Preferences prefs;
    prefs.begin("traffic", false);
    prefs.putString("server", url);
    prefs.putString("id", id);
    prefs.putString("token", key);
    prefs.putString("ssid", doc["ssid"] | "Wokwi-GUEST");
    prefs.putString("password", doc["password"] | "");
    prefs.putString("ca", root);
    prefs.putString("mode", mode);
    prefs.end();

    Serial.println("Connection saved. Restarting with both directions red.");
    delay(50);
    ESP.restart();
}

void handleNetworkFault() {
    portENTER_CRITICAL(&controllerMux);
    queueController.networkFault();
    mirrorController.fault();
    portEXIT_CRITICAL(&controllerMux);
}

bool postJson(const String& path, const String& payload, String& responseBody) {
    HTTPClient http;
    WiFiClient plain;
    WiFiClientSecure secure;
    bool started;
    if (backend.startsWith("https://")) {
        secure.setCACert(ca.c_str());
        started = http.begin(secure, backend + path);
    } else {
        started = http.begin(plain, backend + path);
    }
    if (!started) return false;

    http.setConnectTimeout(1500);
    http.setTimeout(2500);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + token);
    int status = http.POST(payload);
    if (status == 200) responseBody = http.getString();
    http.end();
    return status == 200;
}

void pollQueue(uint64_t now, uint64_t& lastPoll) {
    if (now - lastPoll < 1000) return;
    lastPoll = now;

    StaticJsonDocument<1024> report;
    report["deviceId"] = deviceId;
    report["bootId"] = bootId;
    portENTER_CRITICAL(&controllerMux);
    report["phase"] = phaseName(queueController.phase);
    report["completedId"] = queueController.completedId;
    report["remainingMs"] = queueController.remaining(static_cast<uint32_t>(now));
    if (queueController.active.id) report["activeId"] = queueController.active.id;
    else report["activeId"] = nullptr;
    portEXIT_CRITICAL(&controllerMux);

    String payload, responseBody;
    serializeJson(report, payload);
    if (!postJson("/api/embedded/exchange", payload, responseBody)) {
        handleNetworkFault();
        return;
    }

    StaticJsonDocument<1024> response;
    if (deserializeJson(response, responseBody) || response["protocol"] != 1) {
        handleNetworkFault();
        return;
    }

    JsonVariant next = response["next"];
    portENTER_CRITICAL(&controllerMux);
    if (next.isNull()) {
        queueController.cancelPending();
    } else if (next.is<JsonObject>()) {
        JsonObject commandData = next.as<JsonObject>();
        String axis = commandData["redAxis"] | "";
        if (axis == "north_south" || axis == "east_west") {
            queueController.offer(Command(
                commandData["id"] | 0,
                axis == "north_south",
                commandData["redSeconds"] | 0,
                commandData["yellowSeconds"] | 0,
                commandData["clearanceSeconds"] | 0
            ));
        }
    }
    portEXIT_CRITICAL(&controllerMux);
}

void pollMirror(uint64_t now, uint64_t& lastPoll) {
    if (now - lastPoll < 100) return;
    lastPoll = now;

    uint8_t phases[4] = {0, 0, 0, 0};
    portENTER_CRITICAL(&controllerMux);
    memcpy(phases, mirrorController.phases, sizeof(phases));
    portEXIT_CRITICAL(&controllerMux);

    StaticJsonDocument<512> report;
    report["deviceId"] = deviceId;
    report["bootId"] = bootId;
    JsonArray values = report.createNestedArray("phases");
    for (uint8_t phase : phases) values.add(phase);

    String payload, responseBody;
    serializeJson(report, payload);
    if (!postJson("/api/embedded/mirror/exchange", payload, responseBody)) {
        handleNetworkFault();
        return;
    }

    StaticJsonDocument<1024> response;
    if (deserializeJson(response, responseBody) || response["protocol"] != 2) {
        handleNetworkFault();
        return;
    }

    JsonVariant snapshot = response["snapshot"];
    if (snapshot.isNull()) {
        portENTER_CRITICAL(&controllerMux);
        mirrorController.fault();
        portEXIT_CRITICAL(&controllerMux);
        return;
    }

    JsonArray snapshotPhases = snapshot["phases"];
    if (snapshot["phases"].isNull() || snapshotPhases.size() != 4) {
        handleNetworkFault();
        return;
    }
    uint8_t nextPhases[4];
    for (uint8_t i = 0; i < 4; ++i) nextPhases[i] = snapshotPhases[i];
    uint32_t sequence = snapshot["seq"] | 0;
    String linkId = snapshot["linkId"] | "";
    uint32_t lease = snapshot["leaseMs"] | 0;
    portENTER_CRITICAL(&controllerMux);
    mirrorController.offer(linkId.c_str(), sequence, nextPhases, lease, now);
    portEXIT_CRITICAL(&controllerMux);
}

void communication(void*) {
    String line;
    uint64_t lastPoll = 0;
    uint64_t lastWifiAttempt = 0;
    for (;;) {
        while (Serial.available()) {
            char ch = Serial.read();
            if (ch == '\n') {
                if (line.length()) configure(line);
                line = "";
            } else if (ch != '\r') {
                if (line.length() < 8000) line += ch;
                else {
                    line = "";
                    Serial.println("Configuration line too long.");
                }
            }
        }

        uint64_t now = nowMs();
        if (backend.isEmpty()) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (WiFi.status() != WL_CONNECTED) {
            handleNetworkFault();
            if (now - lastWifiAttempt >= 5000) {
                lastWifiAttempt = now;
                WiFi.begin(ssid.c_str(), password.c_str());
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (controllerMode == ControllerMode::Queue)
            pollQueue(now, lastPoll);
        else
            pollMirror(now, lastPoll);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void setup() {
    Serial.begin(115200);
    Serial.setTimeout(10);
    direction1Display.setBrightness(0x0f);
    direction2Display.setBrightness(0x0f);
    direction1Display.showNumberDec(0, false);
    direction2Display.showNumberDec(0, false);
    for (uint8_t group = 0; group < 2; ++group)
        for (uint8_t pin : LAMP_PINS[group])
            pinMode(pin, OUTPUT);

    uint8_t allRed[2] = {0, 0};
    applyLamps(allRed);
    queueController.begin();
    mirrorController.fault();

    char boot[33];
    snprintf(boot, sizeof(boot), "%08x%08x%08x%08x",
        esp_random(), esp_random(), esp_random(), esp_random());
    bootId = boot;

    Preferences prefs;
    prefs.begin("traffic", true);
    backend = prefs.getString("server", "");
    deviceId = prefs.getString("id", "");
    token = prefs.getString("token", "");
    ssid = prefs.getString("ssid", "Wokwi-GUEST");
    password = prefs.getString("password", "");
    ca = prefs.getString("ca", "");
    controllerMode = prefs.getString("mode", "queue") == "simulation_mirror"
        ? ControllerMode::Mirror
        : ControllerMode::Queue;
    prefs.end();

    WiFi.mode(WIFI_STA);
    if (!backend.isEmpty()) WiFi.begin(ssid.c_str(), password.c_str());

    Serial.println(
        "Wokwi traffic controller. Paste one-line connection JSON "
        "with server, deviceId, token and mode."
    );
    xTaskCreatePinnedToCore(communication, "network", 16384, nullptr, 1, nullptr, 0);
}

void loop() {
    static uint8_t previous[2] = {255, 255};
    static uint32_t previousId = 0;
    uint32_t now = static_cast<uint32_t>(nowMs());
    uint8_t phases[2] = {0, 0};
    uint32_t activeId = 0;
    static uint32_t lastCountdownUpdate = 0;

    portENTER_CRITICAL(&controllerMux);
    if (controllerMode == ControllerMode::Queue) {
        queueController.tick(now);
        if (queueController.phase == Phase::Green)
            phases[queueController.active.redNorthSouth ? 1 : 0] = 2;
        else if (queueController.phase == Phase::Yellow)
            phases[queueController.active.redNorthSouth ? 1 : 0] = 1;
        activeId = queueController.active.id;
    } else {
        mirrorController.tick(now);
        phases[0] = mirrorController.phases[0];
        phases[1] = mirrorController.phases[1];
    }
    portEXIT_CRITICAL(&controllerMux);

    bool changed = memcmp(previous, phases, sizeof(phases)) != 0 ||
        (controllerMode == ControllerMode::Queue && previousId != activeId);
    if (changed) {
        applyLamps(phases);
        memcpy(previous, phases, sizeof(phases));
        previousId = activeId;
        Serial.printf("Mode=%s phase snapshot updated\n",
            controllerMode == ControllerMode::Queue ? "queue" : "mirror");
    }
    if (now - lastCountdownUpdate >= 100U) {
        updateCountdownDisplays(now);
        lastCountdownUpdate = now;
    }
    delay(1);
}
