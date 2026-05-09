/*
 * StackChan voice bridge:
 *   - BLE GATT server for Wi-Fi provisioning from the iOS app
 *   - TCP server (port 4444) streaming 16 kHz / 16-bit / mono PCM both ways
 *   - Avatar UI for status display
 */

#include <Arduino.h>
#include <Avatar.h>
#include <M5StackChan.h>
#include <Preferences.h>
#include <WiFi.h>

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>

using namespace m5avatar;

namespace {

constexpr char kSvcUuid[]    = "5a6b7c8d-1111-2222-3333-444455556666";
constexpr char kCharSsid[]   = "5a6b7c8d-1111-2222-3333-444455556667";
constexpr char kCharPass[]   = "5a6b7c8d-1111-2222-3333-444455556668";
constexpr char kCharStatus[] = "5a6b7c8d-1111-2222-3333-444455556669";
constexpr char kCharCommit[] = "5a6b7c8d-1111-2222-3333-44445555666a";

constexpr uint16_t kTcpPort           = 4444;
constexpr uint32_t kMicSampleRate     = 16000;
constexpr uint32_t kSpeakerSampleRate = 16000;  // iOS resamples VOICEVOX 24k→16k
constexpr size_t   kMicChunkFrames    = 320;     // 20 ms @ 16 kHz
constexpr uint8_t  kFrameAudio     = 0x01;
constexpr uint8_t  kFrameText      = 0x02;

Avatar avatar;
Preferences prefs;

String pendingSsid;
String pendingPass;
volatile bool commitRequested = false;

BLECharacteristic* statusChar = nullptr;
WiFiServer tcpServer(kTcpPort);
WiFiClient tcpClient;

enum class Phase { BleProvision, WifiConnecting, WifiReady, ClientConnected };
Phase phase = Phase::BleProvision;

// ─── Scrolling speech-balloon text ──────────────────────────────────────
// Long replies don't fit in the avatar's speech balloon, so we hold the
// full text and slide a window over it character-by-character (UTF-8 safe).
String fullSpeech;
size_t scrollByteOffset = 0;
uint32_t lastScrollAt = 0;
constexpr size_t   kScrollWindowChars   = 12;     // visible chars in balloon
constexpr uint32_t kScrollIntervalMs    = 380;    // step interval
constexpr uint32_t kScrollHoldEndMs     = 1500;   // pause when fully shown
constexpr uint32_t kScrollHoldStartMs   = 700;    // pause at start of message
constexpr const char* kScrollPad        = "  ";   // 2-space padding both sides

static inline size_t utf8CharLen(uint8_t b) {
  if (b < 0x80)            return 1;
  if ((b & 0xE0) == 0xC0)  return 2;
  if ((b & 0xF0) == 0xE0)  return 3;
  if ((b & 0xF8) == 0xF0)  return 4;
  return 1;
}

// Walk forward `chars` UTF-8 codepoints from `start`. Returns byte index.
static size_t walkUtf8(const String& s, size_t start, size_t chars) {
  size_t i = start;
  size_t cnt = 0;
  while (i < s.length() && cnt < chars) {
    i += utf8CharLen((uint8_t)s[i]);
    cnt++;
  }
  return i;
}

static size_t countUtf8Chars(const String& s) {
  size_t cnt = 0, i = 0;
  while (i < s.length()) { i += utf8CharLen((uint8_t)s[i]); cnt++; }
  return cnt;
}

void setStatusLine(const String& msg) {
  // Status messages are short — show as-is, no scrolling.
  fullSpeech = "";
  scrollByteOffset = 0;
  avatar.setSpeechText(msg.c_str());
}

void setScrollingSpeech(const String& msg) {
  // Pad both ends so the first and last visible chars don't get clipped by
  // the speech-balloon's left/right border padding.
  fullSpeech = String(kScrollPad) + msg + String(kScrollPad);
  scrollByteOffset = 0;
  lastScrollAt = millis() + kScrollHoldStartMs;
  size_t end = walkUtf8(fullSpeech, 0, kScrollWindowChars);
  String window = fullSpeech.substring(0, end);
  avatar.setSpeechText(window.c_str());
}

void updateScroll() {
  if (fullSpeech.length() == 0) return;
  uint32_t now = millis();
  if ((int32_t)(now - lastScrollAt) < (int32_t)kScrollIntervalMs) return;

  size_t totalChars = countUtf8Chars(fullSpeech);
  if (totalChars <= kScrollWindowChars) return;  // fits, nothing to scroll

  // Advance one UTF-8 char.
  size_t newOffset = scrollByteOffset + utf8CharLen((uint8_t)fullSpeech[scrollByteOffset]);
  size_t end = walkUtf8(fullSpeech, newOffset, kScrollWindowChars);

  // If we've reached the tail (window end == string end), pause longer then loop.
  if (end >= fullSpeech.length()) {
    lastScrollAt = now + kScrollHoldEndMs;
    scrollByteOffset = 0;          // wrap around
    end = walkUtf8(fullSpeech, 0, kScrollWindowChars);
    String window = fullSpeech.substring(0, end);
    avatar.setSpeechText(window.c_str());
    return;
  }

  scrollByteOffset = newOffset;
  lastScrollAt = now;
  String window = fullSpeech.substring(scrollByteOffset, end);
  avatar.setSpeechText(window.c_str());
}

void notifyStatus(const String& msg) {
  if (statusChar) {
    statusChar->setValue(msg.c_str());
    statusChar->notify();
  }
}

class SsidCb : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override { pendingSsid = String(c->getValue().c_str()); }
};
class PassCb : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override { pendingPass = String(c->getValue().c_str()); }
};
class CommitCb : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic*) override { commitRequested = true; }
};

void startBle() {
  BLEDevice::init("StackChan");
  BLEServer* server = BLEDevice::createServer();
  BLEService* svc = server->createService(kSvcUuid);

  auto* ssidC = svc->createCharacteristic(kCharSsid, BLECharacteristic::PROPERTY_WRITE);
  ssidC->setCallbacks(new SsidCb());

  auto* passC = svc->createCharacteristic(kCharPass, BLECharacteristic::PROPERTY_WRITE);
  passC->setCallbacks(new PassCb());

  auto* commitC = svc->createCharacteristic(kCharCommit, BLECharacteristic::PROPERTY_WRITE);
  commitC->setCallbacks(new CommitCb());

  statusChar = svc->createCharacteristic(
      kCharStatus,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  statusChar->setValue("idle");

  svc->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(kSvcUuid);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

bool tryConnect(const String& ssid, const String& pass, uint32_t timeoutMs = 15000) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs) {
    delay(200);
  }
  return WiFi.status() == WL_CONNECTED;
}

void persistCreds(const String& ssid, const String& pass) {
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
}

bool loadCreds(String& ssid, String& pass) {
  prefs.begin("wifi", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  prefs.end();
  return ssid.length() > 0;
}

// ─── Lip sync ────────────────────────────────────────────────────────────
// Drive the avatar mouth with a quasi-natural envelope while audio is being
// played, and close it when silent. Updated every loop() iteration.
uint32_t lastMouthAt = 0;
constexpr uint32_t kMouthIntervalMs = 50;

void updateLipSync() {
  uint32_t now = millis();
  if (now - lastMouthAt < kMouthIntervalMs) return;
  lastMouthAt = now;
  if (M5.Speaker.isPlaying()) {
    // Pseudo-syllable rhythm: combine two sines + jitter.
    float t = now * 0.001f;
    float r = 0.5f + 0.35f * sinf(t * 11.0f) + 0.15f * sinf(t * 19.0f);
    if (r < 0.0f) r = 0.0f;
    if (r > 1.0f) r = 1.0f;
    avatar.setMouthOpenRatio(r);
  } else {
    avatar.setMouthOpenRatio(0.0f);
  }
}

// ─── Idle / talking head motion ──────────────────────────────────────────
uint32_t nextMotionAt = 0;
bool motionEnabled = false;

void updateMotion() {
  if (!motionEnabled) return;
  uint32_t now = millis();
  if (now < nextMotionAt) return;

  // Servo PWM current spikes share the same 5 V rail as the audio amp on
  // CoreS3 — moving the head WHILE TTS is playing causes audible volume
  // dips/swells. So idle-only motion: skip while audio is playing.
  if (M5.Speaker.isPlaying()) {
    nextMotionAt = now + 500;   // re-check soon after playback ends
    return;
  }

  // Idle: subtle look-around every few seconds.
  float x = (random(-50, 51)) / 100.0f;   // -0.5 .. 0.5
  float y = (random(-20, 30)) / 100.0f;
  M5StackChan.Motion.lookAtNormalized(x, y, 350);
  nextMotionAt = now + random(3500, 7000);
}

void initAudio() {
  auto micCfg = M5.Mic.config();
  micCfg.sample_rate = kMicSampleRate;
  micCfg.stereo = false;
  M5.Mic.config(micCfg);

  auto spkCfg = M5.Speaker.config();
  spkCfg.sample_rate = kSpeakerSampleRate;
  spkCfg.stereo = false;
  M5.Speaker.config(spkCfg);

  M5.Mic.begin();
  M5.Speaker.begin();
  // Effective volume = master × per-channel / 255. Lock both to known values.
  M5.Speaker.setVolume(50);                   // master, 0–255
  M5.Speaker.setChannelVolume(0, 255);        // ch0 used by playRaw(channel=0)
  M5.Speaker.setAllChannelVolume(255);        // belt + braces
}

bool readExact(WiFiClient& c, uint8_t* buf, size_t n, uint32_t timeoutMs = 2000) {
  size_t got = 0;
  uint32_t start = millis();
  while (got < n) {
    if (!c.connected()) return false;
    int r = c.read(buf + got, n - got);
    if (r > 0) { got += r; start = millis(); }
    else if ((millis() - start) > timeoutMs) return false;
    else delay(1);
  }
  return true;
}

bool writeFrame(WiFiClient& c, uint8_t type, const uint8_t* payload, size_t len) {
  uint8_t hdr[3] = { (uint8_t)(len & 0xff), (uint8_t)((len >> 8) & 0xff), type };
  if (c.write(hdr, 3) != 3) return false;
  size_t written = 0;
  while (written < len) {
    int w = c.write(payload + written, len - written);
    if (w <= 0) return false;
    written += w;
  }
  return true;
}

void sendMicChunk() {
  // CoreS3 では Mic と Speaker が ES8311 を共有しているため、
  // 再生中はマイク録音をスキップしてエコー/干渉を回避する。
  if (M5.Speaker.isPlaying()) return;
  static int16_t buf[kMicChunkFrames];
  if (!M5.Mic.record(buf, kMicChunkFrames, kMicSampleRate)) return;
  writeFrame(tcpClient, kFrameAudio, reinterpret_cast<uint8_t*>(buf),
             kMicChunkFrames * sizeof(int16_t));
}

// M5Unified::Speaker::playRaw(int16_t*, ...) does NOT copy the buffer — it
// only stores the pointer in its internal play queue (which is shallow,
// typically 2 deep per channel). To play long audio reliably we send LARGE
// chunks (~1 s each) so we only enqueue 1–2 buffers at a time. Each ring slot
// needs to be big enough to hold one such chunk, and we keep enough slots so
// that by the time we wrap around, the oldest slot has long finished playing.
// 2 slots × ~64 KB = ~128 KB. Each slot holds the maximum uint16-len payload
// (~1.35 s of 24 kHz Int16 mono audio). Ring of 2 is enough because M5Unified's
// per-channel queue is only depth 2, and iOS paces sends at realtime.
constexpr size_t kAudioRingSlots = 2;
constexpr size_t kAudioSlotBytes = 65535;
alignas(4) static int16_t audioRing[kAudioRingSlots][kAudioSlotBytes / sizeof(int16_t) + 1];
static size_t audioRingNext = 0;

void handleIncoming() {
  if (tcpClient.available() < 3) return;

  uint8_t hdr[3];
  if (!readExact(tcpClient, hdr, 3)) { tcpClient.stop(); return; }
  uint16_t len = hdr[0] | (uint16_t(hdr[1]) << 8);
  uint8_t  type = hdr[2];
  if (len == 0) return;
  if (len > kAudioSlotBytes) { tcpClient.stop(); return; }

  if (type == kFrameAudio) {
    int16_t* slot = audioRing[audioRingNext];
    audioRingNext = (audioRingNext + 1) % kAudioRingSlots;
    if (!readExact(tcpClient, reinterpret_cast<uint8_t*>(slot), len)) {
      tcpClient.stop();
      return;
    }
    size_t samples = len / sizeof(int16_t);
    // Do NOT call setVolume per-chunk — it appears to reset M5Unified's
    // internal I2S/fade state, causing audible amplitude glitches at the
    // start of consecutive playRaw chunks. Volume is set once in initAudio().
    M5.Speaker.playRaw(slot, samples, kSpeakerSampleRate,
                       /*stereo=*/false, /*repeat=*/1,
                       /*channel=*/0, /*stop_current_sound=*/false);
    // Diagnostic: dump RMS/peak so we can correlate with iOS-side numbers.
    int64_t sumSq = 0;
    int16_t  peak  = 0;
    for (size_t i = 0; i < samples; ++i) {
      int32_t v = slot[i];
      sumSq += (int64_t)v * v;
      int16_t a = v < 0 ? (int16_t)-v : v;
      if (a > peak) peak = a;
    }
    int rms = samples > 0 ? (int)sqrt((double)sumSq / (double)samples) : 0;
    Serial.printf("[playRaw] %u samples  peak=%d  rms=%d\n",
                  (unsigned)samples, (int)peak, rms);
  } else {
    static uint8_t textBuf[1024];
    // Read everything (drain), but only keep up to textBuf bytes for display.
    size_t got = 0;
    while (got < len) {
      size_t toRead = len - got;
      if (toRead > sizeof(textBuf) - (got < sizeof(textBuf) ? got : 0)) {
        // Past textBuf capacity — drain into a scratch byte.
        uint8_t scratch;
        if (!readExact(tcpClient, &scratch, 1)) { tcpClient.stop(); return; }
        got++;
      } else {
        if (!readExact(tcpClient, textBuf + got, toRead)) { tcpClient.stop(); return; }
        got += toRead;
      }
    }
    if (type == kFrameText) {
      size_t displayLen = len > sizeof(textBuf) ? sizeof(textBuf) : len;
      String s((const char*)textBuf, displayLen);
      setScrollingSpeech(s);  // long replies scroll across the balloon
    }
  }
}

}  // namespace

void setup() {
  M5StackChan.begin();
  M5.Display.setRotation(1);

  avatar.init();
  avatar.setSpeechFont(&fonts::lgfxJapanGothicP_16);
  setStatusLine("starting...");

  // Power up servos and prime random generator for natural idle motion.
  M5StackChan.setServoPowerEnabled(true);
  delay(100);
  randomSeed(esp_random());
  motionEnabled = true;
  M5StackChan.Motion.goHome(400);
  nextMotionAt = millis() + 2000;

  initAudio();

  String ssid, pass;
  if (loadCreds(ssid, pass)) {
    setStatusLine("Wi-Fi reconnect");
    if (tryConnect(ssid, pass)) {
      phase = Phase::WifiReady;
      tcpServer.begin();
      setStatusLine(String("IP: ") + WiFi.localIP().toString());
      return;
    }
  }

  startBle();
  setStatusLine("BLE: pair from iOS");
}

void loop() {
  M5.update();
  M5StackChan.update();
  updateScroll();
  updateLipSync();
  updateMotion();

  switch (phase) {
    case Phase::BleProvision: {
      if (commitRequested) {
        commitRequested = false;
        if (pendingSsid.length() == 0) {
          notifyStatus("error: empty ssid");
          break;
        }
        notifyStatus("connecting");
        setStatusLine("Wi-Fi: " + pendingSsid);
        phase = Phase::WifiConnecting;
        if (tryConnect(pendingSsid, pendingPass)) {
          persistCreds(pendingSsid, pendingPass);
          tcpServer.begin();
          String ip = WiFi.localIP().toString();
          notifyStatus(String("ok:") + ip);
          setStatusLine("IP: " + ip);
          phase = Phase::WifiReady;
          BLEDevice::stopAdvertising();
        } else {
          notifyStatus("error: wifi failed");
          setStatusLine("Wi-Fi failed");
          phase = Phase::BleProvision;
        }
      }
      break;
    }
    case Phase::WifiConnecting:
      break;
    case Phase::WifiReady: {
      WiFiClient c = tcpServer.accept();
      if (c) {
        tcpClient = c;
        tcpClient.setNoDelay(true);
        phase = Phase::ClientConnected;
        setStatusLine("Connected");
      }
      break;
    }
    case Phase::ClientConnected: {
      if (!tcpClient.connected()) {
        tcpClient.stop();
        phase = Phase::WifiReady;
        setStatusLine("Client gone");
        break;
      }
      handleIncoming();
      sendMicChunk();
      break;
    }
  }

  delay(1);
}
