/*
  ESP32 + L298N motor driver, controlled via Supabase.

  Matches the ACTUAL existing table in your Supabase project (verified via MCP,
  not assumed):

    public.car_commands
      id          integer   (single fixed row, id = 1)
      direction   text      default 'stop'   -- observed value: 'forward'
      speed       integer   default 150      -- observed value: 150
      updated_at  timestamptz

  Confirmed RLS policies on this table (via pg_policies):
    - "anon can read car_commands"   SELECT, roles={anon}, qual=true
    - "anon can update car_commands" UPDATE, roles={anon}, qual=true, with_check=true
  There is no INSERT policy — this is a single row you UPDATE, not a log
  you append to. The code below only ever reads/writes id=1.

  No "direction" CHECK constraint exists on this column in the database, so
  the database itself will not stop you from writing an unexpected string —
  the ESP32 code below only recognizes forward/backward/left/right/stop and
  falls back to stop() for anything else it doesn't recognize.

  PWM API: CONFIRMED via your compiler output that you're on Arduino-ESP32
  core v3.x (ledcSetup/ledcAttachPin errored as undeclared). This version
  uses the v3.x API instead: ledcAttach(pin, freq, resolution) and
  ledcWrite(pin, duty) — both addressed by GPIO pin number directly, no
  separate channel number.

  ASSUMPTIONS (verify against your own hardware before trusting this):
  - L298N wired: IN1/IN2 = left motor direction, IN3/IN4 = right motor direction,
    ENA = left motor PWM enable, ENB = right motor PWM enable.
  - client.setInsecure() is used to skip TLS cert validation — simplest to get
    working, but not something to leave as-is in a production/public device.

  Libraries required (install via Library Manager):
  - ArduinoJson (by Benoit Blanchon)
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// ---------- CONFIG: fill these in ----------
const char* WIFI_SSID     = "YOUR_WIFI_SSID";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

const char* SUPABASE_URL      = "https://YOUR_PROJECT_REF.supabase.co"; // no trailing slash
const char* SUPABASE_ANON_KEY = "YOUR_SUPABASE_ANON_KEY";
// --------------------------------------------

const unsigned long POLL_INTERVAL_MS = 500;
unsigned long lastPoll = 0;
String lastDirection = "stop";
int lastSpeed = 150;

// ---- L298N pin mapping (verify against your wiring) ----
const int IN1 = 27; // left motor dir
const int IN2 = 26;
const int IN3 = 25; // right motor dir
const int IN4 = 33;
const int ENA = 14; // left motor PWM
const int ENB = 32; // right motor PWM

const int PWM_FREQ = 5000;
const int PWM_RES  = 8; // 8-bit: 0-255, matches car_commands.speed convention seen in DB (150)

void setup() {
  Serial.begin(115200);

  pinMode(IN1, OUTPUT);
  pinMode(IN2, OUTPUT);
  pinMode(IN3, OUTPUT);
  pinMode(IN4, OUTPUT);

  // core v3.x: attach PWM directly to the pin, no separate channel number
  ledcAttach(ENA, PWM_FREQ, PWM_RES);
  ledcAttach(ENB, PWM_FREQ, PWM_RES);

  stopMotors();

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to WiFi");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nConnected. IP: " + WiFi.localIP().toString());
}

void loop() {
  if (millis() - lastPoll >= POLL_INTERVAL_MS) {
    lastPoll = millis();
    String dir; int spd;
    if (fetchCarCommand(dir, spd)) {
      if (dir != lastDirection || spd != lastSpeed) {
        Serial.println("New command: dir=" + dir + " speed=" + String(spd));
        applyCommand(dir, spd);
        lastDirection = dir;
        lastSpeed = spd;
      }
    }
  }
}

// Reads the single row (id=1) from car_commands: {"direction":"forward","speed":150}
bool fetchCarCommand(String &directionOut, int &speedOut) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure(); // see caveat in header comment

  HTTPClient https;
  String url = String(SUPABASE_URL) +
               "/rest/v1/car_commands?select=direction,speed&id=eq.1";

  if (!https.begin(client, url)) {
    Serial.println("Unable to connect");
    return false;
  }

  https.addHeader("apikey", SUPABASE_ANON_KEY);
  https.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);

  int httpCode = https.GET();
  bool ok = false;

  if (httpCode == 200) {
    String payload = https.getString();
    // payload looks like: [{"direction":"forward","speed":150}]
    StaticJsonDocument<256> doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (!err && doc.size() > 0) {
      directionOut = doc[0]["direction"].as<String>();
      speedOut = doc[0]["speed"].as<int>();
      ok = true;
    } else if (err) {
      Serial.println("JSON parse error: " + String(err.c_str()));
    }
  } else {
    Serial.println("HTTP error: " + String(httpCode));
  }

  https.end();
  return ok;
}

void applyCommand(const String& dir, int speed) {
  // Unrecognized direction strings fall through to stop() rather than being
  // guessed at — there's no DB constraint enforcing the allowed values.
  if (dir == "forward")       { motorLeft(1,  speed); motorRight(1,  speed); }
  else if (dir == "backward") { motorLeft(-1, speed); motorRight(-1, speed); }
  else if (dir == "left")     { motorLeft(-1, speed); motorRight(1,  speed); }
  else if (dir == "right")    { motorLeft(1,  speed); motorRight(-1, speed); }
  else                        { stopMotors(); }
}

void motorLeft(int dir, int speed) {
  digitalWrite(IN1, dir > 0 ? HIGH : LOW);
  digitalWrite(IN2, dir > 0 ? LOW  : HIGH);
  ledcWrite(ENA, dir == 0 ? 0 : constrain(speed, 0, 255));
}

void motorRight(int dir, int speed) {
  digitalWrite(IN3, dir > 0 ? HIGH : LOW);
  digitalWrite(IN4, dir > 0 ? LOW  : HIGH);
  ledcWrite(ENB, dir == 0 ? 0 : constrain(speed, 0, 255));
}

void stopMotors() {
  digitalWrite(IN1, LOW);
  digitalWrite(IN2, LOW);
  digitalWrite(IN3, LOW);
  digitalWrite(IN4, LOW);
  ledcWrite(ENA, 0);
  ledcWrite(ENB, 0);
}
// Note: stopMotors() is called directly from setup() and from applyCommand()'s
// fallback branch — it does not go through motorLeft()/motorRight().
