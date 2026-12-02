// Permanent DivePlan controller. Flash this firmware once over USB.
// Movement plans are uploaded separately over Wi-Fi and saved in LittleFS.
// Use an ESP32 Dev Module, ArduinoJson 7.x, and the MAVLink Arduino library.
#include <Arduino.h>
#include <MAVLink_ardupilotmega.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <esp_system.h>
#include <math.h>
#include "web_assets.h"

namespace {
constexpr int kPixhawkRx = 16;
constexpr int kPixhawkTx = 17;
constexpr uint32_t kPixhawkBaud = 57600;
constexpr uint32_t kConsoleBaud = 115200;
constexpr uint8_t kPilotSystem = 255;
constexpr uint8_t kPilotComponent = MAV_COMP_ID_ONBOARD_COMPUTER;
constexpr uint32_t kStabilizeMode = 0;
constexpr size_t kMaximumLegs = 100;
constexpr size_t kMaximumMissionBytes = 16384;
uint32_t missionMode = 0;
bool missionNeedsHeading = false;
bool missionAutoStart = false;
bool missionRepeatEnabled = true;
uint32_t missionRepeatIntervalMs = 20000;
uint32_t missionStartupDelayMs = 10000;
char missionName[57] = "Tank maneuver";
constexpr char kApSsid[] = "DivePlan-AUV";
char kApPassword[33]{};
constexpr uint32_t kHeartbeatInterval = 1000;
constexpr uint32_t kHeartbeatTimeout = 2500;
constexpr uint32_t kPilotInterval = 50;
constexpr uint32_t kMaxPilotGap = 250;
constexpr uint32_t kCommandTimeout = 4000;
constexpr uint32_t kRetryInterval = 500;
constexpr uint32_t kOriginWait = 700;
constexpr uint32_t kAttitudeIntervalMicros = 50000;
constexpr uint32_t kAttitudeTimeout = 350;
constexpr int16_t kNeutralHeave = 500;
constexpr float kPi = 3.1415926535897932f;
constexpr float kFullTurn = 2.0f * kPi;
constexpr float kYawTolerance = kPi / 36.0f;  // 5 degrees
constexpr float kYawSlowdown = kPi / 2.0f;   // Last 90 degrees
constexpr float kMaxYawSampleDelta = kPi / 2.0f;
constexpr int16_t kYawTaperFloor = 120;      // 12% input, capped by the selected input
constexpr int16_t kHeadingHoldMaxInput = 300;  // 30% yaw
constexpr float kHeadingHoldGain = kHeadingHoldMaxInput / (kPi / 6.0f);  // full correction at 30 degrees
constexpr char kPilotActionParameter[16] = "FS_PILOT_INPUT";
constexpr char kPilotTimeoutParameter[] = "FS_PILOT_TIMEOUT";

struct Leg {
  const char *name;
  uint32_t durationMs;
  int16_t surge;
  int16_t sway;
  int16_t heave;
  int16_t yaw;
  bool fullTurn;
  float turnTarget = 0;
  bool headingLock = false;
};

constexpr Leg kUpLeg{"up", 2000, 0, 0, 750, 0};
constexpr Leg kUp10Leg{"up", 10000, kUpLeg.surge, kUpLeg.sway, kUpLeg.heave, kUpLeg.yaw};
Leg kLegs[kMaximumLegs] = {
  {"forward", 3000, 300, 0, 500, 0},
  {"down", 2000, 0, 0, 250, 0},
  {"backward", 3000, -300, 0, 500, 0},
  {"up", 2000, 0, 0, 750, 0},
};
size_t kLegCount = 4;

const char kDefaultMissionJson[] PROGMEM =
  R"json({"version":1,"name":"Tank maneuver","mode":"STABILIZE","steps":[{"move":"forward","seconds":3,"power":30},{"move":"down","seconds":2,"power":50},{"move":"backward","seconds":3,"power":30},{"move":"up","seconds":2,"power":50}],"options":{"startControl":"web","repeatEnabled":true,"repeatIntervalSeconds":20,"startupDelaySeconds":10}})json";

WebServer controlWebServer(80);
Preferences missionPreferences;
bool fileSystemReady = false;
bool missionStored = false;
String missionJson;

struct ParsedMission {
  Leg legs[kMaximumLegs]{};
  size_t count = 0;
  uint32_t mode = 0;
  bool needsHeading = false;
  bool autoStart = false;
  bool repeatEnabled = false;
  uint32_t repeatIntervalMs = 20000;
  uint32_t startupDelayMs = 10000;
  char name[57]{};
};

ParsedMission parsedMission;
ParsedMission verifiedMission;

struct MoveDefinition {
  const char *name;
  int8_t x;
  int8_t y;
  int8_t z;
  int8_t yaw;
  bool fullTurn;
  float turnRadians;
  bool headingLock;
};

const MoveDefinition kMoveDefinitions[] = {
  {"forward", 1, 0, 0, 0, false, 0, false}, {"straight", 1, 0, 0, 0, false, 0, true},
  {"backward", -1, 0, 0, 0, false, 0, false},
  {"right", 0, 1, 0, 0, false, 0, false}, {"left", 0, -1, 0, 0, false, 0, false},
  {"up", 0, 0, 1, 0, false, 0, false}, {"down", 0, 0, -1, 0, false, 0, false},
  {"yawRight", 0, 0, 0, 1, false, 0, false}, {"yawLeft", 0, 0, 0, -1, false, 0, false},
  {"halfTurnRight", 0, 0, 0, 1, true, kPi, false},
  {"halfTurnLeft", 0, 0, 0, -1, true, kPi, false},
  {"spinRight", 0, 0, 0, 1, true, kFullTurn, false},
  {"spinLeft", 0, 0, 0, -1, true, kFullTurn, false},
  {"hold", 0, 0, 0, 0, false, 0, false},
};

const MoveDefinition *findMove(const char *name) {
  if (!name) return nullptr;
  for (const MoveDefinition &move : kMoveDefinitions) {
    if (!strcmp(name, move.name)) return &move;
  }
  return nullptr;
}

bool parseMissionJson(const String &json, ParsedMission &out, String &error) {
  if (json.length() == 0 || json.length() > kMaximumMissionBytes) {
    error = "Mission size must be from 1 to 16384 bytes.";
    return false;
  }
  JsonDocument doc;
  const DeserializationError jsonError = deserializeJson(doc, json);
  if (jsonError) {
    error = String("Invalid mission JSON: ") + jsonError.c_str();
    return false;
  }
  if (!doc.is<JsonObject>() || !doc["version"].is<int>() || doc["version"].as<int>() != 1) {
    error = "Mission version must be 1.";
    return false;
  }

  const char *name = doc["name"] | "Untitled mission";
  if (strlen(name) == 0 || strlen(name) > 56) {
    error = "Mission name must contain 1 to 56 characters.";
    return false;
  }
  strlcpy(out.name, name, sizeof(out.name));

  const char *mode = doc["mode"] | "";
  if (!strcmp(mode, "STABILIZE")) out.mode = 0;
  else if (!strcmp(mode, "ACRO")) out.mode = 1;
  else if (!strcmp(mode, "MANUAL")) out.mode = 19;
  else {
    error = "Mode must be STABILIZE, ACRO, or MANUAL.";
    return false;
  }

  JsonArray steps = doc["steps"].as<JsonArray>();
  if (steps.isNull() || steps.size() == 0 || steps.size() > kMaximumLegs) {
    error = "Mission must contain 1 to 100 movements.";
    return false;
  }

  out.count = 0;
  out.needsHeading = false;
  for (JsonObject step : steps) {
    const char *moveName = step["move"] | "";
    const MoveDefinition *move = findMove(moveName);
    if (!move || (!step["seconds"].is<float>() && !step["seconds"].is<int>()) ||
        !step["power"].is<int>()) {
      error = "Each movement needs a supported name, duration, and whole-number power.";
      return false;
    }
    const float seconds = step["seconds"].as<float>();
    const int power = step["power"].as<int>();
    const float tenths = seconds * 10.0f;
    if (!isfinite(seconds) || seconds < 0.1f || seconds > 600.0f ||
        fabsf(tenths - roundf(tenths)) > 0.001f) {
      error = "Movement durations must be 0.1 to 600 seconds in tenths of a second.";
      return false;
    }
    if ((strcmp(moveName, "hold") == 0 && power != 0) ||
        (strcmp(moveName, "hold") != 0 && (power < 1 || power > 100))) {
      error = "Movement power must be 1 to 100%, or 0% for Hold.";
      return false;
    }
    const int16_t horizontal = static_cast<int16_t>(roundf(power * 10.0f));
    const int16_t vertical = static_cast<int16_t>(roundf(power * 5.0f));
    Leg &leg = out.legs[out.count++];
    leg.name = move->name;
    leg.durationMs = static_cast<uint32_t>(roundf(seconds * 1000.0f));
    leg.surge = move->x * horizontal;
    leg.sway = move->y * horizontal;
    leg.heave = kNeutralHeave + move->z * vertical;
    leg.yaw = move->yaw * horizontal;
    leg.fullTurn = move->fullTurn;
    leg.turnTarget = move->yaw * move->turnRadians;
    leg.headingLock = move->headingLock;
    out.needsHeading = out.needsHeading || move->fullTurn || move->headingLock;
  }

  JsonObject options = doc["options"].as<JsonObject>();
  const char *startControl = options["startControl"] | "web";
  if (strcmp(startControl, "web") != 0 && strcmp(startControl, "boot") != 0) {
    error = "Start control must be web or boot.";
    return false;
  }
  out.autoStart = strcmp(startControl, "boot") == 0;
  if (options.containsKey("repeatEnabled") && !options["repeatEnabled"].is<bool>()) {
    error = "Repeat mode must be true or false.";
    return false;
  }
  out.repeatEnabled = options["repeatEnabled"] | true;
  if ((options.containsKey("repeatIntervalSeconds") && !options["repeatIntervalSeconds"].is<int>()) ||
      (options.containsKey("startupDelaySeconds") && !options["startupDelaySeconds"].is<int>())) {
    error = "Repeat pause and startup wait must be whole seconds.";
    return false;
  }
  const int repeatSeconds = options["repeatIntervalSeconds"] | 20;
  const int startupSeconds = options["startupDelaySeconds"] | 10;
  if (repeatSeconds < 1 || repeatSeconds > 3600 || startupSeconds < 0 || startupSeconds > 120) {
    error = "Repeat pause must be 1 to 3600 seconds and startup wait 0 to 120 seconds.";
    return false;
  }
  out.repeatIntervalMs = static_cast<uint32_t>(repeatSeconds) * 1000;
  out.startupDelayMs = static_cast<uint32_t>(startupSeconds) * 1000;
  return true;
}

void applyMission(const ParsedMission &mission) {
  memcpy(kLegs, mission.legs, mission.count * sizeof(Leg));
  kLegCount = mission.count;
  missionMode = mission.mode;
  missionNeedsHeading = mission.needsHeading;
  missionAutoStart = mission.autoStart;
  missionRepeatEnabled = mission.repeatEnabled;
  missionRepeatIntervalMs = mission.repeatIntervalMs;
  missionStartupDelayMs = mission.startupDelayMs;
  strlcpy(missionName, mission.name, sizeof(missionName));
}

String missionPath(uint8_t slot) {
  return slot == 0 ? "/mission-a.json" : "/mission-b.json";
}

void loadApPassword() {
  if (!missionPreferences.begin("diveplan", false)) {
    snprintf(kApPassword, sizeof(kApPassword), "Dive-%08lx%08lx",
             static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
    Serial.println("Could not persist the hotspot password; a temporary password will be used.");
    return;
  }
  String saved = missionPreferences.getString("apPass", "");
  if (saved.length() < 8 || saved.length() > 63) {
    char generated[33]{};
    snprintf(generated, sizeof(generated), "Dive-%08lx%08lx",
             static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
    saved = generated;
    missionPreferences.putString("apPass", saved);
  }
  strlcpy(kApPassword, saved.c_str(), sizeof(kApPassword));
  missionPreferences.end();
}

bool readMissionSlot(uint8_t slot, String &contents, ParsedMission &parsed) {
  File input = LittleFS.open(missionPath(slot), FILE_READ);
  if (!input) return false;
  contents = input.readString();
  input.close();
  String error;
  return parseMissionJson(contents, parsed, error);
}

void loadMissionFromFlash() {
  missionJson = FPSTR(kDefaultMissionJson);
  String error;
  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed; saved missions are unavailable.");
    fileSystemReady = false;
    parseMissionJson(missionJson, parsedMission, error);
    applyMission(parsedMission);
    return;
  }
  fileSystemReady = true;
  if (!missionPreferences.begin("diveplan", true)) {
    Serial.println("Mission settings could not be opened; using the default mission.");
  }
  const uint8_t selected = missionPreferences.getUChar("slot", 0);
  missionPreferences.end();
  if (readMissionSlot(selected, missionJson, parsedMission) ||
      readMissionSlot(selected ^ 1, missionJson, parsedMission)) {
    applyMission(parsedMission);
    missionStored = true;
    Serial.printf("Loaded saved mission '%s' with %u movements.\n", missionName, static_cast<unsigned>(kLegCount));
    return;
  }
  missionJson = FPSTR(kDefaultMissionJson);
  if (parseMissionJson(missionJson, parsedMission, error)) applyMission(parsedMission);
  missionStored = false;
  Serial.println("No saved mission found. Using the built-in tank maneuver.");
}
const char kControlPage[] PROGMEM = R"HTML(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#10272e"><title>DivePlan AUV Control</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#edf3f2;color:#172e34;font:16px system-ui,Segoe UI,Arial,sans-serif}.wrap{max-width:520px;margin:0 auto;padding:20px}.card{background:#fff;border:1px solid #d2dcde;border-radius:14px;padding:20px;box-shadow:0 6px 24px #10262d12}.brand{font-size:13px;letter-spacing:.12em;color:#087b72;font-weight:800}.status{margin:18px 0;padding:14px;border-radius:9px;background:#f1f6f5;line-height:1.5}.state{font-weight:750;font-size:19px}.detail{color:#526b71;font-size:14px}.buttons{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin:16px 0}button{border:0;border-radius:9px;padding:15px 12px;color:#fff;font-size:16px;font-weight:750;cursor:pointer;min-height:54px}button:disabled{opacity:.45;cursor:not-allowed}#start{background:#087b72}#stop{background:#aa3b32}.note{font-size:13px;line-height:1.5;color:#50656a}.message{min-height:22px;font-size:14px;font-weight:650;color:#205b52}.footer{font-size:12px;color:#6c7f83;margin-top:18px}@media(max-width:390px){.wrap{padding:12px}.card{padding:16px}.buttons{grid-template-columns:1fr}}
</style></head><body><main class="wrap"><section class="card">
<div class="brand">DIVEPLAN · AUV</div><h1>Mission control</h1>
<div class="status"><div id="state" class="state">Connecting…</div><div id="detail" class="detail">Reading Pixhawk status</div></div>
<div class="buttons"><button id="start" type="button">Start sequence</button><button id="stop" type="button">Stop</button></div>
<div id="message" class="message" role="status"></div>
<p class="note" id="repeat-note">After starting, the sequence repeats after each successful run. Press Stop to end it.</p>
<p class="note">Wi-Fi cannot reach the ESP32 underwater. Start while the vehicle is out of the water; the mission continues onboard after the phone loses connection. Stop requires Wi-Fi range. If your phone says the hotspot has no internet, stay connected.</p>
<div class="footer">Control page hosted by the ESP32 · <span id="ip"></span></div>
</section></main><script>
let token="";let busy=false;const byId=id=>document.getElementById(id);
async function refresh(){try{const r=await fetch('/status',{cache:'no-store'});if(!r.ok)throw new Error('Status unavailable');const s=await r.json();token=s.token;
byId('state').textContent=s.state;byId('detail').textContent='Pixhawk: '+s.pixhawk+' · '+(s.armed?'armed':'disarmed')+' · '+(s.autoRun?'sequence active or queued':'sequence stopped');
byId('ip').textContent=s.ip;byId('repeat-note').textContent=s.repeatEnabled?'After each successful disarm, the sequence repeats in '+s.repeatSeconds+' seconds until you press Stop.':'Start runs the sequence once, then disarms.';
byId('start').disabled=busy||s.autoRun||s.state!=='idle'||s.armed;byId('stop').disabled=busy||(!s.autoRun&&s.state==='idle'&&!s.armed);
}catch(e){byId('state').textContent='ESP32 status unavailable';byId('detail').textContent='Stay connected to the ESP32 hotspot and retry.';byId('start').disabled=true;byId('stop').disabled=true;}}
async function command(path){if(!token||busy)return;busy=true;byId('start').disabled=true;byId('stop').disabled=true;byId('message').textContent='Sending…';try{const r=await fetch('/'+path,{method:'POST',headers:{'X-Control-Token':token}});const d=await r.json();byId('message').textContent=d.message|| (r.ok?'Command accepted':'Command rejected');}catch(e){byId('message').textContent='No reply from ESP32. Refresh status before trying again.';}finally{busy=false;await refresh();}}
byId('start').onclick=()=>command('start');byId('stop').onclick=()=>command('stop');refresh();setInterval(refresh,1000);
</script></body></html>)HTML";

class AuvPilot {
 public:
  void begin() {
    Serial.begin(kConsoleBaud);
    pixhawk_.begin(kPixhawkBaud, SERIAL_8N1, kPixhawkRx, kPixhawkTx);
    loadApPassword();
    loadMissionFromFlash();
    autoRunEnabled_ = missionAutoStart && fileSystemReady && kLegCount > 0;
    startupDelayPending_ = autoRunEnabled_ && missionStartupDelayMs != 0;
    startControlPortal();
    Serial.println(missionAutoStart
      ? "AuvMavlink ready. Auto-run at boot is enabled. Commands: status, auto, start, stop"
      : "AuvMavlink ready. Waiting for Start on the ESP32 hotspot. Commands: status, auto, prepare, start, up, up10, stop");
  }

  void update() {
    readPixhawk();
    readConsole();
    const uint32_t now = millis();
    updateSequence(now);

    if (now - lastHeartbeatSent_ >= kHeartbeatInterval) {
      mavlink_message_t message;
      mavlink_msg_heartbeat_pack(kPilotSystem, kPilotComponent, &message,
                                 MAV_TYPE_GCS, MAV_AUTOPILOT_INVALID, 0, 0, MAV_STATE_ACTIVE);
      send(message);
      lastHeartbeatSent_ = now;
    }

    if (now - lastPilotSent_ >= kPilotInterval) {
      if (state_ == State::Running) {
        const Leg &leg = legs_[legIndex_];
        sendPilot(leg.surge, leg.heave, leg.sway,
                  leg.fullTurn ? turnPilotInput(leg) : leg.headingLock ? headingHoldInput() : leg.yaw);
      } else if (state_ == State::SettingMode || state_ == State::Arming) {
        sendPilot(0, kNeutralHeave);
      }
      lastPilotSent_ = now;
    }
    controlWebServer.handleClient();
  }

 private:
  enum class State {
    Idle, CheckingFailsafe, CheckingHome, SettingMode, CheckingAttitude,
    Arming, Running, NeutralAfterTurn, Disarming
  };

  HardwareSerial pixhawk_{2};
  State state_ = State::Idle;
  uint32_t stateSince_ = 0;
  uint32_t lastRequestSent_ = 0;
  uint32_t lastHeartbeatSent_ = 0;
  uint32_t lastPilotSent_ = 0;
  uint8_t vehicleSystem_ = 0;
  uint32_t vehicleMode_ = 0;
  uint32_t requestedMode_ = missionMode;
  uint32_t nextAutoStartAt_ = 0;
  uint32_t startupDelaySince_ = 0;
  bool vehicleArmed_ = false;
  uint32_t lastVehicleHeartbeat_ = 0;
  uint32_t heartbeatCount_ = 0;
  uint32_t commandHeartbeatCount_ = 0;
  bool armAccepted_ = false;
  uint8_t disarmedReports_ = 0;
  bool havePilotAction_ = false;
  bool havePilotTimeout_ = false;
  float pilotAction_ = 0;
  float pilotTimeout_ = 0;
  bool runAfterPreparation_ = false;
  bool autoRunEnabled_ = false;
  bool currentSequenceAuto_ = false;
  bool repeatAfterDisarm_ = false;
  bool startupDelayPending_ = false;
  bool startupDelayStarted_ = false;
  char controlToken_[17]{};
  bool haveHome_ = false;
  bool haveOrigin_ = false;
  bool homeRequested_ = false;
  mavlink_gps_global_origin_t origin_{};
  const Leg *legs_ = kLegs;
  size_t legCount_ = kLegCount;
  size_t legIndex_ = 0;
  uint32_t runStarted_ = 0;
  uint32_t legEndsAt_ = 0;
  bool needsHeading_ = false;
  uint8_t yawSamples_ = 0;
  uint32_t lastYawAt_ = 0;
  uint32_t lastYawBootTime_ = 0;
  float lastYaw_ = 0;
  float turnAngle_ = 0;
  float headingTravel_ = 0;
  float headingTarget_ = 0;
  char consoleLine_[24]{};
  size_t consoleLength_ = 0;
  bool consoleOverflow_ = false;

  bool linkFresh(uint32_t now) const {
    return vehicleSystem_ != 0 && now - lastVehicleHeartbeat_ <= kHeartbeatTimeout;
  }

  bool attitudeFresh(uint32_t now) const {
    return yawSamples_ >= 2 && now - lastYawAt_ <= kAttitudeTimeout;
  }

  void startControlPortal() {
    snprintf(controlToken_, sizeof(controlToken_), "%08lx%08lx",
             static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
    WiFi.mode(WIFI_AP);
    if (!WiFi.softAP(kApSsid, kApPassword)) {
      Serial.println("Could not start the control hotspot.");
      return;
    }
    static const char *headers[] = {"X-Control-Token"};
    controlWebServer.collectHeaders(headers, 1);
    controlWebServer.on("/", HTTP_GET, []() {
      controlWebServer.sendHeader("Cache-Control", "no-store");
      controlWebServer.send_P(200, "text/html; charset=utf-8", kDivePlanIndexHtml);
    });
    controlWebServer.on("/style.css", HTTP_GET, []() {
      controlWebServer.sendHeader("Cache-Control", "no-store");
      controlWebServer.send_P(200, "text/css; charset=utf-8", kDivePlanStyleCss);
    });
    controlWebServer.on("/app.js", HTTP_GET, []() {
      controlWebServer.sendHeader("Cache-Control", "no-store");
      controlWebServer.send_P(200, "application/javascript; charset=utf-8", kDivePlanAppJs);
    });
    controlWebServer.on("/scene.js", HTTP_GET, []() {
      controlWebServer.sendHeader("Cache-Control", "no-store");
      controlWebServer.send_P(200, "application/javascript; charset=utf-8", kDivePlanSceneJs);
    });
    controlWebServer.on("/mission.js", HTTP_GET, []() {
      controlWebServer.sendHeader("Cache-Control", "no-store");
      controlWebServer.send_P(200, "application/javascript; charset=utf-8", kDivePlanMissionJs);
    });
    controlWebServer.on("/status", HTTP_GET, [this]() { sendWebStatus(); });
    controlWebServer.on("/api/mission", HTTP_GET, [this]() { sendSavedMission(); });
    controlWebServer.on("/api/mission", HTTP_POST, [this]() { handleMissionUpload(); });
    controlWebServer.on("/start", HTTP_POST, [this]() { handleWebStart(); });
    controlWebServer.on("/stop", HTTP_POST, [this]() { handleWebStop(); });
    controlWebServer.onNotFound([this]() {
      controlWebServer.send(404, "application/json", "{\"message\":\"Unknown control route\"}");
    });
    controlWebServer.begin();
    Serial.printf("Hotspot name: %s\nHotspot password: %s\nControl page: http://%s/\n",
                  kApSsid, kApPassword, WiFi.softAPIP().toString().c_str());
  }

  bool validControlToken() {
    return controlWebServer.header("X-Control-Token").equals(controlToken_);
  }

  void sendWebStatus() {
    const uint32_t now = millis();
    const String ip = WiFi.softAPIP().toString();
    JsonDocument doc;
    doc["state"] = stateName();
    doc["pixhawk"] = linkFresh(now) ? "live" : "waiting";
    doc["armed"] = vehicleArmed_;
    doc["autoRun"] = autoRunEnabled_;
    doc["repeatEnabled"] = missionRepeatEnabled;
    doc["repeatSeconds"] = missionRepeatIntervalMs / 1000;
    doc["startupDelaySeconds"] = missionStartupDelayMs / 1000;
    doc["missionReady"] = fileSystemReady && kLegCount > 0;
    doc["missionStored"] = missionStored;
    doc["missionName"] = missionName;
    doc["stepCount"] = kLegCount;
    doc["mode"] = modeName(missionMode);
    doc["ssid"] = kApSsid;
    doc["token"] = controlToken_;
    doc["ip"] = ip;
    String body;
    serializeJson(doc, body);
    controlWebServer.send(200, "application/json", body);
  }

  void sendSavedMission() {
    JsonDocument response;
    DeserializationError error = deserializeJson(response, missionJson);
    if (error) {
      controlWebServer.send(500, "application/json", "{\"message\":\"Saved mission data is invalid\"}");
      return;
    }
    response["stored"] = missionStored;
    String body;
    serializeJson(response, body);
    controlWebServer.send(200, "application/json", body);
  }

  bool saveMissionAtomically(const String &json, String &error) {
    if (!fileSystemReady) {
      error = "ESP32 mission storage is unavailable.";
      return false;
    }
    if (!missionPreferences.begin("diveplan", false)) {
      error = "ESP32 mission settings are unavailable.";
      return false;
    }
    const uint8_t active = missionPreferences.getUChar("slot", 0);
    const uint8_t target = active ^ 1;
    const String targetPath = missionPath(target);
    File output = LittleFS.open(targetPath, FILE_WRITE);
    if (!output) {
      missionPreferences.end();
      error = "Could not open the inactive mission storage slot.";
      return false;
    }
    const size_t written = output.print(json);
    output.flush();
    output.close();
    if (written != json.length()) {
      missionPreferences.end();
      error = "Mission data was not completely written to flash.";
      return false;
    }
    String check;
    if (!readMissionSlot(target, check, verifiedMission) || check != json) {
      missionPreferences.end();
      error = "Flash verification failed. The previous mission is still selected.";
      return false;
    }
    if (missionPreferences.putUChar("slot", target) != 1) {
      missionPreferences.end();
      error = "Could not select the new mission in flash.";
      return false;
    }
    missionPreferences.end();
    missionJson = json;
    missionStored = true;
    applyMission(verifiedMission);
    return true;
  }

  void handleMissionUpload() {
    if (!validControlToken()) {
      controlWebServer.send(403, "application/json", "{\"message\":\"Refresh the controller page and try again\"}");
      return;
    }
    if (state_ != State::Idle || vehicleArmed_ || autoRunEnabled_) {
      controlWebServer.send(409, "application/json", "{\"message\":\"Stop and disarm the vehicle before replacing its mission\"}");
      return;
    }
    const String json = controlWebServer.arg("plain");
    String error;
    if (!parseMissionJson(json, parsedMission, error)) {
      JsonDocument response;
      response["message"] = error;
      String body;
      serializeJson(response, body);
      controlWebServer.send(400, "application/json", body);
      return;
    }
    const bool bootStart = parsedMission.autoStart;
    if (!saveMissionAtomically(json, error)) {
      JsonDocument response;
      response["message"] = error;
      String body;
      serializeJson(response, body);
      controlWebServer.send(500, "application/json", body);
      return;
    }
    Serial.printf("Stored mission '%s' with %u movements in LittleFS.\n", missionName, static_cast<unsigned>(kLegCount));
    JsonDocument response;
    response["ok"] = true;
    response["message"] = bootStart
      ? "Mission saved. Automatic start applies after the next ESP32 restart."
      : "Mission saved to ESP32 flash. It will not start until you press Start.";
    response["missionName"] = missionName;
    response["stepCount"] = kLegCount;
    String body;
    serializeJson(response, body);
    controlWebServer.send(200, "application/json", body);
  }

  void handleWebStart() {
    const uint32_t now = millis();
    if (!validControlToken()) {
      controlWebServer.send(403, "application/json", "{\"message\":\"Refresh the control page and try again\"}");
    } else if (!fileSystemReady || kLegCount == 0) {
      controlWebServer.send(503, "application/json", "{\"message\":\"Mission storage is unavailable. Do not start until it is repaired.\"}");
    } else if (state_ != State::Idle || autoRunEnabled_) {
      controlWebServer.send(409, "application/json", "{\"message\":\"A sequence is already active or waiting\"}");
    } else if (linkFresh(now) && vehicleArmed_) {
      controlWebServer.send(409, "application/json", "{\"message\":\"Pixhawk is armed. Stop and disarm it before starting\"}");
    } else {
      autoRunEnabled_ = true;
      currentSequenceAuto_ = false;
      repeatAfterDisarm_ = false;
      nextAutoStartAt_ = now;
      startupDelayPending_ = missionStartupDelayMs != 0;
      startupDelayStarted_ = false;
      Serial.println("Web Start accepted. Waiting for a fresh, disarmed Pixhawk and startup delay.");
      controlWebServer.send(202, "application/json", "{\"message\":\"Start accepted. Waiting for Pixhawk startup\"}");
    }
  }

  void handleWebStop() {
    if (!validControlToken()) {
      controlWebServer.send(403, "application/json", "{\"message\":\"Refresh the control page and try again\"}");
      return;
    }
    autoRunEnabled_ = false;
    repeatAfterDisarm_ = false;
    startupDelayPending_ = false;
    startupDelayStarted_ = false;
    if ((state_ != State::Idle || vehicleArmed_) && state_ != State::Disarming && vehicleSystem_ != 0) {
      startDisarming(millis());
    }
    Serial.println("Web Stop accepted. Auto-repeat disabled.");
    controlWebServer.send(200, "application/json", "{\"message\":\"Stop accepted. Disarming if the Pixhawk is armed\"}");
  }

  void enter(State state, uint32_t now) {
    state_ = state;
    stateSince_ = now;
  }

  const char *modeName(uint32_t mode) const {
    switch (mode) {
      case kStabilizeMode: return "STABILIZE";
      case 1: return "ACRO";
      case 19: return "MANUAL";
      default: return "other";
    }
  }

  const char *stateName() const {
    switch (state_) {
      case State::Idle:
        return autoRunEnabled_ ? (startupDelayPending_ ? "waiting for Pixhawk startup" : "auto-run waiting") : "idle";
      case State::CheckingFailsafe: return "checking pilot failsafe";
      case State::CheckingHome: return "checking home";
      case State::SettingMode: return "setting flight mode";
      case State::CheckingAttitude: return "checking yaw telemetry";
      case State::Arming: return "arming";
      case State::Running: return legs_[legIndex_].name;
      case State::NeutralAfterTurn: return "neutral after full turn";
      case State::Disarming: return "disarming";
    }
    return "unknown";
  }

  void send(const mavlink_message_t &message) {
    uint8_t buffer[MAVLINK_MAX_PACKET_LEN];
    const uint16_t length = mavlink_msg_to_send_buffer(buffer, &message);
    pixhawk_.write(buffer, length);
  }

  void sendCommand(uint16_t command, float param1, float param2 = 0) {
    mavlink_message_t message;
    mavlink_msg_command_long_pack(kPilotSystem, kPilotComponent, &message,
                                    vehicleSystem_, MAV_COMP_ID_AUTOPILOT1, command, 0,
                                    param1, param2, 0, 0, 0, 0, 0);
    send(message);
  }

  void sendPilot(int16_t surge, int16_t heave, int16_t sway = 0, int16_t yaw = 0) {
    mavlink_manual_control_t control{};
    control.target = vehicleSystem_;
    control.x = surge;
    control.y = sway;
    control.z = heave;
    control.r = yaw;
    mavlink_message_t message;
    mavlink_msg_manual_control_encode(kPilotSystem, kPilotComponent, &message, &control);
    send(message);
  }

  void requestParameter(const char *name) {
    mavlink_message_t message;
    mavlink_msg_param_request_read_pack(kPilotSystem, kPilotComponent, &message,
                                         vehicleSystem_, MAV_COMP_ID_AUTOPILOT1, name, -1);
    send(message);
  }

  void requestFailsafe(uint32_t now) {
    if (!havePilotAction_) {
      requestParameter(kPilotActionParameter);
    }
    if (!havePilotTimeout_) {
      requestParameter(kPilotTimeoutParameter);
    }
    lastRequestSent_ = now;
  }

  void requestHome(uint32_t now) {
    sendCommand(MAV_CMD_REQUEST_MESSAGE, MAVLINK_MSG_ID_HOME_POSITION);
    if (!haveOrigin_) {
      sendCommand(MAV_CMD_REQUEST_MESSAGE, MAVLINK_MSG_ID_GPS_GLOBAL_ORIGIN);
    }
    lastRequestSent_ = now;
  }

  void requestAttitude(uint32_t now) {
    sendCommand(MAV_CMD_SET_MESSAGE_INTERVAL, MAVLINK_MSG_ID_ATTITUDE, kAttitudeIntervalMicros);
    lastRequestSent_ = now;
  }

  void setHomeFromOrigin() {
    mavlink_command_int_t command{};
    command.target_system = vehicleSystem_;
    command.target_component = MAV_COMP_ID_AUTOPILOT1;
    command.frame = MAV_FRAME_GLOBAL;
    command.command = MAV_CMD_DO_SET_HOME;
    command.param4 = NAN;
    command.x = origin_.latitude;
    command.y = origin_.longitude;
    command.z = origin_.altitude * 0.001f;
    mavlink_message_t message;
    mavlink_msg_command_int_encode(kPilotSystem, kPilotComponent, &message, &command);
    send(message);
    homeRequested_ = true;
    Serial.println("Requested home at the Pixhawk's existing EKF origin.");
  }

  void readPixhawk() {
    mavlink_message_t message;
    mavlink_status_t parserStatus;
    // Bound each pass so continuous input cannot starve the stop command or timers.
    for (size_t count = 0; count < 256 && pixhawk_.available(); ++count) {
      if (mavlink_parse_char(MAVLINK_COMM_0, pixhawk_.read(), &message, &parserStatus)) {
        handleMessage(message);
      }
    }
  }

  void handleMessage(const mavlink_message_t &message) {
    if (message.compid != MAV_COMP_ID_AUTOPILOT1 || message.sysid == 0 ||
        (vehicleSystem_ != 0 && message.sysid != vehicleSystem_)) {
      return;
    }

    if (message.msgid == MAVLINK_MSG_ID_HEARTBEAT) {
      mavlink_heartbeat_t heartbeat;
      mavlink_msg_heartbeat_decode(&message, &heartbeat);
      if (heartbeat.type != MAV_TYPE_SUBMARINE || heartbeat.autopilot != MAV_AUTOPILOT_ARDUPILOTMEGA) {
        return;
      }
      if (vehicleSystem_ == 0) {
        Serial.printf("ArduSub connected, system %u\n", message.sysid);
      }
      vehicleSystem_ = message.sysid;
      lastVehicleHeartbeat_ = millis();
      ++heartbeatCount_;
      vehicleMode_ = heartbeat.custom_mode;
      vehicleArmed_ = (heartbeat.base_mode & MAV_MODE_FLAG_SAFETY_ARMED) != 0;
      if (state_ == State::Disarming) {
        disarmedReports_ = vehicleArmed_ ? 0 : disarmedReports_ + 1;
      }
      return;
    }

    if (vehicleSystem_ == 0) {
      return;
    }

    switch (message.msgid) {
      case MAVLINK_MSG_ID_PARAM_VALUE:
        handleParameter(message);
        break;
      case MAVLINK_MSG_ID_COMMAND_ACK:
        handleAck(message);
        break;
      case MAVLINK_MSG_ID_ATTITUDE:
        handleAttitude(message);
        break;
      case MAVLINK_MSG_ID_HOME_POSITION:
        if (state_ == State::CheckingHome) {
          haveHome_ = true;
        }
        break;
      case MAVLINK_MSG_ID_GPS_GLOBAL_ORIGIN:
        if (state_ == State::CheckingHome) {
          mavlink_msg_gps_global_origin_decode(&message, &origin_);
          haveOrigin_ = true;
        }
        break;
      case MAVLINK_MSG_ID_STATUSTEXT: {
        mavlink_statustext_t status;
        mavlink_msg_statustext_decode(&message, &status);
        Serial.printf("Pixhawk: %.*s\n", static_cast<int>(sizeof(status.text)), status.text);
        break;
      }
    }
  }

  void handleAttitude(const mavlink_message_t &message) {
    if (!needsHeading_ || (state_ != State::CheckingAttitude && state_ != State::Arming &&
        state_ != State::Running && state_ != State::NeutralAfterTurn)) {
      return;
    }
    mavlink_attitude_t attitude;
    mavlink_msg_attitude_decode(&message, &attitude);
    const uint32_t now = millis();
    const float yaw = attitude.yaw;
    if (!isfinite(yaw) || fabsf(yaw) > kPi + 0.001f) {
      rejectAttitude(now);
      return;
    }
    if (yawSamples_ != 0) {
      const uint32_t sampleGap = attitude.time_boot_ms - lastYawBootTime_;
      if (sampleGap == 0) return;
      // Positive yaw is a right turn in the MAVLink Z-down frame.
      float delta = yaw - lastYaw_;
      if (delta > kPi) delta -= kFullTurn;
      if (delta < -kPi) delta += kFullTurn;
      // Reject clock jumps, receive gaps, and implausible changes (up to 360 deg/s plus noise).
      if (sampleGap > kAttitudeTimeout || now - lastYawAt_ > kAttitudeTimeout ||
          fabsf(delta) > kMaxYawSampleDelta || fabsf(delta) > kYawTolerance + kFullTurn * sampleGap * 0.001f) {
        rejectAttitude(now);
        if (state_ != State::CheckingAttitude) return;
      } else {
        if (state_ == State::Running || state_ == State::NeutralAfterTurn) headingTravel_ += delta;
        if (state_ == State::Running && legs_[legIndex_].fullTurn) turnAngle_ += delta;
      }
    }
    lastYaw_ = yaw;
    lastYawAt_ = now;
    lastYawBootTime_ = attitude.time_boot_ms;
    if (yawSamples_ < 2) ++yawSamples_;
  }

  void rejectAttitude(uint32_t now) {
    yawSamples_ = 0;
    if (state_ != State::CheckingAttitude) {
      Serial.println("Pixhawk yaw telemetry invalid or interrupted. Disarming.");
      startDisarming(now);
    }
  }

  void handleParameter(const mavlink_message_t &message) {
    if (state_ != State::CheckingFailsafe) {
      return;
    }
    mavlink_param_value_t parameter;
    mavlink_msg_param_value_decode(&message, &parameter);
    if (!strncmp(parameter.param_id, kPilotActionParameter, sizeof(parameter.param_id))) {
      pilotAction_ = parameter.param_value;
      havePilotAction_ = true;
    } else if (!strncmp(parameter.param_id, kPilotTimeoutParameter, sizeof(parameter.param_id))) {
      pilotTimeout_ = parameter.param_value;
      havePilotTimeout_ = true;
    }
  }

  void handleAck(const mavlink_message_t &message) {
    mavlink_command_ack_t ack;
    mavlink_msg_command_ack_decode(&message, &ack);
    if ((ack.target_system && ack.target_system != kPilotSystem) ||
        (ack.target_component && ack.target_component != kPilotComponent)) {
      return;
    }
    if (state_ == State::CheckingHome && ack.command == MAV_CMD_DO_SET_HOME &&
        ack.result != MAV_RESULT_ACCEPTED && ack.result != MAV_RESULT_IN_PROGRESS) {
      Serial.printf("Pixhawk rejected home, MAV_RESULT %u\n", ack.result);
      preflightFailed(millis());
    }
    if (state_ == State::SettingMode && ack.command == MAV_CMD_DO_SET_MODE &&
        ack.result != MAV_RESULT_ACCEPTED && ack.result != MAV_RESULT_IN_PROGRESS) {
      Serial.printf("%s rejected, MAV_RESULT %u\n", modeName(requestedMode_), ack.result);
      startDisarming(millis());
    }
    if (state_ == State::Arming && ack.command == MAV_CMD_COMPONENT_ARM_DISARM) {
      if (ack.result == MAV_RESULT_ACCEPTED) {
        armAccepted_ = true;
      } else if (ack.result != MAV_RESULT_IN_PROGRESS) {
        Serial.printf("Normal arming rejected, MAV_RESULT %u\n", ack.result);
        startDisarming(millis());
      }
    }
  }

  void readConsole() {
    for (size_t count = 0; count < 64 && Serial.available(); ++count) {
      const char character = Serial.read();
      if (character == '\n' || character == '\r') {
        if (consoleOverflow_) {
          Serial.println("Command too long. Use status, prepare, start, up, up10 or stop.");
        } else if (consoleLength_ != 0) {
          consoleLine_[consoleLength_] = '\0';
          handleConsole();
        }
        consoleLength_ = 0;
        consoleOverflow_ = false;
      } else if (consoleLength_ < sizeof(consoleLine_) - 1) {
        consoleLine_[consoleLength_++] = character;
      } else {
        consoleOverflow_ = true;
      }
    }
  }

  void handleConsole() {
    const uint32_t now = millis();
    const bool shortUp = !strcmp(consoleLine_, "up");
    const bool longUp = !strcmp(consoleLine_, "up10");
    if (!strcmp(consoleLine_, "status")) {
      Serial.printf("State: %s. Pixhawk link: %s. Auto-run: %s. Startup wait: %lu s; repeat pause: %lu s.\n",
                    stateName(), linkFresh(now) ? "live" : "waiting", autoRunEnabled_ ? "on" : "off",
                    static_cast<unsigned long>(missionStartupDelayMs / 1000),
                    static_cast<unsigned long>(missionRepeatIntervalMs / 1000));
      if (vehicleSystem_ != 0) {
        Serial.printf("Last heartbeat: system %u, mode %lu, %s, age %lu ms\n", vehicleSystem_,
                      static_cast<unsigned long>(vehicleMode_), vehicleArmed_ ? "armed" : "disarmed",
                      static_cast<unsigned long>(now - lastVehicleHeartbeat_));
        Serial.printf("Pixhawk flight mode: %s (%lu)\n", modeName(vehicleMode_),
                      static_cast<unsigned long>(vehicleMode_));
      }
    } else if (!strcmp(consoleLine_, "auto")) {
      autoRunEnabled_ = true;
      nextAutoStartAt_ = now;
      startupDelayPending_ = missionStartupDelayMs != 0;
      startupDelayStarted_ = false;
      Serial.printf("Auto-run enabled. Waiting %lu seconds after the Pixhawk link is live.\n",
                    static_cast<unsigned long>(missionStartupDelayMs / 1000));
    } else if (!strcmp(consoleLine_, "start") || !strcmp(consoleLine_, "prepare") ||
               shortUp || longUp) {
      if (state_ != State::Idle || !linkFresh(now) || vehicleArmed_) {
        Serial.println("Preparation requires idle state and a fresh, disarmed ArduSub heartbeat.");
        return;
      }
      // Explicit serial requests are one-shot actions. Send the auto command to resume repetition.
      autoRunEnabled_ = false;
      Serial.println("Manual request accepted. Auto-run is disabled for this session.");
      runAfterPreparation_ = strcmp(consoleLine_, "prepare") != 0;
      currentSequenceAuto_ = false;
      repeatAfterDisarm_ = false;
      requestedMode_ = shortUp || longUp ? kStabilizeMode : missionMode;
      needsHeading_ = missionNeedsHeading && !shortUp && !longUp;
      legs_ = kLegs;
      legCount_ = kLegCount;
      if (shortUp || longUp) {
        legs_ = longUp ? &kUp10Leg : &kUpLeg;
        legCount_ = 1;
      }
      havePilotAction_ = false;
      havePilotTimeout_ = false;
      enter(State::CheckingFailsafe, now);
      requestFailsafe(now);
      Serial.println("Checking Pixhawk pilot failsafe settings.");
    } else if (!strcmp(consoleLine_, "stop")) {
      autoRunEnabled_ = false;
      repeatAfterDisarm_ = false;
      if (state_ == State::Idle) {
        Serial.println("Auto-run disabled. Mission remains idle.");
      } else if (vehicleSystem_ == 0) {
        Serial.println("Auto-run disabled, but no Pixhawk is detected. Use the independent propulsion stop if needed.");
      } else if (state_ != State::Disarming) {
        Serial.println("Stop requested. Disarming and disabling repeat.");
        startDisarming(now);
      }
    } else {
      Serial.println("Commands: status, auto, prepare, start, up, up10, stop");
    }
  }

  void startDisarming(uint32_t now, bool sequenceCompleted = false) {
    repeatAfterDisarm_ = sequenceCompleted && autoRunEnabled_ && missionRepeatEnabled;
    if (sequenceCompleted && !missionRepeatEnabled) {
      autoRunEnabled_ = false;
      Serial.println("Sequence finished. Repeat is disabled; awaiting a new Start.");
    }
    if (!sequenceCompleted && autoRunEnabled_) {
      autoRunEnabled_ = false;
      Serial.println("Automatic start/repeat stopped after an interrupted or failed sequence.");
    }
    currentSequenceAuto_ = false;
    enter(State::Disarming, now);
    disarmedReports_ = 0;
    sendPilot(0, kNeutralHeave);
    sendCommand(MAV_CMD_COMPONENT_ARM_DISARM, 0);
    // Stop streaming pilot frames so a failed disarm can still trip the pilot failsafe.
    lastRequestSent_ = now;
  }

  void startArming(uint32_t now) {
    enter(State::Arming, now);
    commandHeartbeatCount_ = heartbeatCount_;
    armAccepted_ = false;
    sendPilot(0, kNeutralHeave);
    sendCommand(MAV_CMD_COMPONENT_ARM_DISARM, 1);
    Serial.println("Requesting normal arming.");
  }

  void preflightFailed(uint32_t now) {
    if (autoRunEnabled_) {
      autoRunEnabled_ = false;
      Serial.println("Automatic start/repeat stopped after a preflight failure. Correct the issue, then press Start again.");
    }
    currentSequenceAuto_ = false;
    repeatAfterDisarm_ = false;
    enter(State::Idle, now);
  }

  void startLeg(uint32_t now) {
    const Leg &leg = legs_[legIndex_];
    if (leg.fullTurn) {
      // The latest accepted yaw is the baseline. Samples from earlier legs add no progress.
      turnAngle_ = 0;
      runStarted_ = now;
      legEndsAt_ = 0;
    }
    legEndsAt_ += leg.durationMs;
    if (now - runStarted_ >= legEndsAt_) {
      Serial.println("Missed a complete movement window. Disarming.");
      startDisarming(now);
      return;
    }
    if (leg.headingLock) {
      Serial.printf("Running: %s (holding %.1f deg from start)\n", leg.name,
                    headingTarget_ * (180.0f / kPi));
    } else {
      Serial.printf("Running: %s\n", leg.name);
    }
    lastPilotSent_ = now - kPilotInterval;
  }

  void advanceLeg(uint32_t now) {
    const Leg &completed = legs_[legIndex_];
    if (completed.fullTurn) {
      headingTarget_ += completed.turnTarget;
    } else if (completed.yaw != 0) {
      headingTarget_ = headingTravel_;
    }
    const bool completedTurn = completed.fullTurn;
    if (++legIndex_ == legCount_) {
      Serial.println("Sequence finished. Disarming.");
      startDisarming(now, true);
    } else if (completedTurn) {
      // Give Pixhawk a neutral pilot interval before the next input and timing window.
      sendPilot(0, kNeutralHeave);
      lastPilotSent_ = now;
      enter(State::NeutralAfterTurn, now);
    } else {
      startLeg(now);
    }
  }

  float turnError(const Leg &leg) const {
    return leg.turnTarget - turnAngle_;
  }

  int16_t turnPilotInput(const Leg &leg) const {
    const float error = turnError(leg);
    const int16_t maxInput = abs(leg.yaw);
    const int16_t minInput = maxInput < kYawTaperFloor ? maxInput : kYawTaperFloor;
    const float fraction = fabsf(error) / kYawSlowdown;
    const int16_t tapered = fraction >= 1.0f ? maxInput : roundf(maxInput * fraction);
    const int16_t input = tapered < minInput ? minInput : tapered;
    return error > 0 ? input : -input;
  }

  int16_t headingHoldInput() const {
    float error = headingTarget_ - headingTravel_;
    while (error > kPi) error -= kFullTurn;
    while (error < -kPi) error += kFullTurn;
    const float input = roundf(error * kHeadingHoldGain);
    if (input > kHeadingHoldMaxInput) return kHeadingHoldMaxInput;
    if (input < -kHeadingHoldMaxInput) return -kHeadingHoldMaxInput;
    return static_cast<int16_t>(input);
  }

  void updateSequence(uint32_t now) {
    if (state_ == State::Idle) {
      if (autoRunEnabled_ && linkFresh(now) && vehicleArmed_) {
        autoRunEnabled_ = false;
        Serial.println("Auto-start canceled because the Pixhawk was already armed. Disarm it, then send auto to resume.");
      } else if (autoRunEnabled_ && linkFresh(now)) {
        if (startupDelayPending_) {
          if (!startupDelayStarted_) {
            startupDelaySince_ = now;
            startupDelayStarted_ = true;
            Serial.printf("Pixhawk heartbeat is live and disarmed. Waiting %lu seconds for startup.\n",
                          static_cast<unsigned long>(missionStartupDelayMs / 1000));
          } else if (now - startupDelaySince_ >= missionStartupDelayMs) {
            startupDelayPending_ = false;
            startupDelayStarted_ = false;
            Serial.println("Pixhawk startup wait complete.");
          }
        }
        if (!startupDelayPending_ && static_cast<int32_t>(now - nextAutoStartAt_) >= 0) {
          startAutomaticSequence(now);
        }
      } else if (autoRunEnabled_ && startupDelayPending_ && startupDelayStarted_) {
        startupDelayStarted_ = false;
        Serial.println("Pixhawk link dropped during startup wait. The timer will restart when the link returns.");
      }
      return;
    }
    if (state_ == State::Disarming) {
      if (disarmedReports_ >= 2) {
        enter(State::Idle, now);
        if (repeatAfterDisarm_ && autoRunEnabled_) {
          nextAutoStartAt_ = now + missionRepeatIntervalMs;
          repeatAfterDisarm_ = false;
          Serial.printf("Disarmed. Next sequence starts in %lu seconds.\n",
                        static_cast<unsigned long>(missionRepeatIntervalMs / 1000));
        } else {
          repeatAfterDisarm_ = false;
          Serial.println("Disarmed. Awaiting a new start.");
        }
      } else if (now - lastRequestSent_ >= kRetryInterval) {
        sendCommand(MAV_CMD_COMPONENT_ARM_DISARM, 0);
        lastRequestSent_ = now;
      }
      return;
    }
    if (!linkFresh(now)) {
      Serial.println("Pixhawk heartbeat lost. Disarming.");
      startDisarming(now);
      return;
    }
    const bool executing = state_ == State::Running || state_ == State::NeutralAfterTurn;
    if (needsHeading_ && (state_ == State::Arming || executing) && !attitudeFresh(now)) {
      Serial.println("Pixhawk yaw telemetry lost. Disarming.");
      startDisarming(now);
      return;
    }
    if (executing) {
      if (!vehicleArmed_ || vehicleMode_ != requestedMode_) {
        Serial.println("Vehicle armed state or mode changed. Disarming.");
        startDisarming(now);
        return;
      }
      if (now - lastPilotSent_ > kMaxPilotGap || now - lastPilotSent_ >= pilotTimeout_ * 1000.0f) {
        Serial.println("Pilot stream deadline missed. Disarming.");
        startDisarming(now);
        return;
      }
    }

    switch (state_) {
      case State::CheckingFailsafe:
        if (vehicleArmed_) {
          Serial.println("Pixhawk armed outside this sequence. Disarming.");
          startDisarming(now);
        } else if (havePilotAction_ && havePilotTimeout_) {
          if (pilotAction_ != 2 || !(pilotTimeout_ >= 0.1f && pilotTimeout_ <= 3.0f)) {
            Serial.println("Start blocked. Set FS_PILOT_INPUT=2 and FS_PILOT_TIMEOUT to 0.1-3.0 s.");
            preflightFailed(now);
            return;
          }
          Serial.printf("Pilot failsafe is set to disarm after %.2f s. Checking home.\n", pilotTimeout_);
          haveHome_ = false;
          haveOrigin_ = false;
          homeRequested_ = false;
          enter(State::CheckingHome, now);
          requestHome(now);
        } else if (now - stateSince_ >= kCommandTimeout) {
          Serial.println("Start blocked. Pixhawk did not return the pilot failsafe settings.");
          preflightFailed(now);
        } else if (now - lastRequestSent_ >= kRetryInterval) {
          requestFailsafe(now);
        }
        break;

      case State::CheckingHome:
        if (vehicleArmed_) {
          Serial.println("Pixhawk armed outside this sequence. Disarming.");
          startDisarming(now);
        } else if (haveHome_) {
          enter(State::SettingMode, now);
          commandHeartbeatCount_ = heartbeatCount_;
          sendCommand(MAV_CMD_DO_SET_MODE, MAV_MODE_FLAG_CUSTOM_MODE_ENABLED, requestedMode_);
          Serial.printf("Home confirmed. Requesting %s.\n", modeName(requestedMode_));
        } else if (now - stateSince_ >= kCommandTimeout) {
          Serial.println("Home unconfirmed. Check the Pixhawk's GPS-free EKF origin.");
          preflightFailed(now);
        } else if (haveOrigin_ && !homeRequested_ && now - stateSince_ >= kOriginWait) {
          setHomeFromOrigin();
        } else if (now - lastRequestSent_ >= kRetryInterval) {
          requestHome(now);
        }
        break;

      case State::SettingMode:
        if (vehicleArmed_ || now - stateSince_ >= kCommandTimeout) {
          Serial.printf("Could not confirm disarmed %s. Disarming.\n", modeName(requestedMode_));
          startDisarming(now);
        } else if (heartbeatCount_ != commandHeartbeatCount_ && vehicleMode_ == requestedMode_) {
          if (needsHeading_) {
            yawSamples_ = 0;
            enter(State::CheckingAttitude, now);
            requestAttitude(now);
            Serial.println("Waiting for Pixhawk yaw telemetry.");
          } else if (runAfterPreparation_) {
            startArming(now);
          } else {
            enter(State::Idle, now);
            Serial.printf("%s confirmed. Pixhawk remains disarmed.\n", modeName(vehicleMode_));
          }
        }
        break;

      case State::CheckingAttitude:
        if (vehicleArmed_ || vehicleMode_ != requestedMode_) {
          Serial.println("Vehicle armed state or mode changed while checking yaw. Disarming.");
          startDisarming(now);
        } else if (now - stateSince_ >= kCommandTimeout) {
          Serial.println("Preparation blocked. Pixhawk did not provide live yaw telemetry.");
          preflightFailed(now);
        } else if (attitudeFresh(now)) {
          Serial.printf("Live Pixhawk yaw confirmed: %.1f degrees.\n", lastYaw_ * (180.0f / kPi));
          if (runAfterPreparation_) {
            startArming(now);
          } else {
            enter(State::Idle, now);
            Serial.printf("%s confirmed. Pixhawk remains disarmed.\n", modeName(vehicleMode_));
          }
        } else if (now - lastRequestSent_ >= kRetryInterval) {
          requestAttitude(now);
        }
        break;

      case State::Arming:
        if (vehicleMode_ != requestedMode_ || now - stateSince_ >= kCommandTimeout) {
          Serial.printf("Could not confirm normal arming in %s. Disarming.\n", modeName(requestedMode_));
          startDisarming(now);
        } else if (armAccepted_ && vehicleArmed_ && heartbeatCount_ != commandHeartbeatCount_) {
          enter(State::Running, now);
          runStarted_ = now;
          legIndex_ = 0;
          legEndsAt_ = 0;
          headingTravel_ = 0;
          headingTarget_ = 0;
          startLeg(now);
        }
        break;

      case State::Running: {
        const Leg &leg = legs_[legIndex_];
        const bool expired = now - runStarted_ >= legEndsAt_;
        if (leg.fullTurn) {
          if (expired) {
            Serial.printf("%s timed out. Disarming.\n", leg.name);
            startDisarming(now);
          } else if (fabsf(turnError(leg)) <= kYawTolerance) {
            Serial.printf("%s reached its target.\n", leg.name);
            advanceLeg(now);
          }
        } else if (expired) {
          advanceLeg(now);
        }
        break;
      }

      case State::NeutralAfterTurn:
        if (now - stateSince_ >= kPilotInterval) {
          enter(State::Running, now);
          runStarted_ = now;
          legEndsAt_ = 0;
          startLeg(now);
        }
        break;

      case State::Idle:
      case State::Disarming:
        break;
    }
  }

  void startAutomaticSequence(uint32_t now) {
    currentSequenceAuto_ = true;
    repeatAfterDisarm_ = false;
    runAfterPreparation_ = true;
    requestedMode_ = missionMode;
    needsHeading_ = missionNeedsHeading;
    legs_ = kLegs;
    legCount_ = kLegCount;
    havePilotAction_ = false;
    havePilotTimeout_ = false;
    enter(State::CheckingFailsafe, now);
    requestFailsafe(now);
    Serial.println("Sequence start: checking Pixhawk failsafe settings.");
  }
};

AuvPilot pilot;
}

void setup() {
  pilot.begin();
}

void loop() {
  pilot.update();
  delay(1);
}
