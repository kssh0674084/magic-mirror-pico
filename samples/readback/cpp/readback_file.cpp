// Copyright (2025) Bytedance Ltd. and/or its affiliates
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION

#include "readback_file.h"
#include "fast_image.h"
#include "geometry.h"
#include <deque>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <sstream>
#include <android/log.h>
#include <android/bitmap.h>
#include <sys/system_properties.h>
#include <media/NdkMediaCodec.h>
#include <nlohmann/json.hpp>

// ---------------------------------------------------------------------------
// Streaming bridge to the style-transfer service.
//
// The WebSocket itself lives in Java (WsClient / SimpleWebSocket); this part owns
// the protocol (start / frame_meta / ack), JPEG-encodes the readback frame for the
// uplink and decodes the MJPEG frames coming back so the render thread can show
// them on the overlay quad.
// ---------------------------------------------------------------------------
namespace {

// Keep the uplink at a steady ~20 fps instead of chasing every readback frame: the server
// output follows the input rate, and a jittery uplink shows up as a jittery picture.
constexpr int kUplinkFps = 16;
constexpr int kUplinkJpegQuality = 60;
// Higher readback resolution keeps more real detail in the 16:9 crop and the raw preview.
constexpr int kReadbackSize = 768;
// Stream canvas uploaded to the server. The server's session size must be a multiple of 24 on
// both axes and the server snaps to the nearest multiple; the largest legal width at 720p (not
// exceeding 1280) is 1272. The VST readback tensor is a square picture with correct proportions,
// so it is centre-cropped to the stream aspect ratio and scaled uniformly to this size before
// uplink and when shown raw (never stretched).
constexpr int kStreamWidth = 1272;
constexpr int kStreamHeight = 720;
// 6 Mbps keeps 1272x720 @ 16fps sharp while staying well within the reference uplink budget.
constexpr int kUplinkBitrate = 6000000;
// PRO 6000 box serves plain ws on 18080. The URL can be changed at runtime from the in-app
// SERVER panel (persisted in the app's internal storage and reconnecting immediately); an
// `adb shell setprop debug.magicmirror.ws ws://host:port/ws` override is used when no in-app
// URL has been saved yet.
constexpr const char* kDefaultServerUrl = "ws://10.10.3.154:18080/ws";

std::mutex gServerUrlMutex;
bool gServerUrlLoaded = false;
std::string gSavedServerUrl;
std::mutex gStorageMutex;
std::string gInternalFilesDir;

std::string InternalDataDir() {
  {
    std::lock_guard<std::mutex> guard(gStorageMutex);
    if (!gInternalFilesDir.empty()) return gInternalFilesDir;
  }
  auto* app = SecureMR::ReadbackCheck::gapp;
  if (app == nullptr || app->activity == nullptr) return {};
  const char* dir = app->activity->internalDataPath;
  return (dir != nullptr && dir[0] != '\0') ? std::string(dir) : std::string();
}

std::string SavedServerUrlPath() {
  const std::string dir = InternalDataDir();
  return dir.empty() ? std::string() : dir + "/server_url.txt";
}

std::string TrimWhitespace(const std::string& input) {
  size_t begin = 0;
  size_t end = input.size();
  auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (begin < end && isSpace(input[begin])) ++begin;
  while (end > begin && isSpace(input[end - 1])) --end;
  return input.substr(begin, end - begin);
}

bool IsValidWsUrl(const std::string& url) {
  return url.size() > 6 && (url.rfind("ws://", 0) == 0 || url.rfind("wss://", 0) == 0);
}

// Accepts a bare IP/host such as "10.10.3.154" and fills in the defaults
// (ws://, :18080, /ws). Full URLs and explicit port/path forms are kept as entered.
std::string NormalizeServerUrl(const std::string& input) {
  std::string url = TrimWhitespace(input);
  if (url.empty()) return {};
  const size_t schemePos = url.find("://");
  if (schemePos != std::string::npos) {
    std::string scheme = url.substr(0, schemePos);
    for (char& c : scheme) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (scheme == "http") {
      scheme = "ws";
    } else if (scheme == "https") {
      scheme = "wss";
    }
    if (scheme != "ws" && scheme != "wss") return {};
    url = scheme + "://" + url.substr(schemePos + 3);
  } else {
    url = "ws://" + url;
  }
  const size_t schemeEnd = url.find("://") + 3;
  const size_t pathPos = url.find('/', schemeEnd);
  std::string authority = pathPos == std::string::npos
                              ? url.substr(schemeEnd)
                              : url.substr(schemeEnd, pathPos - schemeEnd);
  std::string path = pathPos == std::string::npos ? std::string() : url.substr(pathPos);
  if (authority.empty()) return {};
  bool hasPort = false;
  if (authority[0] == '[') {
    const size_t close = authority.find(']');
    if (close == std::string::npos) return {};
    hasPort = close + 1 < authority.size() && authority[close + 1] == ':';
  } else {
    hasPort = authority.find(':') != std::string::npos;
  }
  if (!hasPort) authority += ":18080";
  if (path.empty() || path == "/") path = "/ws";
  const std::string normalized = url.substr(0, schemeEnd) + authority + path;
  return IsValidWsUrl(normalized) ? normalized : std::string();
}

// Show "IP:port" for plain ws URLs so the user only edits host and port; other URLs are
// shown in full.
std::string ServerUrlForEditor(const std::string& url) {
  const std::string prefix = "ws://";
  const std::string suffix = "/ws";
  if (url.rfind(prefix, 0) == 0 && url.size() > prefix.size() + suffix.size() &&
      url.compare(url.size() - suffix.size(), suffix.size(), suffix) == 0) {
    const std::string authority =
        url.substr(prefix.size(), url.size() - prefix.size() - suffix.size());
    if (authority.find('/') == std::string::npos && authority.find('@') == std::string::npos) {
      return authority;
    }
  }
  return url;
}

void LoadSavedServerUrlLocked() {
  if (gServerUrlLoaded) return;
  const std::string path = SavedServerUrlPath();
  if (path.empty()) return;  // app paths not ready yet, try again next time
  gServerUrlLoaded = true;
  if (FILE* f = std::fopen(path.c_str(), "rb")) {
    char buf[256] = {0};
    const size_t count = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    const std::string url = TrimWhitespace(std::string(buf, count));
    if (IsValidWsUrl(url)) gSavedServerUrl = url;
  }
}

std::string CurrentServerUrl() {
  std::lock_guard<std::mutex> guard(gServerUrlMutex);
  LoadSavedServerUrlLocked();
  if (!gSavedServerUrl.empty()) return gSavedServerUrl;
  char value[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.magicmirror.ws", value);
  if (value[0] != '\0') return value;
  return kDefaultServerUrl;
}

void SaveServerUrl(const std::string& url) {
  std::lock_guard<std::mutex> guard(gServerUrlMutex);
  gServerUrlLoaded = true;
  gSavedServerUrl = url;
  const std::string path = SavedServerUrlPath();
  if (!path.empty()) {
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      std::fwrite(url.data(), 1, url.size(), f);
      std::fclose(f);
    }
  }
  LOGI("WS: server url set to %s", url.c_str());
}

// Styling prompts taken from the web client preset catalogue (v2_main.js / content.json);
// the first one is used when the app starts.
struct PromptPreset {
  const char* label;
  const char* text;
};

constexpr PromptPreset kPromptPresets[] = {
    {"anime cel",
     "将整个画面转换为日式动漫赛璐璐风格：干净的黑色描边、大面积平涂的纯色色块、明确的明暗二分硬边阴影和简洁的高光。"},
    {"3d animation",
     "将当前画面转换为 3D 动画电影渲染风格：平滑的三维模型质感、柔和的全局光照和景深、皮克斯风格的角色与场景渲染。"
     "严格保持原画面的构图、机位、人物位置与比例，人物的五官结构、表情、发型、服装和姿势动作不变，人物面部自然协调、不扭曲，只改变渲染风格。"},
    {"pixel art",
     "将整个画面渲染为16色像素画风格。"},
    {"claymation",
     "将当前画面转为定格黏土动画风格：表面可见手工捏制的质感与轻微不规则、哑光且饱和的色彩，"
     "比例可微微卡通化但人物的五官特征、表情、发型、服装和姿势保持不变，人脸自然可辨认，构图与人物位置不变。"},
};
constexpr int kPromptPresetCount = sizeof(kPromptPresets) / sizeof(kPromptPresets[0]);

std::atomic<int> gPromptIndex{0};

struct StreamState {
  // Guarded by gStreamMutex.
  bool connected = false;
  bool streaming = false;
  int64_t sessionId = 0;
  uint32_t seq = 0;
  uint32_t framesSent = 0;
  uint32_t framesReceived = 0;
  uint32_t framesDecodeFailed = 0;
  uint64_t bytesSent = 0;
  uint64_t bytesReceived = 0;
  uint64_t bytesSentAtWindowStart = 0;
  uint64_t bytesReceivedAtWindowStart = 0;
  uint32_t sentInWindow = 0;
  uint32_t recvInWindow = 0;
  double windowEncodeMs = 0.0;
  double windowLatencyMs = 0.0;
  std::chrono::steady_clock::time_point lastSend{};
  std::chrono::steady_clock::time_point windowStart{};
  bool pendingMeta = false;
  int64_t pendingCaptureMs = 0;
  bool pendingKey = false;

  // Guarded by gDisplayMutex (shared with ReadbackCheck's readback frame).
  std::vector<uint8_t> outputRgb;
  int outputW = 0;
  int outputH = 0;
  bool hasOutput = false;
};

StreamState gStream;
std::mutex gStreamMutex;
std::mutex gDisplayMutex;

JavaVM* gVm = nullptr;
std::mutex gClassMutex;
jclass gWsClientClass = nullptr;
jmethodID gSendTextMethod = nullptr;
jmethodID gSendBinaryMethod = nullptr;
jmethodID gStopMethod = nullptr;
jmethodID gWsReconnectMethod = nullptr;
jclass gReadbackClass = nullptr;
jmethodID gDecodeJpegMethod = nullptr;
jclass gH264DecoderClass = nullptr;
jmethodID gH264DecodeMethod = nullptr;
jmethodID gH264ResetMethod = nullptr;
// Server output codec for the current session (decided by the "started" message).
std::atomic<bool> gOutputH264{false};
std::atomic<int> gSessionWidth{0};
std::atomic<int> gSessionHeight{0};

int64_t NowUnixMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

JNIEnv* StreamEnv() {
  if (gVm == nullptr) return nullptr;
  JNIEnv* env = nullptr;
  if (gVm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
    if (gVm->AttachCurrentThread(&env, nullptr) != JNI_OK) return nullptr;
  }
  return env;
}

void StreamSendText(const std::string& text) {
  std::lock_guard<std::mutex> guard(gClassMutex);
  if (gWsClientClass == nullptr || gSendTextMethod == nullptr) {
    LOGE("WS: sendText unavailable (class=%p method=%p)", static_cast<void*>(gWsClientClass),
         static_cast<void*>(gSendTextMethod));
    return;
  }
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return;
  jstring payload = env->NewStringUTF(text.c_str());
  if (payload == nullptr) {
    env->ExceptionClear();
    return;
  }
  env->CallStaticVoidMethod(gWsClientClass, gSendTextMethod, payload);
  env->DeleteLocalRef(payload);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void StreamSendBinary(const std::vector<uint8_t>& data) {
  std::lock_guard<std::mutex> guard(gClassMutex);
  if (gWsClientClass == nullptr || gSendBinaryMethod == nullptr) return;
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return;
  jbyteArray payload = env->NewByteArray(static_cast<jsize>(data.size()));
  if (payload == nullptr) {
    env->ExceptionClear();
    return;
  }
  env->SetByteArrayRegion(payload, 0, static_cast<jsize>(data.size()),
                          reinterpret_cast<const jbyte*>(data.data()));
  env->CallStaticVoidMethod(gWsClientClass, gSendBinaryMethod, payload);
  env->DeleteLocalRef(payload);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

void StreamStopClient() {
  std::lock_guard<std::mutex> guard(gClassMutex);
  if (gWsClientClass == nullptr || gStopMethod == nullptr) return;
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return;
  env->CallStaticVoidMethod(gWsClientClass, gStopMethod);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

// Closes the active socket so the WsClient loop immediately reconnects to the new URL.
void RequestWsReconnect() {
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return;
  jclass clientClass = nullptr;
  jmethodID reconnectMethod = nullptr;
  {
    std::lock_guard<std::mutex> guard(gClassMutex);
    if (gWsClientClass == nullptr) {
      jclass local = env->FindClass("com/bytedance/pico/secure_mr_demo/readback/WsClient");
      if (local != nullptr) {
        gWsClientClass = static_cast<jclass>(env->NewGlobalRef(local));
        env->DeleteLocalRef(local);
      } else {
        env->ExceptionClear();
      }
    }
    if (gWsClientClass != nullptr && gWsReconnectMethod == nullptr) {
      gWsReconnectMethod = env->GetStaticMethodID(gWsClientClass, "reconnectNow", "()V");
      if (env->ExceptionCheck()) {
        env->ExceptionClear();
        gWsReconnectMethod = nullptr;
      }
    }
    clientClass = gWsClientClass;
    reconnectMethod = gWsReconnectMethod;
  }
  if (clientClass == nullptr || reconnectMethod == nullptr) return;
  env->CallStaticVoidMethod(clientClass, reconnectMethod);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

// ---------------------------------------------------------------------------
// Uplink send queue
//
// Encoding stays on the readback tick thread, the socket writes do not: a slow WiFi/TLS
// write used to serialise with frame capture and capped the uplink. A dedicated sender
// thread now owns the writes, and the producer drops the oldest frame when the consumer
// falls behind - for live video freshness beats completeness.
struct OutgoingFrame {
  int64_t sessionId = 0;
  uint32_t seq = 0;
  int64_t captureMs = 0;
  std::vector<uint8_t> data;
};

constexpr size_t kSendQueueCapacity = 3;
std::deque<OutgoingFrame> gSendQueue;
std::mutex gSendQueueMutex;
std::condition_variable gSendQueueCv;
std::thread gSendThread;
std::atomic<bool> gSendThreadRunning{false};
std::atomic<uint32_t> gSendDropped{0};

void SendThreadLoop() {
  for (;;) {
    OutgoingFrame frame;
    {
      std::unique_lock<std::mutex> lock(gSendQueueMutex);
      gSendQueueCv.wait(lock, [] { return !gSendQueue.empty() || !gSendThreadRunning.load(); });
      if (gSendQueue.empty()) return;  // shutting down and fully drained
      frame = std::move(gSendQueue.front());
      gSendQueue.pop_front();
    }
    {
      // Frames encoded for a dead or replaced session must not reach the new one.
      std::lock_guard<std::mutex> guard(gStreamMutex);
      if (!gStream.connected || frame.sessionId != gStream.sessionId) continue;
    }
    nlohmann::json meta;
    meta["session_id"] = frame.sessionId;
    meta["type"] = "frame_meta";
    meta["seq"] = frame.seq;
    meta["t_capture_ms"] = frame.captureMs;
    StreamSendText(meta.dump());
    StreamSendBinary(frame.data);
  }
}

void StartSendThread() {
  if (gSendThreadRunning.exchange(true)) return;
  gSendThread = std::thread(SendThreadLoop);
}

void StopSendThread() {
  {
    std::lock_guard<std::mutex> guard(gSendQueueMutex);
    gSendQueue.clear();
  }
  if (!gSendThreadRunning.exchange(false)) return;
  gSendQueueCv.notify_all();
  if (gSendThread.joinable()) gSendThread.join();
}

void EnqueueFrame(OutgoingFrame&& frame) {
  {
    std::lock_guard<std::mutex> guard(gSendQueueMutex);
    if (gSendQueue.size() >= kSendQueueCapacity) {
      gSendQueue.pop_front();
      gSendDropped++;
    }
    gSendQueue.push_back(std::move(frame));
  }
  gSendQueueCv.notify_one();
}

size_t QueuedFrameCount() {
  std::lock_guard<std::mutex> guard(gSendQueueMutex);
  return gSendQueue.size();
}

// ---------------------------------------------------------------------------
// Downlink decode queue
//
// The socket thread only stashes the newest JPEG and returns, so bursts of frames never
// block the WebSocket reader and older frames are simply overwritten. A worker thread
// decodes the newest frame and hands it straight to the overlay (latest frame wins),
// which keeps latency down on a slow or bursty link.
struct PendingJpeg {
  std::vector<uint8_t> data;
  int64_t captureMs = 0;
  bool valid = false;
};

std::mutex gJpegMutex;
std::condition_variable gJpegCv;
PendingJpeg gPendingJpeg;
std::atomic<uint32_t> gJpegOverwritten{0};

size_t PendingJpegDepth() {
  std::lock_guard<std::mutex> guard(gJpegMutex);
  return gPendingJpeg.valid ? 1 : 0;
}

// Decodes a JPEG with Android's platform decoder (BitmapFactory), which is far faster than
// the software stb_image decoder on the headset and can keep up with the 20 fps output.
bool DecodeJpegNativeRgb(const std::vector<uint8_t>& jpeg, std::vector<uint8_t>& outRgb, int& outW,
                         int& outH) {
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return false;
  jclass cls = nullptr;
  jmethodID method = nullptr;
  {
    std::lock_guard<std::mutex> guard(gClassMutex);
    cls = gReadbackClass;
    method = gDecodeJpegMethod;
  }
  if (cls == nullptr || method == nullptr) return false;

  jbyteArray data = env->NewByteArray(static_cast<jsize>(jpeg.size()));
  if (data == nullptr) {
    env->ExceptionClear();
    return false;
  }
  env->SetByteArrayRegion(data, 0, static_cast<jsize>(jpeg.size()),
                          reinterpret_cast<const jbyte*>(jpeg.data()));
  jobject bitmap = env->CallStaticObjectMethod(cls, method, data);
  env->DeleteLocalRef(data);
  if (env->ExceptionCheck() || bitmap == nullptr) {
    env->ExceptionClear();
    if (bitmap != nullptr) env->DeleteLocalRef(bitmap);
    return false;
  }

  bool ok = false;
  AndroidBitmapInfo info{};
  void* pixels = nullptr;
  if (AndroidBitmap_getInfo(env, bitmap, &info) == ANDROID_BITMAP_RESULT_SUCCESS &&
      info.format == ANDROID_BITMAP_FORMAT_RGBA_8888 &&
      AndroidBitmap_lockPixels(env, bitmap, &pixels) == ANDROID_BITMAP_RESULT_SUCCESS) {
    outW = static_cast<int>(info.width);
    outH = static_cast<int>(info.height);
    outRgb.resize(static_cast<size_t>(outW) * outH * 3);
    const uint8_t* src = static_cast<const uint8_t*>(pixels);
    uint8_t* dst = outRgb.data();
    for (uint32_t y = 0; y < info.height; ++y) {
      const uint8_t* row = src + static_cast<size_t>(y) * info.stride;
      for (uint32_t x = 0; x < info.width; ++x) {
        dst[0] = row[0];
        dst[1] = row[1];
        dst[2] = row[2];
        dst += 3;
        row += 4;
      }
    }
    AndroidBitmap_unlockPixels(env, bitmap);
    ok = true;
  } else if (env->ExceptionCheck()) {
    env->ExceptionClear();
  }
  env->DeleteLocalRef(bitmap);
  return ok;
}

// ---------------------------------------------------------------------------
// Downlink H264 queue
//
// H264 delta frames must be decoded in order, so unlike the MJPEG path these chunks are not
// overwritten: they are queued and drained by the decode worker. If the queue ever fills up
// the backlog is dropped and decoding restarts at the next keyframe.
struct PendingH264Frame {
  std::vector<uint8_t> data;
  int64_t captureMs = 0;
  bool key = false;
};

constexpr size_t kH264QueueCapacity = 12;
std::mutex gH264Mutex;
std::condition_variable gH264Cv;
std::deque<PendingH264Frame> gH264Queue;
bool gH264WaitKey = true;
std::atomic<uint32_t> gH264Dropped{0};

size_t PendingH264Depth() {
  std::lock_guard<std::mutex> guard(gH264Mutex);
  return gH264Queue.size();
}

void ResetH264OutputState() {
  {
    std::lock_guard<std::mutex> guard(gH264Mutex);
    gH264Queue.clear();
    gH264WaitKey = true;
  }
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return;
  jclass cls = nullptr;
  jmethodID method = nullptr;
  {
    std::lock_guard<std::mutex> guard(gClassMutex);
    cls = gH264DecoderClass;
    method = gH264ResetMethod;
  }
  if (cls == nullptr || method == nullptr) return;
  env->CallStaticVoidMethod(cls, method);
  if (env->ExceptionCheck()) env->ExceptionClear();
}

// Feeds one H264 access unit to the hardware decoder (MediaCodec via Java) and copies the
// decoded RGB24 frame into outRgb. Returns false while no frame is produced yet.
bool DecodeH264NativeRgb(const std::vector<uint8_t>& chunk, bool key, int width, int height,
                         std::vector<uint8_t>& outRgb) {
  JNIEnv* env = StreamEnv();
  if (env == nullptr) return false;
  jclass cls = nullptr;
  jmethodID method = nullptr;
  {
    std::lock_guard<std::mutex> guard(gClassMutex);
    cls = gH264DecoderClass;
    method = gH264DecodeMethod;
  }
  if (cls == nullptr || method == nullptr) return false;

  jbyteArray data = env->NewByteArray(static_cast<jsize>(chunk.size()));
  if (data == nullptr) {
    env->ExceptionClear();
    return false;
  }
  env->SetByteArrayRegion(data, 0, static_cast<jsize>(chunk.size()),
                          reinterpret_cast<const jbyte*>(chunk.data()));
  jbyteArray result = static_cast<jbyteArray>(
      env->CallStaticObjectMethod(cls, method, data, static_cast<jint>(width),
                                  static_cast<jint>(height), static_cast<jboolean>(key)));
  env->DeleteLocalRef(data);
  if (env->ExceptionCheck() || result == nullptr) {
    env->ExceptionClear();
    if (result != nullptr) env->DeleteLocalRef(result);
    return false;
  }
  const jsize size = env->GetArrayLength(result);
  if (size <= 0) {
    env->DeleteLocalRef(result);
    return false;
  }
  outRgb.resize(static_cast<size_t>(size));
  env->GetByteArrayRegion(result, 0, size, reinterpret_cast<jbyte*>(outRgb.data()));
  env->DeleteLocalRef(result);
  return true;
}

// Updates the receive stats and acknowledges every 4th decoded frame to the server.
void RecordDecodedFrameAndAck(double latencyMs) {
  bool needAck = false;
  uint32_t received = 0;
  int64_t sessionId = 0;
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.framesReceived++;
    gStream.recvInWindow++;
    if (latencyMs > 0) gStream.windowLatencyMs += latencyMs;
    needAck = (gStream.framesReceived % 4 == 0);
    received = gStream.framesReceived;
    sessionId = gStream.sessionId;
  }
  if (needAck && sessionId != 0) {
    nlohmann::json ack;
    ack["session_id"] = sessionId;
    ack["type"] = "ack";
    ack["recv"] = received;
    StreamSendText(ack.dump());
  }
}

// ---------------------------------------------------------------------------
// On-screen HUD
//
// The overlay quad is composited from a CPU RGBA buffer, so the readout is painted straight
// into that buffer with a tiny 5x7 bitmap font (upper-case only). Values are refreshed once
// per stats window on the main thread and read by whichever thread composes the overlay.
struct HudGlyph {
  char ch;
  uint8_t rows[7];
};

constexpr HudGlyph kHudGlyphs[] = {
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
    {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
    {'_', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
};

const uint8_t* FindHudGlyph(char ch) {
  if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
  for (const auto& glyph : kHudGlyphs) {
    if (glyph.ch == ch) return glyph.rows;
  }
  return nullptr;
}

std::mutex gHudMutex;
struct HudMetric {
  std::string label;
  std::string value;
  int r, g, b;  // accent colour
};
std::vector<HudMetric> gHudMetrics;

// Style buttons drawn below the picture on the overlay; the pointing ray reports which one
// it hovers (-1 = none). Preset indices refer to kPromptPresets.
struct HudButton {
  int x0, y0, x1, y1;
  const char* label;
  int preset;
};

constexpr int kStyleButtonAnime = 0;  // kPromptPresets[0] = "anime cel"
constexpr int kStyleButtonPixel = 2;  // kPromptPresets[2] = "pixel art"
constexpr int kServerButton = 2;      // third pill opens the server address editor
std::atomic<int> gHudHoverButton{-1};
std::atomic<int> gUrlHoverKey{-1};
std::atomic<bool> gUrlEditorOpen{false};
std::atomic<bool> gUrlEditorError{false};
std::mutex gUrlEditorMutex;
std::string gUrlEditorText;
// Set while the right grip is held: the overlay shows the raw VST picture again.
std::atomic<bool> gShowRawPreview{false};

// "Magic mirror" chrome layout: ornamental frame, title bar, picture area, stats panel and the
// two style buttons, all derived from the overlay size so everything scales together.
struct MirrorLayout {
  int frameInset = 0;
  int frameThick = 0;
  float radius = 0.f;
  int titleY0 = 0;
  int titleY1 = 0;
  int picAreaX0 = 0;
  int picAreaY0 = 0;
  int picAreaX1 = 0;
  int picAreaY1 = 0;
  int panelX0 = 0;
  int panelY0 = 0;
  int panelX1 = 0;
  int panelY1 = 0;
  HudButton buttons[3];
};

MirrorLayout GetMirrorLayout(int width, int height) {
  MirrorLayout m;
  m.frameInset = std::max(2, width * 18 / 1000);
  m.frameThick = std::max(3, width * 20 / 1000);
  m.radius = width * 46 / 1000.f;
  m.titleY0 = m.frameInset + m.frameThick + height * 14 / 1000;
  m.titleY1 = height * 74 / 1000;
  m.picAreaX0 = m.frameInset + m.frameThick + width * 28 / 1000;
  m.picAreaX1 = width - m.picAreaX0;
  m.picAreaY0 = m.titleY1 + height * 8 / 1000;

  const int sidePad = m.picAreaX0 + width * 25 / 1000;
  const int gap = width * 26 / 1000;
  const int btnH = std::max(26, height * 76 / 1000);
  const int btnY1 = height - (m.frameInset + m.frameThick + height * 14 / 1000);
  const int btnY0 = btnY1 - btnH;
  const int btnW = (width - 2 * sidePad - 2 * gap) / 3;
  m.buttons[0] = {sidePad, btnY0, sidePad + btnW, btnY1, "ANIME", kStyleButtonAnime};
  m.buttons[1] = {sidePad + btnW + gap, btnY0, sidePad + 2 * btnW + gap, btnY1, "PIXEL",
                  kStyleButtonPixel};
  m.buttons[2] = {sidePad + 2 * (btnW + gap), btnY0, width - sidePad, btnY1, "SERVER", -1};

  m.panelX0 = sidePad;
  m.panelX1 = width - sidePad;
  m.panelY1 = btnY0 - height * 10 / 1000;
  m.panelY0 = height * 738 / 1000;
  m.picAreaY1 = m.panelY0 - height * 10 / 1000;
  return m;
}

void GetOverlayButtons(int width, int height, HudButton out[3]) {
  const MirrorLayout layout = GetMirrorLayout(width, height);
  out[0] = layout.buttons[0];
  out[1] = layout.buttons[1];
  out[2] = layout.buttons[2];
}

// Picture rectangle (overlay pixels) of the last composed frame, used by the pointer hit-test
// and the chrome painters.
int gPicX0 = 0;
int gPicY0 = 0;
int gPicX1 = 0;
int gPicY1 = 0;

// Alpha-blends one pixel (RGB only, colour comes from the frame content) with the given
// coverage; the backing buffer is opaque once the mirror face has been painted.
inline void BlendPixelRow(std::vector<uint8_t>& rgba, int width, int height, int x, int y, int r, int g,
                          int b, int a) {
  if (x < 0 || y < 0 || x >= width || y >= height || a <= 0) return;
  uint8_t* pixel = rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
  if (pixel[3] < a) pixel[3] = static_cast<uint8_t>(a);
  if (a >= 255) {
    pixel[0] = static_cast<uint8_t>(r);
    pixel[1] = static_cast<uint8_t>(g);
    pixel[2] = static_cast<uint8_t>(b);
    return;
  }
  pixel[0] = static_cast<uint8_t>((r * a + pixel[0] * (255 - a)) / 255);
  pixel[1] = static_cast<uint8_t>((g * a + pixel[1] * (255 - a)) / 255);
  pixel[2] = static_cast<uint8_t>((b * a + pixel[2] * (255 - a)) / 255);
}

// Signed distance to a rounded rectangle (negative = inside), 1px anti-aliased coverage.
inline float RoundedRectCoverage(float px, float py, float x0, float y0, float x1, float y1,
                                 float radius) {
  const float cx = std::max(x0 + radius, std::min(px, x1 - radius));
  const float cy = std::max(y0 + radius, std::min(py, y1 - radius));
  const float dx = px - cx;
  const float dy = py - cy;
  return std::sqrt(dx * dx + dy * dy) - radius;
}

void FillRoundedRect(std::vector<uint8_t>& rgba, int width, int height, int x0, int y0, int x1, int y1,
                     float radius, int r, int g, int b, int a) {
  if (x1 <= x0 || y1 <= y0) return;
  radius = std::min(radius, std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f));
  const int cx0 = std::max(0, x0);
  const int cx1 = std::min(width, x1);
  const int cy0 = std::max(0, y0);
  const int cy1 = std::min(height, y1);
  const int straightY0 = y0 + static_cast<int>(radius);
  const int straightY1 = y1 - static_cast<int>(radius);
  const uint8_t alphaOut = static_cast<uint8_t>(std::min(255, a));
  for (int y = cy0; y < cy1; ++y) {
    if (y >= straightY0 && y < straightY1) {
      // Middle rows have square ends: paint directly without the distance test.
      uint8_t* row = rgba.data() + static_cast<size_t>(y) * width * 4;
      for (int x = cx0; x < cx1; ++x) {
        uint8_t* pixel = row + x * 4;
        if (a >= 255) {
          pixel[0] = static_cast<uint8_t>(r);
          pixel[1] = static_cast<uint8_t>(g);
          pixel[2] = static_cast<uint8_t>(b);
        } else {
          pixel[0] = static_cast<uint8_t>((r * a + pixel[0] * (255 - a)) / 255);
          pixel[1] = static_cast<uint8_t>((g * a + pixel[1] * (255 - a)) / 255);
          pixel[2] = static_cast<uint8_t>((b * a + pixel[2] * (255 - a)) / 255);
        }
        if (pixel[3] < alphaOut) pixel[3] = alphaOut;
      }
      continue;
    }
    for (int x = cx0; x < cx1; ++x) {
      const float d = RoundedRectCoverage(x + 0.5f, y + 0.5f, x0, y0, x1, y1, radius);
      if (d >= 0.5f) continue;
      const float cov = d <= -0.5f ? 1.f : 0.5f - d;
      BlendPixelRow(rgba, width, height, x, y, r, g, b, static_cast<int>(a * cov));
    }
  }
}

void StrokeRoundedRect(std::vector<uint8_t>& rgba, int width, int height, int x0, int y0, int x1, int y1,
                       float radius, int thickness, int r, int g, int b, int a) {
  if (x1 <= x0 || y1 <= y0 || thickness <= 0) return;
  radius = std::min(radius, std::min((x1 - x0) * 0.5f, (y1 - y0) * 0.5f));
  const float inner = -static_cast<float>(thickness);
  for (int y = std::max(0, y0 - 1); y < std::min(height, y1 + 1); ++y) {
    const bool nearTopBottom = (y <= y0 + thickness + 1) || (y >= y1 - thickness - 2);
    for (int x = std::max(0, x0 - 1); x < std::min(width, x1 + 1); ++x) {
      // Quick reject: interior pixels that cannot touch the rounded border band.
      if (!nearTopBottom) {
        if (x > x0 + radius && x < x1 - radius) continue;
        if (x > x0 + thickness + 1 && x < x1 - thickness - 1 &&
            y > y0 + radius && y < y1 - radius) {
          continue;
        }
      }
      const float d = RoundedRectCoverage(x + 0.5f, y + 0.5f, x0, y0, x1, y1, radius);
      if (d > 0.5f || d < inner - 0.5f) continue;
      const float cov = std::min(0.5f - d, d - inner + 0.5f);
      if (cov <= 0.f) continue;
      BlendPixelRow(rgba, width, height, x, y, r, g, b, static_cast<int>(a * std::min(1.f, cov)));
    }
  }
}

void FillDiamond(std::vector<uint8_t>& rgba, int width, int height, float cx, float cy, float half,
                 int r, int g, int b, int a) {
  for (int y = std::max(0, static_cast<int>(cy - half - 1));
       y < std::min(height, static_cast<int>(cy + half + 2)); ++y) {
    for (int x = std::max(0, static_cast<int>(cx - half - 1));
         x < std::min(width, static_cast<int>(cx + half + 2)); ++x) {
      const float d = std::fabs(x + 0.5f - cx) + std::fabs(y + 0.5f - cy) - half;
      if (d >= 0.5f) continue;
      const float cov = d <= -0.5f ? 1.f : 0.5f - d;
      BlendPixelRow(rgba, width, height, x, y, r, g, b, static_cast<int>(a * cov));
    }
  }
}

void DrawHudGlyph(std::vector<uint8_t>& rgba, int width, int height, int scale, int penX, int penY,
                  const uint8_t* rows, int r = 255, int g = 255, int b = 255, int a = 255) {
  for (int row = 0; row < 7; ++row) {
    for (int col = 0; col < 5; ++col) {
      if ((rows[row] & (1u << (4 - col))) == 0) continue;
      for (int sy = 0; sy < scale; ++sy) {
        const int py = penY + row * scale + sy;
        for (int sx = 0; sx < scale; ++sx) {
          BlendPixelRow(rgba, width, height, penX + col * scale + sx, py, r, g, b, a);
        }
      }
    }
  }
}

void DrawHudText(std::vector<uint8_t>& rgba, int width, int height, int scale, int penX, int penY,
                 const std::string& text, int r, int g, int b) {
  for (char ch : text) {
    const uint8_t* rows = FindHudGlyph(ch);
    if (rows != nullptr) DrawHudGlyph(rgba, width, height, scale, penX, penY, rows, r, g, b, 255);
    penX += 6 * scale;
  }
}

int HudTextWidth(const std::string& text, int scale) {
  return static_cast<int>(text.size()) * 6 * scale - scale;
}

// Draws the two style buttons below the picture as glowing pills; the active preset gets a
// cyan-gold glow, the hovered one a bright white rim.
void DrawOverlayButtons(std::vector<uint8_t>& rgba, int width, int height) {
  if (width <= 0 || height <= 0) return;
  const MirrorLayout layout = GetMirrorLayout(width, height);
  const int activePreset = gPromptIndex.load();
  const bool editorOpen = gUrlEditorOpen.load();
  const int hover = editorOpen ? -1 : gHudHoverButton.load();
  const int textScale = std::max(2, width / 170);
  const int rim = std::max(2, width / 230);
  for (int i = 0; i < 3; ++i) {
    const HudButton& btn = layout.buttons[i];
    const bool active = btn.preset >= 0 ? (btn.preset == activePreset) : editorOpen;
    const bool hovered = hover == i;
    const float pillRadius = (btn.y1 - btn.y0) * 0.5f;
    int rimR = 120, rimG = 140, rimB = 190;
    int bgR = 22, bgG = 28, bgB = 46;
    if (active) {
      rimR = 120; rimG = 232; rimB = 255;
      bgR = 18; bgG = 72; bgB = 92;
    }
    if (hovered) {
      rimR = 255; rimG = 255; rimB = 255;
      bgR = 52; bgG = 64; bgB = 108;
    }
    // Soft outer glow ring, then the dark pill body, then a crisp inner highlight line.
    FillRoundedRect(rgba, width, height, btn.x0 - rim, btn.y0 - rim, btn.x1 + rim, btn.y1 + rim,
                    pillRadius + rim, rimR, rimG, rimB, active || hovered ? 90 : 45);
    FillRoundedRect(rgba, width, height, btn.x0, btn.y0, btn.x1, btn.y1, pillRadius, rimR, rimG, rimB,
                    active || hovered ? 245 : 170);
    FillRoundedRect(rgba, width, height, btn.x0 + rim, btn.y0 + rim, btn.x1 - rim, btn.y1 - rim,
                    pillRadius - rim, bgR, bgG, bgB, 240);

    // Small gem before the label: lit when active.
    const std::string label(btn.label);
    const int textW = HudTextWidth(label, textScale);
    const int gemR = (btn.y1 - btn.y0) / 7;
    const int gemGap = gemR * 2 + std::max(6, width / 90);
    const int totalW = textW + gemGap;
    const int startX = btn.x0 + ((btn.x1 - btn.x0) - totalW) / 2;
    const int centerY = (btn.y0 + btn.y1) / 2;
    if (active) {
      FillDiamond(rgba, width, height, startX + gemR, centerY, static_cast<float>(gemR), 140, 255, 220, 255);
      FillDiamond(rgba, width, height, startX + gemR, centerY, gemR * 0.45f, 255, 255, 255, 255);
    } else {
      FillDiamond(rgba, width, height, startX + gemR, centerY, static_cast<float>(gemR), 90, 110, 150, 220);
    }
    const int penX = startX + gemGap;
    const int penY = centerY - (7 * textScale) / 2;
    if (active) {
      DrawHudText(rgba, width, height, textScale, penX, penY, label, 232, 255, 250);
    } else {
      DrawHudText(rgba, width, height, textScale, penX, penY, label, 224, 234, 255);
    }
  }
}

// ---------------------------------------------------------------------------
// In-app server address editor
// Opened by the SERVER pill under the mirror. The modal drawing and the ray hit-test share
// BuildUrlEditorLayout so the on-screen keyboard keys match where the pointer lands.
enum UrlKeyKind { kUrlKeyChar, kUrlKeyDel, kUrlKeyClear, kUrlKeyCancel, kUrlKeyOk };

struct UrlKey {
  int x0, y0, x1, y1;
  std::string label;
  char ch;
  UrlKeyKind kind;
};

struct UrlEditorLayout {
  int modalX0 = 0, modalY0 = 0, modalX1 = 0, modalY1 = 0;
  int fieldX0 = 0, fieldY0 = 0, fieldX1 = 0, fieldY1 = 0;
  int pad = 0;
  int titleScale = 2;
  int fieldScale = 2;
  int keyScale = 3;
  int bottomScale = 2;
  std::vector<UrlKey> keys;
};

UrlEditorLayout BuildUrlEditorLayout(int width, int height) {
  UrlEditorLayout l;
  if (width <= 0 || height <= 0) return l;
  const MirrorLayout ml = GetMirrorLayout(width, height);
  l.modalX0 = ml.picAreaX0;
  l.modalY0 = ml.picAreaY0;
  l.modalX1 = ml.picAreaX1;
  l.modalY1 = ml.picAreaY1;
  l.pad = std::max(8, width / 64);
  l.titleScale = std::max(2, width / 320);
  l.fieldX0 = l.modalX0 + l.pad;
  l.fieldX1 = l.modalX1 - l.pad;
  l.fieldY0 = l.modalY0 + l.pad + 7 * l.titleScale + 10;
  const int fieldH = std::max(36, height * 54 / 1000);
  l.fieldY1 = l.fieldY0 + fieldH;
  l.fieldScale = std::max(2, fieldH / 16);

  const int keyTop = l.fieldY1 + 12;
  const int keyBottom = l.modalY1 - l.pad;
  const int rowGap = std::max(4, height / 180);
  const int keyGap = std::max(4, width / 160);
  const int rowH = (keyBottom - keyTop - 4 * rowGap) / 5;
  if (rowH < 16) return l;
  const int innerX0 = l.modalX0 + l.pad;
  const int innerX1 = l.modalX1 - l.pad;
  const int innerW = innerX1 - innerX0;
  const int keyW = (innerW - 9 * keyGap) / 10;
  if (keyW < 12) return l;
  l.keyScale = std::max(2, std::min(5, std::min(rowH / 16, keyW / 10)));

  const char* rows[4] = {"qwertyuiop", "asdfghjkl", "zxcvbnm.:", "0123456789"};
  for (int r = 0; r < 4; ++r) {
    const std::string chars(rows[r]);
    const int rowY0 = keyTop + r * (rowH + rowGap);
    const int rowY1 = rowY0 + rowH;
    const int count = static_cast<int>(chars.size());
    const int startOffset = count == 10 ? 0 : (keyW + keyGap) / 2;
    for (int i = 0; i < count; ++i) {
      UrlKey key;
      key.x0 = innerX0 + startOffset + i * (keyW + keyGap);
      key.y0 = rowY0;
      key.x1 = key.x0 + keyW;
      key.y1 = rowY1;
      key.ch = chars[i];
      key.label = std::string(1, chars[i]);
      key.kind = kUrlKeyChar;
      l.keys.push_back(key);
    }
  }

  struct BottomSpec {
    const char* label;
    char ch;
    UrlKeyKind kind;
  };
  const BottomSpec bottomKeys[] = {
      {"/", '/', kUrlKeyChar},       {"-", '-', kUrlKeyChar},
      {"_", '_', kUrlKeyChar},       {"DEL", 0, kUrlKeyDel},
      {"CLR", 0, kUrlKeyClear},      {"CANCEL", 0, kUrlKeyCancel},
      {"OK", 0, kUrlKeyOk},
  };
  const int bottomCount = static_cast<int>(sizeof(bottomKeys) / sizeof(bottomKeys[0]));
  const int bw = (innerW - (bottomCount - 1) * keyGap) / bottomCount;
  const int bottomY0 = keyTop + 4 * (rowH + rowGap);
  const int bottomY1 = bottomY0 + rowH;
  l.bottomScale = 2;
  if (HudTextWidth("CANCEL", 3) <= bw - 12) l.bottomScale = 3;
  for (int i = 0; i < bottomCount; ++i) {
    UrlKey key;
    key.x0 = innerX0 + i * (bw + keyGap);
    key.y0 = bottomY0;
    key.x1 = key.x0 + bw;
    key.y1 = bottomY1;
    key.label = bottomKeys[i].label;
    key.ch = bottomKeys[i].ch;
    key.kind = bottomKeys[i].kind;
    l.keys.push_back(key);
  }
  return l;
}

void DrawUrlEditor(std::vector<uint8_t>& rgba, int width, int height) {
  if (!gUrlEditorOpen.load()) return;
  std::string text;
  {
    std::lock_guard<std::mutex> guard(gUrlEditorMutex);
    text = gUrlEditorText;
  }
  const UrlEditorLayout l = BuildUrlEditorLayout(width, height);
  if (l.modalX1 <= l.modalX0 || l.keys.empty()) return;

  const float radius = width * 22 / 1000.f;
  FillRoundedRect(rgba, width, height, l.modalX0, l.modalY0, l.modalX1, l.modalY1, radius, 8, 12, 26, 240);
  StrokeRoundedRect(rgba, width, height, l.modalX0, l.modalY0, l.modalX1, l.modalY1, radius,
                    std::max(2, width / 380), 118, 206, 255, 235);
  DrawHudText(rgba, width, height, l.titleScale, l.modalX0 + l.pad, l.modalY0 + l.pad,
              "SERVER IP:PORT", 255, 228, 164);

  const bool error = gUrlEditorError.load();
  const float fieldRadius = (l.fieldY1 - l.fieldY0) * 0.3f;
  FillRoundedRect(rgba, width, height, l.fieldX0, l.fieldY0, l.fieldX1, l.fieldY1, fieldRadius, 12, 18, 34, 255);
  StrokeRoundedRect(rgba, width, height, l.fieldX0, l.fieldY0, l.fieldX1, l.fieldY1, fieldRadius,
                    std::max(2, width / 420), error ? 255 : 96, error ? 120 : 212, error ? 120 : 255,
                    240);

  const int fs = l.fieldScale;
  const int innerPad = std::max(8, width / 120);
  const int maxChars = std::max(1, (l.fieldX1 - l.fieldX0 - 2 * innerPad) / (6 * fs));
  std::string shown;
  if (static_cast<int>(text.size()) >= maxChars) {
    shown = text.substr(text.size() - static_cast<size_t>(maxChars - 1));
  } else {
    shown = text;
  }
  shown += "_";  // caret at the end of the editable address
  const int textPenY = l.fieldY0 + ((l.fieldY1 - l.fieldY0) - 7 * fs) / 2;
  DrawHudText(rgba, width, height, fs, l.fieldX0 + innerPad, textPenY, shown, 238, 246, 255);

  const int hover = gUrlHoverKey.load();
  for (int i = 0; i < static_cast<int>(l.keys.size()); ++i) {
    const UrlKey& key = l.keys[i];
    const bool hovered = i == hover;
    int bgR = 24, bgG = 34, bgB = 60, rimR = 84, rimG = 114, rimB = 172;
    if (key.kind == kUrlKeyOk) {
      bgR = 20; bgG = 68; bgB = 54; rimR = 90; rimG = 230; rimB = 160;
    } else if (key.kind == kUrlKeyCancel) {
      bgR = 78; bgG = 28; bgB = 38; rimR = 230; rimG = 110; rimB = 120;
    } else if (key.kind == kUrlKeyDel || key.kind == kUrlKeyClear) {
      bgR = 54; bgG = 42; bgB = 64; rimR = 200; rimG = 150; rimB = 220;
    }
    if (hovered) {
      bgR = 70; bgG = 96; bgB = 150; rimR = 255; rimG = 255; rimB = 255;
    }
    const float keyRadius = std::min(static_cast<float>(std::max(4, height / 90)),
                                     (key.y1 - key.y0) * 0.22f);
    FillRoundedRect(rgba, width, height, key.x0 - 1, key.y0 - 1, key.x1 + 1, key.y1 + 1, keyRadius, rimR,
                    rimG, rimB, hovered ? 255 : 185);
    FillRoundedRect(rgba, width, height, key.x0 + 3, key.y0 + 3, key.x1 - 3, key.y1 - 3,
                    std::max(2.f, keyRadius - 2), bgR, bgG, bgB, 248);
    const int scale = key.kind == kUrlKeyChar ? l.keyScale : l.bottomScale;
    const int textW = HudTextWidth(key.label, scale);
    const int penX = key.x0 + ((key.x1 - key.x0) - textW) / 2;
    const int penY = key.y0 + ((key.y1 - key.y0) - 7 * scale) / 2;
    DrawHudText(rgba, width, height, scale, penX, penY, key.label, hovered ? 255 : 236,
                hovered ? 255 : 242, hovered ? 255 : 255);
  }
}

void CloseUrlEditor() {
  gUrlEditorOpen.store(false);
  gUrlEditorError.store(false);
  gUrlHoverKey.store(-1);
  gHudHoverButton.store(-1);
}

void OpenUrlEditor() {
  {
    std::lock_guard<std::mutex> guard(gUrlEditorMutex);
    gUrlEditorText = ServerUrlForEditor(CurrentServerUrl());
  }
  gUrlEditorError.store(false);
  gUrlHoverKey.store(-1);
  gHudHoverButton.store(-1);
  gUrlEditorOpen.store(true);
  LOGI("UI: server editor opened");
}

void ActivateUrlKey(int index, int width, int height) {
  const UrlEditorLayout l = BuildUrlEditorLayout(width, height);
  if (index < 0 || index >= static_cast<int>(l.keys.size())) return;
  const UrlKey key = l.keys[index];
  bool close = false;
  bool save = false;
  std::string savedUrl;
  {
    std::lock_guard<std::mutex> guard(gUrlEditorMutex);
    if (!gUrlEditorOpen.load()) return;
    switch (key.kind) {
      case kUrlKeyChar:
        if (gUrlEditorText.size() < 64) gUrlEditorText.push_back(key.ch);
        gUrlEditorError.store(false);
        break;
      case kUrlKeyDel:
        if (!gUrlEditorText.empty()) gUrlEditorText.pop_back();
        gUrlEditorError.store(false);
        break;
      case kUrlKeyClear:
        gUrlEditorText.clear();
        gUrlEditorError.store(false);
        break;
      case kUrlKeyCancel:
        close = true;
        break;
      case kUrlKeyOk: {
        const std::string normalized = NormalizeServerUrl(gUrlEditorText);
        if (normalized.empty()) {
          gUrlEditorError.store(true);
        } else {
          savedUrl = normalized;
          save = true;
          close = true;
        }
        break;
      }
    }
  }
  if (save) {
    SaveServerUrl(savedUrl);
    RequestWsReconnect();
  }
  if (close) CloseUrlEditor();
}

// Latest one-second window values, published by the stats loggers.
std::atomic<float> gStatUpFps{0.f};
std::atomic<float> gStatDownFps{0.f};
std::atomic<float> gStatUpKBps{0.f};
std::atomic<float> gStatDownKBps{0.f};
std::atomic<float> gStatEndToEndMs{0.f};

void RefreshHudLines(float outFps, float vstFps, float latencyMs, float upFps, float upKBps,
                     float downFps, float downKBps) {
  char outVal[24];
  char vstVal[24];
  char latVal[24];
  char upVal[40];
  char dnVal[40];
  std::snprintf(outVal, sizeof outVal, "%.1f FPS", outFps);
  std::snprintf(vstVal, sizeof vstVal, "%.1f FPS", vstFps);
  std::snprintf(latVal, sizeof latVal, "%.0f MS", latencyMs);
  std::snprintf(upVal, sizeof upVal, "%.1f FPS  %.1f KB/S", upFps, upKBps);
  std::snprintf(dnVal, sizeof dnVal, "%.1f FPS  %.1f KB/S", downFps, downKBps);
  std::lock_guard<std::mutex> guard(gHudMutex);
  gHudMetrics = {
      {"OUT", outVal, 96, 224, 255},
      {"VST", vstVal, 96, 246, 208},
      {"LAT", latVal, 255, 198, 112},
      {"UP ", upVal, 132, 178, 255},
      {"DN ", dnVal, 204, 154, 255},
  };
}

void DrawHudOverlay(std::vector<uint8_t>& rgba, int width, int height) {
  if (width <= 0 || height <= 0) return;
  std::vector<HudMetric> metrics;
  {
    std::lock_guard<std::mutex> guard(gHudMutex);
    metrics = gHudMetrics;
  }
  const MirrorLayout layout = GetMirrorLayout(width, height);

  // Ornamental beveled frame: bright gilt edge, dark chamfer, thin inner highlight.
  const int inset = layout.frameInset;
  const int fx0 = inset;
  const int fy0 = inset;
  const int fx1 = width - inset;
  const int fy1 = height - inset;
  StrokeRoundedRect(rgba, width, height, fx0, fy0, fx1, fy1, layout.radius, layout.frameThick, 252, 228, 158,
                    255);
  const int chamfer = layout.frameThick * 45 / 100;
  StrokeRoundedRect(rgba, width, height, fx0 + chamfer, fy0 + chamfer, fx1 - chamfer, fy1 - chamfer,
                    layout.radius - chamfer, layout.frameThick - chamfer, 156, 114, 52, 240);
  StrokeRoundedRect(rgba, width, height, fx0 + layout.frameThick, fy0 + layout.frameThick,
                    fx1 - layout.frameThick, fy1 - layout.frameThick, layout.radius - layout.frameThick,
                    std::max(2, layout.frameThick / 6), 255, 248, 218, 220);

  // Corner gems sitting on the rounded frame corners.
  const float arcX = fx0 + layout.radius;
  const float arcY = fy0 + layout.radius;
  const float gemDist = std::max(1.f, layout.radius - layout.frameThick * 0.5f);
  const float gemOff = gemDist * 0.7071f;
  const float gemHalf = std::max(3.f, layout.frameThick * 0.55f);
  const float corners[4][2] = {{arcX - gemOff, arcY - gemOff},
                               {fx1 - layout.radius + gemOff, arcY - gemOff},
                               {arcX - gemOff, fy1 - layout.radius + gemOff},
                               {fx1 - layout.radius + gemOff, fy1 - layout.radius + gemOff}};
  for (int i = 0; i < 4; ++i) {
    FillDiamond(rgba, width, height, corners[i][0], corners[i][1], gemHalf + 2, 255, 240, 190, 140);
    FillDiamond(rgba, width, height, corners[i][0], corners[i][1], gemHalf, 110, 226, 255, 255);
    FillDiamond(rgba, width, height, corners[i][0], corners[i][1], gemHalf * 0.42f, 255, 255, 255, 255);
  }

  // Title bar with flanking gradient lines.
  {
    const int titleScale = std::max(2, width / 250);
    const std::string title = "MAGIC MIRROR";
    const int textW = HudTextWidth(title, titleScale);
    const int penX = (width - textW) / 2;
    const int penY = (layout.titleY0 + layout.titleY1) / 2 - (7 * titleScale) / 2;
    DrawHudText(rgba, width, height, titleScale, penX, penY, title, 255, 240, 198);
    const int lineY = (layout.titleY0 + layout.titleY1) / 2;
    const int leftStart = layout.picAreaX0 + width * 18 / 1000;
    const int leftEnd = penX - width * 22 / 1000;
    if (leftEnd > leftStart + 12) {
      FillRoundedRect(rgba, width, height, leftStart, lineY - 2, leftEnd, lineY + 2, 2.f, 255, 222, 150, 200);
      FillDiamond(rgba, width, height, static_cast<float>(leftStart), static_cast<float>(lineY), 6.f, 120,
                  232, 255, 255);
    }
    const int rightStart = penX + textW + width * 22 / 1000;
    const int rightEnd = layout.picAreaX1 - width * 18 / 1000;
    if (rightEnd > rightStart + 12) {
      FillRoundedRect(rgba, width, height, rightStart, lineY - 2, rightEnd, lineY + 2, 2.f, 255, 222, 150, 200);
      FillDiamond(rgba, width, height, static_cast<float>(rightEnd), static_cast<float>(lineY), 6.f, 120,
                  232, 255, 255);
    }
  }

  // Gilt bezel around the picture itself.
  if (gPicX1 > gPicX0 && gPicY1 > gPicY0) {
    const float picRadius = width * 10 / 1000.f;
    const int bezel = std::max(2, width / 200);
    StrokeRoundedRect(rgba, width, height, gPicX0 - bezel, gPicY0 - bezel, gPicX1 + bezel, gPicY1 + bezel,
                      picRadius + bezel, bezel, 255, 236, 176, 240);
  }

  if (metrics.size() < 5) return;

  // Bottom stats panel: dark glass card with rounded metric pills.
  const float panelRadius = width * 20 / 1000.f;
  FillRoundedRect(rgba, width, height, layout.panelX0, layout.panelY0, layout.panelX1, layout.panelY1,
                  panelRadius, 12, 18, 34, 242);
  StrokeRoundedRect(rgba, width, height, layout.panelX0, layout.panelY0, layout.panelX1, layout.panelY1,
                    panelRadius, std::max(2, width / 420), 96, 128, 198, 220);
  const int pad = std::max(6, width / 120);
  const int innerX0 = layout.panelX0 + pad;
  const int innerX1 = layout.panelX1 - pad;
  const int innerY0 = layout.panelY0 + pad;
  const int innerY1 = layout.panelY1 - pad;
  const int rows = 4;
  const int gap = std::max(4, height / 180);
  const int rowH = (innerY1 - innerY0 - gap * (rows - 1)) / rows;
  if (rowH <= 0) return;
  const int textScale = std::max(1, std::min(width / 340, rowH / 8));
  const float pillRadius = rowH * 0.42f;
  const int barPad = std::max(4, width / 150);
  const int barW = std::max(3, width / 180);
  auto drawPill = [&](int px0, int py0, int px1, int py1, const HudMetric& m) {
    FillRoundedRect(rgba, width, height, px0, py0, px1, py1, pillRadius, 26, 34, 58, 242);
    StrokeRoundedRect(rgba, width, height, px0, py0, px1, py1, pillRadius, std::max(1, width / 700), m.r,
                      m.g, m.b, 96);
    FillRoundedRect(rgba, width, height, px0 + barPad, py0 + (py1 - py0) / 4, px0 + barPad + barW,
                    py1 - (py1 - py0) / 4, barW * 0.5f, m.r, m.g, m.b, 255);
    const int textPenY = py0 + ((py1 - py0) - 7 * textScale) / 2;
    int penX = px0 + barPad + barW + std::max(6, width / 130);
    DrawHudText(rgba, width, height, textScale, penX, textPenY, m.label, m.r, m.g, m.b);
    penX += (static_cast<int>(m.label.size()) + 1) * 6 * textScale;
    DrawHudText(rgba, width, height, textScale, penX, textPenY, m.value, 238, 244, 255);
  };
  const int colGap = gap;
  const int halfW = (innerX1 - innerX0 - colGap) / 2;
  drawPill(innerX0, innerY0, innerX0 + halfW, innerY0 + rowH, metrics[0]);
  drawPill(innerX0 + halfW + colGap, innerY0, innerX1, innerY0 + rowH, metrics[1]);
  for (int r = 1; r < rows; ++r) {
    const int py0 = innerY0 + r * (rowH + gap);
    drawPill(innerX0, py0, innerX1, py0 + rowH, metrics[1 + r]);
  }
}

// ---------------------------------------------------------------------------
// One-shot frame dumps used to verify the style transfer visually: the frame we upload
// and the first frame the server sends back.
void FileWriteCallback(void* context, void* data, int size) {
  std::fwrite(data, 1, static_cast<size_t>(size), static_cast<FILE*>(context));
}

std::string ExternalFilePath(const char* name) {
  auto* app = SecureMR::ReadbackCheck::gapp;
  if (app == nullptr || app->activity == nullptr) return {};
  return std::string(app->activity->externalDataPath) + "/" + name;
}

void DumpUploadFrameOnce(const std::vector<uint8_t>& rgb, int w, int h) {
  static std::atomic<bool> done{false};
  if (rgb.empty() || w <= 0 || h <= 0 || done.exchange(true)) return;
  const std::string path = ExternalFilePath("send_first.jpg");
  if (path.empty()) return;
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    stbi_write_jpg_to_func(FileWriteCallback, f, w, h, 3, rgb.data(), 90);
    std::fclose(f);
    LOGI("dumped uplink frame %s (%dx%d)", path.c_str(), w, h);
  }
}

void DumpReceivedFrameOnce(const uint8_t* jpeg, size_t size) {
  static std::atomic<bool> done{false};
  if (jpeg == nullptr || size == 0 || done.exchange(true)) return;
  const std::string path = ExternalFilePath("recv_first.jpg");
  if (path.empty()) return;
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    std::fwrite(jpeg, 1, size, f);
    std::fclose(f);
    LOGI("dumped received frame %s (%zu bytes)", path.c_str(), size);
  }
}

// Hardware H.264 encoder (NDK MediaCodec). The server accepts the same Annex-B stream that
// WebCodecs produces in v2_main.js (avc1.42E028, latencyMode "realtime", avc.format "annexb").
struct H264Encoder {
  AMediaCodec* codec = nullptr;
  int width = 0;
  int height = 0;
  int64_t ptsUs = 0;
  std::vector<uint8_t> csd;    // SPS/PPS, prepended to every key frame
  std::vector<uint8_t> nv12;

  void Release() {
    if (codec != nullptr) {
      AMediaCodec_stop(codec);
      AMediaCodec_delete(codec);
      codec = nullptr;
    }
    csd.clear();
    width = 0;
    height = 0;
    ptsUs = 0;
  }

  bool Ensure(int w, int h) {
    if (codec != nullptr && w == width && h == height) return true;
    Release();
    codec = AMediaCodec_createEncoderByType("video/avc");
    if (codec == nullptr) {
      LOGE("H264: no AVC encoder available");
      return false;
    }
    AMediaFormat* format = AMediaFormat_new();
    AMediaFormat_setString(format, AMEDIAFORMAT_KEY_MIME, "video/avc");
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_WIDTH, w);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_HEIGHT, h);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, 21);  // NV12
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_BIT_RATE, kUplinkBitrate);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_FRAME_RATE, kUplinkFps);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
    AMediaFormat_setInt32(format, "latency", 1);  // low latency mode
    AMediaFormat_setInt32(format, "repeat-previous-frame-after", 1000000 / kUplinkFps);
    media_status_t status =
        AMediaCodec_configure(codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(format);
    if (status != AMEDIA_OK) {
      LOGE("H264: configure failed (%d)", status);
      Release();
      return false;
    }
    status = AMediaCodec_start(codec);
    if (status != AMEDIA_OK) {
      LOGE("H264: start failed (%d)", status);
      Release();
      return false;
    }
    width = w;
    height = h;
    ptsUs = 0;
    LOGI("H264: hardware encoder ready %dx%d @%dfps, %d Mbps", w, h, kUplinkFps, kUplinkBitrate / 1000000);
    return true;
  }

  static uint8_t Clamp(float value) {
    if (value < 16.f) return 16;
    if (value > 235.f) return 235;
    return static_cast<uint8_t>(value);
  }

  static void RgbToNv12(const uint8_t* rgb, int w, int h, std::vector<uint8_t>& out) {
    out.resize(static_cast<size_t>(w) * h * 3 / 2);
    uint8_t* yPlane = out.data();
    uint8_t* uvPlane = out.data() + static_cast<size_t>(w) * h;
    for (int y = 0; y < h; ++y) {
      const uint8_t* src = rgb + static_cast<size_t>(y) * w * 3;
      uint8_t* dst = yPlane + static_cast<size_t>(y) * w;
      for (int x = 0; x < w; ++x) {
        const int r = src[x * 3];
        const int g = src[x * 3 + 1];
        const int b = src[x * 3 + 2];
        dst[x] = Clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
      }
    }
    for (int y = 0; y < h; y += 2) {
      const uint8_t* row0 = rgb + static_cast<size_t>(y) * w * 3;
      const uint8_t* row1 = rgb + static_cast<size_t>(std::min(y + 1, h - 1)) * w * 3;
      uint8_t* dst = uvPlane + static_cast<size_t>(y / 2) * w;
      for (int x = 0; x < w; x += 2) {
        int r = 0;
        int g = 0;
        int b = 0;
        for (int dy = 0; dy < 2; ++dy) {
          const uint8_t* row = dy == 0 ? row0 : row1;
          for (int dx = 0; dx < 2; ++dx) {
            r += row[(x + dx) * 3];
            g += row[(x + dx) * 3 + 1];
            b += row[(x + dx) * 3 + 2];
          }
        }
        r >>= 2;
        g >>= 2;
        b >>= 2;
        // NV12 interleaves U(Cb) first, then V(Cr). BT.601 limited range.
        dst[x] = static_cast<uint8_t>(
            std::min(240, std::max(16, ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128)));  // U (Cb)
        dst[x + 1] = static_cast<uint8_t>(
            std::min(240, std::max(16, ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128)));  // V (Cr)
      }
    }
  }

  // Returns false when the frame was dropped (encoder busy / not available).
  bool Encode(const uint8_t* rgb, int w, int h, std::vector<uint8_t>& out) {
    out.clear();
    if (!Ensure(w, h)) return false;
    RgbToNv12(rgb, w, h, nv12);

    const ssize_t inIndex = AMediaCodec_dequeueInputBuffer(codec, 0);
    if (inIndex < 0) return false;  // encoder has no free input slot, drop this frame
    size_t capacity = 0;
    uint8_t* inBuffer = AMediaCodec_getInputBuffer(codec, inIndex, &capacity);
    if (inBuffer == nullptr || capacity < nv12.size()) {
      AMediaCodec_queueInputBuffer(codec, inIndex, 0, 0, ptsUs, 0);
      return false;
    }
    std::memcpy(inBuffer, nv12.data(), nv12.size());
    ptsUs += 1000000 / kUplinkFps;
    AMediaCodec_queueInputBuffer(codec, inIndex, 0, nv12.size(), ptsUs, 0);

    AMediaCodecBufferInfo info{};
    ssize_t outIndex = 0;
    while ((outIndex = AMediaCodec_dequeueOutputBuffer(codec, &info, 2000)) >= 0) {
      size_t outCapacity = 0;
      uint8_t* outBuffer = AMediaCodec_getOutputBuffer(codec, outIndex, &outCapacity);
      if (outBuffer != nullptr && info.size > 0) {
        if ((info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0) {
          csd.assign(outBuffer + info.offset, outBuffer + info.offset + info.size);
        } else {
          // BUFFER_FLAG_KEY_FRAME (1) is not exported by the NDK header, but MediaCodec uses it.
          const bool keyFrame = (info.flags & 1) != 0;
          if (keyFrame && !csd.empty()) out.insert(out.end(), csd.begin(), csd.end());
          out.insert(out.end(), outBuffer + info.offset, outBuffer + info.offset + info.size);
        }
      }
      AMediaCodec_releaseOutputBuffer(codec, outIndex, false);
    }
    return !out.empty();
  }
};

H264Encoder gEncoder;

// Header helpers that never throw: the server payloads are not under our control.
std::string TextField(const nlohmann::json& json, const char* key, const std::string& fallback = "") {
  const auto it = json.find(key);
  if (it != json.end() && it->is_string()) return it->get<std::string>();
  return fallback;
}

int64_t NumberField(const nlohmann::json& json, const char* key, int64_t fallback = 0) {
  const auto it = json.find(key);
  if (it == json.end()) return fallback;
  if (it->is_number_integer()) return it->get<int64_t>();
  if (it->is_number_float()) return static_cast<int64_t>(it->get<double>());
  return fallback;
}

// Maps the square readback tensor onto the 16:9 stream canvas without distorting the picture:
// centre-crop the source to the destination aspect ratio, then scale uniformly (nearest
// neighbour, coordinates precomputed once per call). Debug builds compile at -O0, so a bilinear
// loop cost ~60-140 ms per 512->840 frame and held the uplink at 6-10 fps.
void ResizeRgbCenterCrop(const std::vector<uint8_t>& src, int sw, int sh, int dw, int dh,
                         std::vector<uint8_t>& dst) {
  dst.resize(static_cast<size_t>(dw) * dh * 3);
  mmfast::ResizeCenterCrop(src.data(), sw, sh, dst.data(), dw, dh);
}

std::string BuildStartPayload() {
  char prompt[PROP_VALUE_MAX] = {0};
  __system_property_get("debug.magicmirror.prompt", prompt);

  int64_t sessionId = 0;
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    // Re-sending "start" on a live socket re-configures the running session, so keep its id.
    if (gStream.sessionId == 0) gStream.sessionId = NowUnixMs();
    sessionId = gStream.sessionId;
    gStream.seq = 0;
    gStream.pendingMeta = false;
  }
  const std::string promptText =
      prompt[0] != '\0' ? std::string(prompt)
                        : std::string(kPromptPresets[gPromptIndex.load()].text);
  nlohmann::json payload;
  payload["type"] = "start";
  payload["session_id"] = sessionId;
  payload["prompt"] = promptText;
  payload["width"] = kStreamWidth;
  payload["height"] = kStreamHeight;
  payload["num_inference_steps"] = 1;
  payload["use_pe"] = false;
  payload["detection_mode"] = "off";
  payload["seed"] = 42;
  payload["kv_reset_frames"] = 0;
  payload["output_quality"] = 70;
  payload["fps"] = kUplinkFps;
  payload["output_codec"] = "h264";
  payload["input_codec"] = "h264";
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.sessionId = sessionId;
    gStream.seq = 0;
  }
  return payload.dump();
}

void OnWsText(const std::string& text) {
  nlohmann::json msg = nlohmann::json::parse(text, nullptr, false);
  if (msg.is_discarded() || !msg.is_object()) {
    LOGE("WS: unparsable text message");
    return;
  }
  const std::string type = TextField(msg, "type");

  if (type == "output_frame") {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.pendingMeta = true;
    gStream.pendingCaptureMs = NumberField(msg, "t_capture_ms");
    const auto keyIt = msg.find("key");
    gStream.pendingKey = keyIt != msg.end() && keyIt->is_boolean() && keyIt->get<bool>();
    return;
  }
  if (type == "started") {
    const int width = static_cast<int>(NumberField(msg, "width"));
    const int height = static_cast<int>(NumberField(msg, "height"));
    const std::string outputCodec = TextField(msg, "output_codec", "mjpeg");
    const std::string inputCodec = TextField(msg, "input_codec", "mjpeg");
    gOutputH264.store(outputCodec == "h264");
    gSessionWidth.store(width);
    gSessionHeight.store(height);
    ResetH264OutputState();
    {
      std::lock_guard<std::mutex> guard(gStreamMutex);
      gStream.streaming = true;
      gStream.windowStart = std::chrono::steady_clock::now();
      gStream.bytesSentAtWindowStart = gStream.bytesSent;
      gStream.bytesReceivedAtWindowStart = gStream.bytesReceived;
      gStream.sentInWindow = 0;
      gStream.recvInWindow = 0;
      gStream.windowEncodeMs = 0.0;
      gStream.windowLatencyMs = 0.0;
    }
    LOGI("WS: session started (%dx%d, input=%s, output=%s)", width, height, inputCodec.c_str(),
         outputCodec.c_str());
    return;
  }
  if (type == "error") {
    {
      std::lock_guard<std::mutex> guard(gStreamMutex);
      gStream.streaming = false;
    }
    LOGE("WS: server error: %s", text.c_str());
    return;
  }
  if (type == "queue_position") {
    LOGI("WS: queued, ahead=%lld", static_cast<long long>(NumberField(msg, "ahead")));
    return;
  }
  // Per-frame bookkeeping: too chatty for logcat, the summary line covers it.
  if (type == "accepted" || type == "chunk_start" || type == "chunk_done" || type == "pong") return;
  LOGI("WS: %s", text.c_str());
}

void OnWsBinary(const uint8_t* data, size_t size) {
  if (data == nullptr || size == 0) return;
  const bool isH264 = gOutputH264.load();
  int64_t captureMs = 0;
  bool key = false;
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.bytesReceived += size;
    if (gStream.pendingMeta) {
      captureMs = gStream.pendingCaptureMs;
      key = gStream.pendingKey;
      gStream.pendingMeta = false;
    }
  }
  if (isH264) {
    {
      std::lock_guard<std::mutex> guard(gH264Mutex);
      if (gH264WaitKey) {
        if (!key) {
          gH264Dropped++;
          return;
        }
        gH264WaitKey = false;
      }
      if (gH264Queue.size() >= kH264QueueCapacity) {
        // Delta frames must stay in sequence: drop the backlog and restart at the next keyframe.
        gH264Queue.clear();
        gH264WaitKey = true;
        gH264Dropped++;
        return;
      }
      PendingH264Frame frame;
      frame.data.assign(data, data + size);
      frame.captureMs = captureMs;
      frame.key = key;
      gH264Queue.push_back(std::move(frame));
    }
    gH264Cv.notify_one();
    DumpReceivedFrameOnce(data, size);
    return;
  }
  {
    std::lock_guard<std::mutex> guard(gJpegMutex);
    if (gPendingJpeg.valid) gJpegOverwritten++;
    gPendingJpeg.data.assign(data, data + size);
    gPendingJpeg.captureMs = captureMs;
    gPendingJpeg.valid = true;
  }
  gJpegCv.notify_one();
  DumpReceivedFrameOnce(data, size);
}

void LogStreamStatsIfDue() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> guard(gStreamMutex);
  if (gStream.windowStart.time_since_epoch().count() == 0) {
    gStream.windowStart = now;
    return;
  }
  const double windowMs =
      std::chrono::duration<double, std::milli>(now - gStream.windowStart).count();
  if (windowMs < 1000.0) return;

  const double upFps = gStream.sentInWindow * 1000.0 / windowMs;
  const double downFps = gStream.recvInWindow * 1000.0 / windowMs;
  const double encodeMs =
      gStream.sentInWindow > 0 ? gStream.windowEncodeMs / gStream.sentInWindow : 0.0;
  const double latencyMs =
      gStream.recvInWindow > 0 ? gStream.windowLatencyMs / gStream.recvInWindow : 0.0;
  const double upKBps =
      (gStream.bytesSent - gStream.bytesSentAtWindowStart) * 1000.0 / windowMs / 1024.0;
  const double downKBps =
      (gStream.bytesReceived - gStream.bytesReceivedAtWindowStart) * 1000.0 / windowMs / 1024.0;
  LOGI("WS stream: %s, up %.1f fps (h264 %.1f ms, total %u, queued %zu), down %.1f fps (%.0f ms end-to-end, "
       "total %u, decode errors %u), sent %.1f MB, dropped %u, pending jpeg %zu (overwritten %u), "
       "h264 queue %zu (dropped %u), up %.1f KB/s, down %.1f KB/s",
       gStream.streaming ? "streaming" : (gStream.connected ? "connected" : "offline"), upFps,
       encodeMs, gStream.framesSent, QueuedFrameCount(), downFps, latencyMs, gStream.framesReceived,
       gStream.framesDecodeFailed, gStream.bytesSent / (1024.0 * 1024.0), gSendDropped.load(),
       PendingJpegDepth(), gJpegOverwritten.load(), PendingH264Depth(), gH264Dropped.load(), upKBps,
       downKBps);

  gStatUpFps.store(static_cast<float>(upFps));
  gStatDownFps.store(static_cast<float>(downFps));
  gStatUpKBps.store(static_cast<float>(upKBps));
  gStatDownKBps.store(static_cast<float>(downKBps));
  gStatEndToEndMs.store(static_cast<float>(latencyMs));

  gStream.bytesSentAtWindowStart = gStream.bytesSent;
  gStream.bytesReceivedAtWindowStart = gStream.bytesReceived;
  gStream.sentInWindow = 0;
  gStream.recvInWindow = 0;
  gStream.windowEncodeMs = 0.0;
  gStream.windowLatencyMs = 0.0;
  gStream.windowStart = now;
}

}  // namespace

#ifdef __cplusplus
extern "C" {
#endif

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_ReadbackActivity_nativeInitStorage(JNIEnv* env,
                                                                                   jclass,
                                                                                   jstring filesDir)
{
  if (filesDir == nullptr) return;
  const char* utf = env->GetStringUTFChars(filesDir, nullptr);
  if (utf == nullptr) return;
  {
    std::lock_guard<std::mutex> guard(gStorageMutex);
    gInternalFilesDir = utf;
  }
  env->ReleaseStringUTFChars(filesDir, utf);
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_ReadbackActivity_nativeSetPermission(
    JNIEnv* env,
    jclass,
    jstring permission,
    jboolean granted)
{
  const char* permUtf = env->GetStringUTFChars(permission, nullptr);
  std::string perm(permUtf);
  env->ReleaseStringUTFChars(permission, permUtf);

  bool isGranted = (granted == JNI_TRUE);

  {
    std::lock_guard<std::mutex> lock(g_permMutex);
    if (perm == "android.permission.CAMERA")
      gPermissionCamera = isGranted;
  }
}

JNIEXPORT jstring JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_WsClient_nativeServerUrl(JNIEnv* env, jclass)
{
  const std::string url = CurrentServerUrl();
  return env->NewStringUTF(url.c_str());
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_WsClient_nativeOnOpen(JNIEnv* env, jclass clazz)
{
  {
    std::lock_guard<std::mutex> guard(gClassMutex);
    env->GetJavaVM(&gVm);
    if (gWsClientClass == nullptr) {
      gWsClientClass = static_cast<jclass>(env->NewGlobalRef(clazz));
      gSendTextMethod = env->GetStaticMethodID(gWsClientClass, "sendText", "(Ljava/lang/String;)V");
      gSendBinaryMethod = env->GetStaticMethodID(gWsClientClass, "sendBinary", "([B)V");
      gStopMethod = env->GetStaticMethodID(gWsClientClass, "stop", "()V");
      if (env->ExceptionCheck()) env->ExceptionClear();
    }
    if (gReadbackClass == nullptr) {
      jclass local = env->FindClass("com/bytedance/pico/secure_mr_demo/readback/ReadbackActivity");
      if (local != nullptr) {
        gReadbackClass = static_cast<jclass>(env->NewGlobalRef(local));
        gDecodeJpegMethod = env->GetStaticMethodID(gReadbackClass, "decodeJpegFrame",
                                                   "([B)Landroid/graphics/Bitmap;");
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(local);
      } else {
        env->ExceptionClear();
      }
    }
    if (gH264DecoderClass == nullptr) {
      jclass local = env->FindClass("com/bytedance/pico/secure_mr_demo/readback/H264OutputDecoder");
      if (local != nullptr) {
        gH264DecoderClass = static_cast<jclass>(env->NewGlobalRef(local));
        gH264DecodeMethod = env->GetStaticMethodID(gH264DecoderClass, "decode", "([BIIZ)[B");
        gH264ResetMethod = env->GetStaticMethodID(gH264DecoderClass, "reset", "()V");
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(local);
      } else {
        env->ExceptionClear();
      }
    }
  }
  gOutputH264.store(false);
  ResetH264OutputState();
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.connected = true;
    gStream.streaming = false;
    gStream.pendingMeta = false;
    gStream.seq = 0;
    gStream.framesSent = 0;
    gStream.framesReceived = 0;
    gStream.framesDecodeFailed = 0;
    gStream.bytesSent = 0;
    gStream.bytesReceived = 0;
    gStream.bytesSentAtWindowStart = 0;
    gStream.bytesReceivedAtWindowStart = 0;
    gStream.windowStart = std::chrono::steady_clock::now();
    gStream.sentInWindow = 0;
    gStream.recvInWindow = 0;
    gStream.windowEncodeMs = 0.0;
    gStream.windowLatencyMs = 0.0;
  }
  LOGI("WS: socket open, sending start request");
  const std::string payload = BuildStartPayload();
  LOGI("WS: start payload (%zu bytes): %s", payload.size(), payload.c_str());
  StreamSendText(payload);
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_WsClient_nativeOnText(JNIEnv* env, jclass,
                                                                      jstring text)
{
  const char* utf = env->GetStringUTFChars(text, nullptr);
  std::string copy = utf != nullptr ? utf : "";
  if (utf != nullptr) env->ReleaseStringUTFChars(text, utf);
  OnWsText(copy);
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_WsClient_nativeOnBinary(JNIEnv* env, jclass,
                                                                         jbyteArray data)
{
  const jsize size = env->GetArrayLength(data);
  if (size <= 0) return;
  std::vector<uint8_t> buffer(static_cast<size_t>(size));
  env->GetByteArrayRegion(data, 0, size, reinterpret_cast<jbyte*>(buffer.data()));
  OnWsBinary(buffer.data(), buffer.size());
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_WsClient_nativeOnClosed(JNIEnv* env, jclass,
                                                                         jstring reason)
{
  const char* utf = env->GetStringUTFChars(reason, nullptr);
  const std::string copy = utf != nullptr ? utf : "";
  if (utf != nullptr) env->ReleaseStringUTFChars(reason, utf);
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.connected = false;
    gStream.streaming = false;
    gStream.pendingMeta = false;
  }
  gOutputH264.store(false);
  ResetH264OutputState();
  LOGI("WS: connection closed (%s)", copy.c_str());
}

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_H264OutputDecoder_nativeYuv420ToRgb(
    JNIEnv* env, jclass, jobject yBuf, jobject uBuf, jobject vBuf, jint yRowStride,
    jint yPixelStride, jint uRowStride, jint uPixelStride, jint vRowStride, jint vPixelStride,
    jint width, jint height, jbyteArray outRgb)
{
  if (width <= 0 || height <= 0 || outRgb == nullptr) return;
  const auto* yBase = static_cast<const uint8_t*>(env->GetDirectBufferAddress(yBuf));
  const auto* uBase = static_cast<const uint8_t*>(env->GetDirectBufferAddress(uBuf));
  const auto* vBase = static_cast<const uint8_t*>(env->GetDirectBufferAddress(vBuf));
  if (yBase == nullptr || uBase == nullptr || vBase == nullptr) return;
  if (env->GetArrayLength(outRgb) < width * height * 3) return;

  auto* out = static_cast<uint8_t*>(env->GetPrimitiveArrayCritical(outRgb, nullptr));
  if (out == nullptr) return;
  // BT.601 limited-range YUV -> RGB24 (optimised hot path in fast_image.cpp).
  mmfast::Yuv420ToRgb(yBase, yRowStride, yPixelStride, uBase, uRowStride, uPixelStride, vBase,
                      vRowStride, vPixelStride, out, width, height);
  env->ReleasePrimitiveArrayCritical(outRgb, out, 0);
}

#ifdef __cplusplus
}
#endif

namespace SecureMR {

#ifdef XR_READBACK_USE_CPU
bool ReadbackCheck::isCpuBuffer = true;
#else
bool ReadbackCheck::isCpuBuffer = false;
#endif

struct android_app* ReadbackCheck::gapp = nullptr;

ReadbackCheck::ReadbackCheck(const XrInstance& instance, const XrSession& session)
    : xr_instance(instance), xr_session(session) {
  RefreshHudLines(0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f);
}

ReadbackCheck::~ReadbackCheck() {
  keepRunning = false;
  StopDecodeThread();
  StopUplinkThread();
  StopSendThread();
  StreamStopClient();
  if (readbackTexture != XR_NULL_HANDLE)
  {
    mReadbackController->ReleaseReadbackTexture(readbackTexture);
  }

  delete mReadbackController;
  if (pipelineInitializer && pipelineInitializer->joinable()) {
    pipelineInitializer->join();
  }
  for (auto& runner : pipelineRunners) {
    if (runner.joinable()) runner.join();
  }
}

void ReadbackCheck::CreateFramework() {
  LOGI("Request Permission");
  Log::Write(Log::Level::Info, "CreateFramework ...");
  frameworkSession = std::make_shared<FrameworkSession>(xr_instance, xr_session, kReadbackSize, kReadbackSize);
  Log::Write(Log::Level::Info, "CreateFramework done.");
}

void ReadbackCheck::CreatePipelines() {
  StartSendThread();
  StartUplinkThread();
  StartDecodeThread();
  pipelineInitializer = std::make_unique<std::thread>([this]() {
    // Note: global tensors must be created before they are referred
    //       in each individual pipeline
    CreateGlobalTensor();
    CreateRelaxMrReadBackPipeline();
    initialized.notify_all();
    pipelineAllInitialized = true;
  });

}

void ReadbackCheck::CreateGlobalTensor() {
  Log::Write(Log::Level::Info, "CreateGlobalTensor ...");
  if (isCpuBuffer)
  {
    vstOutputLeftUint8Global = std::make_shared<GlobalTensor>(
       frameworkSession,
       TensorAttribute{.dimensions = {kReadbackSize, kReadbackSize}, .channels = 3, .dataType = XR_SECURE_MR_TENSOR_DATA_TYPE_UINT8_PICO});
    assert(vstOutputLeftUint8Global != nullptr);
  }
  else {
    vstOutputLeftUint8Global = std::make_shared<GlobalTensor>(
        frameworkSession, TensorAttribute{.dimensions = {kReadbackSize, kReadbackSize},
                                          .channels = 3,
                                          .usage = XR_SECURE_MR_TENSOR_TYPE_MAT_DYNAMIC_TEXTURE_PICO,
                                          .dataType = XR_SECURE_MR_TENSOR_DATA_TYPE_DYNAMIC_TEXTURE_UINT8_PICO});

    assert(vstOutputLeftUint8Global != nullptr);
  }
  initializeGraphicsContext();
  mConfig.w = kReadbackSize; mConfig.h = kReadbackSize;
  mReadbackController = new ReadbackController(frameworkSession, vstOutputLeftUint8Global);
  mCurrentReadbackRequest = nullptr;
  Log::Write(Log::Level::Info, "CreateGlobalTensor Done...");
}


void ReadbackCheck::Tick()
{

  if (!pipelineAllInitialized || !gPermissionCamera) return;

  if (isCpuBuffer)
  {
    // cpu buffer
    if (!mCurrentReadbackRequest) {
      if (mReadbackController->RequestReadbackBuffer(mCurrentReadbackRequest)) {
        mRequestIssuedAt = std::chrono::steady_clock::now();
      }
    }
    else {
      XrReadbackTensorBufferPICO* result = nullptr;
      if (mReadbackController->TryAcquireReadbackBuffer(*mCurrentReadbackRequest, result)) {
        mCurrentReadbackRequest = nullptr;
        const double latencyMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mRequestIssuedAt).count();
        mLatencySumMs += latencyMs;
        mFramesInWindow++;
        mFramesAcquired++;
        CacheReadbackFrame(result);
        if (!mFirstFrameLogged) {
          mFirstFrameLogged = true;
          mStatsWindowStart = std::chrono::steady_clock::now();
          LOGI("first VST frame acquired and queued for display (latency %.1f ms, %dx%d)", latencyMs, mFrameW,
               mFrameH);
        }
        delete[] reinterpret_cast<char*>(result->buffer);
        delete result;
      }
    }
  }
  else
  {
    // hardware texture
    if (!mCurrentReadbackRequest) {
       mReadbackController->RequestReadbackTexture(mCurrentReadbackRequest);
    }
    else
    {
      if (readbackTexture == XR_NULL_HANDLE) {
        if (mReadbackController->TryAcquireReadbackTexture(*mCurrentReadbackRequest, readbackTexture)) {
          mCurrentReadbackRequest = nullptr;
        }
      }
      else
      {
        std::string path = gapp->activity->externalDataPath;
        path = path + "/output.png";
        OutputReadbackTextureToPath(readbackTexture, path);
      }
    }
  }

  LogStatsIfDue();
}

void ReadbackCheck::CacheReadbackFrame(const XrReadbackTensorBufferPICO* tensorBuffer) {
  const size_t expectedBytes = static_cast<size_t>(mConfig.w) * mConfig.h * 3;
  if (tensorBuffer == nullptr || tensorBuffer->buffer == nullptr || tensorBuffer->bufferCapacityInput < expectedBytes) {
    LOGE("unexpected readback buffer (size=%u, need=%zu)", tensorBuffer ? tensorBuffer->bufferCapacityInput : 0,
         expectedBytes);
    return;
  }
  const auto* src = reinterpret_cast<const uint8_t*>(tensorBuffer->buffer);

  bool changed = false;
  bool needRawCompose = false;
  {
    std::lock_guard<std::mutex> guard(gDisplayMutex);

    // Sample the frame to tell a live picture from a frozen one: if the readback keeps returning the
    // same tensor content, the frame on screen is stale even though the readback loop keeps running.
    changed = !mHasFrame || mFrameRgb.size() != expectedBytes;
    if (!changed) {
      const size_t stride = std::max<size_t>(1, expectedBytes / 4096);
      for (size_t i = 0; i < expectedBytes; i += stride) {
        if (mFrameRgb[i] != src[i]) {
          changed = true;
          break;
        }
      }
    }
    if (changed) {
      mUniqueFramesInWindow++;
      mFrameGeneration++;
      // Raw readback needs the overlay compose while no styled server frame exists yet, and
      // continuously while the side grip is held to preview the live camera picture (otherwise
      // the raw preview would freeze on the frame from the moment the grip was pressed).
      needRawCompose = !gStream.hasOutput || gShowRawPreview.load();
    }

    mFrameRgb.assign(src, src + expectedBytes);
    mFrameW = mConfig.w;
    mFrameH = mConfig.h;
    mHasFrame = true;
  }

  if (changed) {
    // Encoding runs on the uplink worker thread; the render thread only gets a wake-up.
    {
      std::lock_guard<std::mutex> guard(mUplinkMutex);
      mUplinkWake = true;
    }
    mUplinkCv.notify_one();
    if (needRawCompose) ComposeOverlayFromCurrent();
  }
}

void ReadbackCheck::SetOverlaySize(int width, int height) {
  mOverlayW = width;
  mOverlayH = height;
  Log::Write(Log::Level::Info, Fmt("Readback overlay size set to %dx%d", width, height));
}

bool ReadbackCheck::ComposeOverlayRgba(const uint8_t* src, int srcW, int srcH, int width, int height,
                                       std::vector<uint8_t>& out) {
  if (src == nullptr || srcW <= 0 || srcH <= 0 || width <= 0 || height <= 0) return false;

  const size_t outputBytes = static_cast<size_t>(width) * height * 4;
  if (out.size() != outputBytes) out.resize(outputBytes);

  const MirrorLayout layout = GetMirrorLayout(width, height);
  std::memset(out.data(), 0, out.size());

  // Solid dark "mirror face" inside the frame; the rounded corners stay transparent so the
  // quad blends into the room.
  const int faceInset = layout.frameInset + layout.frameThick - 1;
  FillRoundedRect(out, width, height, faceInset, faceInset, width - faceInset, height - faceInset,
                  std::max(2.f, layout.radius - layout.frameThick), 8, 11, 22, 255);

  // Keep the source aspect ratio (the server answers with its own output size, e.g. 840x480)
  // and centre the picture inside the area between the title bar and the stats panel.
  const int areaW = std::max(1, layout.picAreaX1 - layout.picAreaX0);
  const int areaH = std::max(1, layout.picAreaY1 - layout.picAreaY0);
  int fitW = areaW;
  int fitH = areaH;
  if (static_cast<long long>(srcW) * areaH >= static_cast<long long>(srcH) * areaW) {
    fitH = std::max(1, srcH * areaW / srcW);
  } else {
    fitW = std::max(1, srcW * areaH / srcH);
  }
  const int offsetX = layout.picAreaX0 + (areaW - fitW) / 2;
  const int offsetY = layout.picAreaY0 + (areaH - fitH) / 2;
  gPicX0 = offsetX;
  gPicY0 = offsetY;
  gPicX1 = offsetX + fitW;
  gPicY1 = offsetY + fitH;

  // Both sizes are constant while running, so the rescale tables are rebuilt only on change.
  if (static_cast<int>(mColOffsetX.size()) != fitW || mColMapSrcW != srcW) {
    mColOffsetX.resize(fitW);
    for (int x = 0; x < fitW; ++x) {
      mColOffsetX[x] = (x * srcW / fitW) * 3;
    }
    mColMapSrcW = srcW;
  }
  if (static_cast<int>(mRowOffsetY.size()) != fitH || mRowMapSrcH != srcH) {
    mRowOffsetY.resize(fitH);
    for (int y = 0; y < fitH; ++y) {
      mRowOffsetY[y] = (y * srcH / fitH) * srcW * 3;
    }
    mRowMapSrcH = srcH;
  }

  mmfast::FitRgbToOverlay(src, out.data(), width, mColOffsetX.data(), mRowOffsetY.data(), fitW, fitH,
                          offsetX, offsetY);
  return true;
}

void ReadbackCheck::ComposeOverlayFromCurrent() {
  // Serialises producers (readback tick during startup, decode worker afterwards).
  std::lock_guard<std::mutex> composeGuard(mComposeMutex);
  const int overlayW = mOverlayW;
  const int overlayH = mOverlayH;
  if (overlayW <= 0 || overlayH <= 0) return;

  int srcW = 0;
  int srcH = 0;
  bool haveSource = false;
  {
    std::lock_guard<std::mutex> guard(gDisplayMutex);
    const bool haveServer =
        gStream.hasOutput && gStream.outputW > 0 && gStream.outputH > 0 &&
        gStream.outputRgb.size() == static_cast<size_t>(gStream.outputW) * gStream.outputH * 3;
    const bool haveRaw = mHasFrame && mFrameW > 0 && mFrameH > 0 &&
                         mFrameRgb.size() == static_cast<size_t>(mFrameW) * mFrameH * 3;
    // The edited stream wins over the raw VST picture once the server answers, unless the
    // right grip is held to peek at the raw camera frame.
    if (!gShowRawPreview.load() && haveServer) {
      srcW = gStream.outputW;
      srcH = gStream.outputH;
      mComposeSrc.assign(gStream.outputRgb.begin(), gStream.outputRgb.end());
      haveSource = true;
    } else if (haveRaw) {
      srcW = mFrameW;
      srcH = mFrameH;
      mComposeSrc.assign(mFrameRgb.begin(), mFrameRgb.end());
      if (mFrameW == mFrameH && mFrameW == kReadbackSize) {
        // Centre-crop to the same framing as the styled output so the raw preview matches
        // the server picture exactly; keep the crop at readback resolution and let
        // ComposeOverlayRgba fit it to the mirror face (avoids a costly upscale on the compose path).
        constexpr int kPreviewW = kReadbackSize;
        constexpr int kPreviewH = (kReadbackSize * kStreamHeight + kStreamWidth / 2) / kStreamWidth;
        std::vector<uint8_t> cropped;
        ResizeRgbCenterCrop(mComposeSrc, srcW, srcH, kPreviewW, kPreviewH, cropped);
        mComposeSrc.swap(cropped);
        srcW = kPreviewW;
        srcH = kPreviewH;
      }
      haveSource = true;
    }
  }
  if (!haveSource) return;

  if (!ComposeOverlayRgba(mComposeSrc.data(), srcW, srcH, overlayW, overlayH, mBackRgba)) return;
  DrawHudOverlay(mBackRgba, overlayW, overlayH);
  DrawOverlayButtons(mBackRgba, overlayW, overlayH);
  DrawUrlEditor(mBackRgba, overlayW, overlayH);

  {
    std::lock_guard<std::mutex> guard(gDisplayMutex);
    mFrontRgba.swap(mBackRgba);
    mFrontW = overlayW;
    mFrontH = overlayH;
    mFrontNew = true;
  }
}

bool ReadbackCheck::UpdateOverlayRgba(int width, int height, std::vector<uint8_t>& outRgba) {
  if (width <= 0 || height <= 0) return false;

  std::lock_guard<std::mutex> guard(gDisplayMutex);

  // The render thread only swaps in the picture the worker composed; no conversion or upload
  // work happens here, and nothing is reported as changed while no new picture is ready.
  if (!mFrontNew || mFrontW != width || mFrontH != height ||
      mFrontRgba.size() != static_cast<size_t>(width) * height * 4) {
    return false;
  }
  if (outRgba.size() != mFrontRgba.size()) outRgba.resize(mFrontRgba.size());
  outRgba.swap(mFrontRgba);
  mFrontNew = false;
  if (!mOutputDisplayed && gStream.hasOutput) {
    mOutputDisplayed = true;
    LOGI("overlay now showing server output (%dx%d)", gStream.outputW, gStream.outputH);
  }
  return true;
}

void ReadbackCheck::StartUplinkThread() {
  if (mUplinkRunning.exchange(true)) return;
  mUplinkThread = std::thread([this]() { UplinkLoop(); });
}

void ReadbackCheck::StopUplinkThread() {
  {
    std::lock_guard<std::mutex> guard(mUplinkMutex);
    mUplinkWake = true;
  }
  if (!mUplinkRunning.exchange(false)) return;
  mUplinkCv.notify_all();
  if (mUplinkThread.joinable()) mUplinkThread.join();
}

void ReadbackCheck::UplinkLoop() {
  const int minIntervalMs = 1000 / kUplinkFps;
  std::vector<uint8_t> streamRgb;
  while (mUplinkRunning.load()) {
    {
      std::unique_lock<std::mutex> lock(mUplinkMutex);
      mUplinkCv.wait_for(lock, std::chrono::milliseconds(20),
                         [this] { return !mUplinkRunning.load() || mUplinkWake; });
      mUplinkWake = false;
      if (!mUplinkRunning.load()) break;
    }

    // Rate limit to kUplinkFps from the previous send, waiting here on the worker thread so a
    // late frame is still sent as soon as the interval allows instead of being skipped.
    bool streaming = false;
    for (;;) {
      int waitMs = 0;
      {
        std::lock_guard<std::mutex> guard(gStreamMutex);
        // Frames flow once the server acknowledged the session with "started".
        streaming = gStream.streaming;
        if (!streaming) break;
        if (gStream.lastSend.time_since_epoch().count() != 0) {
          const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - gStream.lastSend).count();
          if (elapsed < minIntervalMs) waitMs = static_cast<int>(minIntervalMs - elapsed);
        }
      }
      if (waitMs <= 0) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(std::min(waitMs, 5)));
      if (!mUplinkRunning.load()) return;
    }
    if (!streaming) continue;

    uint32_t generation = 0;
    std::vector<uint8_t> rgb;
    int width = 0;
    int height = 0;
    {
      std::lock_guard<std::mutex> guard(gDisplayMutex);
      if (!mHasFrame || mFrameRgb.empty() || mFrameGeneration == mLastEncodedGeneration) continue;
      generation = mFrameGeneration;
      width = mFrameW;
      height = mFrameH;
      rgb = mFrameRgb;
    }
    // Take the pacing timestamp before the resize/encode work so the whole per-frame CPU cost
    // counts inside the 1/20 s budget instead of being added on top of it.
    const auto frameTime = std::chrono::steady_clock::now();
    const uint8_t* pixels = rgb.data();
    int encodeW = width;
    int encodeH = height;
    if (width != kStreamWidth || height != kStreamHeight) {
      ResizeRgbCenterCrop(rgb, width, height, kStreamWidth, kStreamHeight, streamRgb);
      pixels = streamRgb.data();
      encodeW = kStreamWidth;
      encodeH = kStreamHeight;
    }

    const int64_t captureMs = NowUnixMs();
    const auto encodeStart = std::chrono::steady_clock::now();
    std::vector<uint8_t> encoded;
    if (!gEncoder.Encode(pixels, encodeW, encodeH, encoded)) continue;
    mLastEncodedGeneration = generation;
    const double encodeMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - encodeStart).count();

    int64_t sessionId = 0;
    uint32_t seq = 0;
    {
      std::lock_guard<std::mutex> guard(gStreamMutex);
      if (!gStream.streaming) continue;
      seq = ++gStream.seq;
      sessionId = gStream.sessionId;
      // Pace from when the frame was taken, not from when the encode finished, so the
      // resize and encode time is part of the 1/20 s budget instead of stretching the period.
      gStream.lastSend = frameTime;
      gStream.framesSent++;
      gStream.sentInWindow++;
      gStream.bytesSent += encoded.size();
      gStream.windowEncodeMs += encodeMs;
    }

    if (pixels == streamRgb.data()) {
      DumpUploadFrameOnce(streamRgb, encodeW, encodeH);
    } else {
      DumpUploadFrameOnce(rgb, encodeW, encodeH);
    }

    OutgoingFrame frame;
    frame.sessionId = sessionId;
    frame.seq = seq;
    frame.captureMs = captureMs;
    frame.data = std::move(encoded);
    EnqueueFrame(std::move(frame));
  }
}

void ReadbackCheck::StartDecodeThread() {
  if (mDecodeRunning.exchange(true)) return;
  mDecodeThread = std::thread([this]() { DecodeLoop(); });
}

void ReadbackCheck::StopDecodeThread() {
  if (!mDecodeRunning.exchange(false)) return;
  gJpegCv.notify_all();
  gH264Cv.notify_all();
  if (mDecodeThread.joinable()) mDecodeThread.join();
}

void ReadbackCheck::DecodeLoop() {
  std::vector<uint8_t> jpeg;
  std::vector<uint8_t> rgb;
  while (mDecodeRunning.load()) {
    // H264 output path (hardware decoded, chunks consumed in order).
    if (gOutputH264.load()) {
      PendingH264Frame chunk;
      bool got = false;
      {
        std::unique_lock<std::mutex> lock(gH264Mutex);
        gH264Cv.wait_for(lock, std::chrono::milliseconds(100), [this] {
          return !mDecodeRunning.load() || !gH264Queue.empty() || !gOutputH264.load();
        });
        if (gOutputH264.load() && !gH264Queue.empty()) {
          chunk = std::move(gH264Queue.front());
          gH264Queue.pop_front();
          got = true;
        }
      }
      if (!mDecodeRunning.load()) break;
      if (!got) continue;

      const int sessionWidth = gSessionWidth.load();
      const int sessionHeight = gSessionHeight.load();
      const int width = sessionWidth > 0 ? sessionWidth : kStreamWidth;
      const int height = sessionHeight > 0 ? sessionHeight : kStreamHeight;
      if (!DecodeH264NativeRgb(chunk.data, chunk.key, width, height, rgb)) continue;

      {
        std::lock_guard<std::mutex> guard(gDisplayMutex);
        gStream.outputRgb.swap(rgb);
        gStream.outputW = width;
        gStream.outputH = height;
        gStream.hasOutput = true;
      }
      const double latencyMs =
          chunk.captureMs > 0 ? static_cast<double>(NowUnixMs() - chunk.captureMs) : 0.0;
      RecordDecodedFrameAndAck(latencyMs);
      ComposeOverlayFromCurrent();
      continue;
    }

    // MJPEG path (fallback when the server answers with mjpeg): latest frame wins.
    jpeg.clear();
    int64_t captureMs = 0;
    {
      std::unique_lock<std::mutex> lock(gJpegMutex);
      gJpegCv.wait_for(lock, std::chrono::milliseconds(100), [this] {
        return !mDecodeRunning.load() || gPendingJpeg.valid;
      });
      if (!gPendingJpeg.valid) continue;
      jpeg.swap(gPendingJpeg.data);
      captureMs = gPendingJpeg.captureMs;
      gPendingJpeg.valid = false;
    }
    if (!mDecodeRunning.load()) break;

    int width = 0;
    int height = 0;
    if (!DecodeJpegNativeRgb(jpeg, rgb, width, height)) {
      // Fall back to the software decoder if the platform decoder is unavailable.
      int channels = 0;
      unsigned char* pixels =
          stbi_load_from_memory(jpeg.data(), static_cast<int>(jpeg.size()), &width, &height, &channels, 3);
      if (pixels == nullptr) {
        LOGE("WS: output JPEG decode failed (%zu bytes)", jpeg.size());
        std::lock_guard<std::mutex> guard(gStreamMutex);
        gStream.framesDecodeFailed++;
        continue;
      }
      rgb.assign(pixels, pixels + static_cast<size_t>(width) * height * 3);
      stbi_image_free(pixels);
    }

    {
      std::lock_guard<std::mutex> guard(gDisplayMutex);
      // Swap with the decode scratch buffer: no copy, and both buffers get reused each frame.
      gStream.outputRgb.swap(rgb);
      gStream.outputW = width;
      gStream.outputH = height;
      gStream.hasOutput = true;
    }

    const double latencyMs =
        captureMs > 0 ? static_cast<double>(NowUnixMs() - captureMs) : 0.0;
    RecordDecodedFrameAndAck(latencyMs);
    ComposeOverlayFromCurrent();
  }
}

void ReadbackCheck::CyclePrompt(int delta) {
  const int count = kPromptPresetCount;
  const int next = ((gPromptIndex.load() + delta) % count + count) % count;
  gPromptIndex.store(next);
  LOGI("WS: prompt preset %d/%d [%s] %s", next + 1, count, kPromptPresets[next].label,
       kPromptPresets[next].text);
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.streaming = false;  // wait for the new "started" before sending frames again
    gStream.pendingMeta = false;
  }
  StreamSendText(BuildStartPayload());
}

void ReadbackCheck::SetPromptPreset(int index) {
  const int count = kPromptPresetCount;
  if (index < 0) index = 0;
  if (index >= count) index = count - 1;
  if (gPromptIndex.exchange(index) == index) return;
  LOGI("WS: prompt preset %d/%d [%s] %s", index + 1, count, kPromptPresets[index].label,
       kPromptPresets[index].text);
  {
    std::lock_guard<std::mutex> guard(gStreamMutex);
    gStream.streaming = false;  // wait for the new "started" before sending frames again
    gStream.pendingMeta = false;
  }
  StreamSendText(BuildStartPayload());
}

void ReadbackCheck::SetRawPreview(bool show) {
  if (gShowRawPreview.exchange(show) != show) {
    ComposeOverlayFromCurrent();
  }
}

void ReadbackCheck::SetOverlayPointer(bool active, const XrVector3f& rayOrigin, const XrVector3f& rayEnd,
                                      float u, float v, bool pressed) {
  mPointerActive = active;
  mRayOrigin = rayOrigin;
  mRayEnd = rayEnd;
  mPointerU = u;
  mPointerV = v;

  int hover = -1;
  int keyHover = -1;
  const int width = mOverlayW;
  const int height = mOverlayH;
  const bool editorOpen = gUrlEditorOpen.load();
  if (active && width > 0 && height > 0 && u >= 0.f && u <= 1.f && v >= 0.f && v <= 1.f) {
    const int px = static_cast<int>(u * width);
    const int py = static_cast<int>(v * height);
    if (editorOpen) {
      const UrlEditorLayout l = BuildUrlEditorLayout(width, height);
      for (int i = 0; i < static_cast<int>(l.keys.size()); ++i) {
        const UrlKey& key = l.keys[i];
        if (px >= key.x0 && px <= key.x1 && py >= key.y0 && py <= key.y1) {
          keyHover = i;
          break;
        }
      }
    } else {
      HudButton buttons[3];
      GetOverlayButtons(width, height, buttons);
      for (int i = 0; i < 3; ++i) {
        if (px >= buttons[i].x0 && px <= buttons[i].x1 && py >= buttons[i].y0 && py <= buttons[i].y1) {
          hover = i;
          break;
        }
      }
    }
  }

  bool repaint = false;
  const int previousKeyHover = gUrlHoverKey.exchange(keyHover);
  if (editorOpen) {
    // Reuse the existing pointer feedback (green beam, enlarged cursor) for hovered keys.
    const int beamHover = keyHover >= 0 ? 0 : -1;
    const int previousBeamHover = gHudHoverButton.exchange(beamHover);
    repaint = previousKeyHover != keyHover || previousBeamHover != beamHover;
  } else {
    const int previousHover = gHudHoverButton.exchange(hover);
    repaint = previousHover != hover;
  }

  if (pressed && !mPointerPressed) {
    if (editorOpen) {
      if (keyHover >= 0) {
        ActivateUrlKey(keyHover, width, height);
        repaint = true;
      }
    } else if (hover >= 0) {
      if (hover == kServerButton) {
        OpenUrlEditor();
        repaint = true;
      } else {
        const int preset = hover == 0 ? kStyleButtonAnime : kStyleButtonPixel;
        if (gPromptIndex.load() != preset) {
          SetPromptPreset(preset);
          repaint = true;
        }
      }
    }
  }
  mPointerPressed = pressed;

  if (repaint) ComposeOverlayFromCurrent();
}

namespace {
inline XrVector3f RaySub(const XrVector3f& a, const XrVector3f& b) {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
inline XrVector3f RayCross(const XrVector3f& a, const XrVector3f& b) {
  return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline XrVector3f RayNormalize(const XrVector3f& v) {
  const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
  if (len < 1e-6f) return {0.f, 0.f, 1.f};
  return {v.x / len, v.y / len, v.z / len};
}
}  // namespace

bool ReadbackCheck::UpdateUserMesh(std::vector<Geometry::Vertex>& outVerts, std::vector<uint16_t>& outIdx,
                                   XrPosef& outWorldPose) {
  if (!mPointerActive) return false;
  XrVector3f dir = RaySub(mRayEnd, mRayOrigin);
  const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
  if (len < 1e-4f) return false;
  dir = {dir.x / len, dir.y / len, dir.z / len};

  // Two perpendicular ribbons along the ray so the beam is visible from any direction.
  const XrVector3f reference =
      std::fabs(dir.y) < 0.9f ? XrVector3f{0.f, 1.f, 0.f} : XrVector3f{1.f, 0.f, 0.f};
  const XrVector3f sideA = RayNormalize(RayCross(dir, reference));
  const XrVector3f sideB = RayNormalize(RayCross(dir, sideA));
  const float halfWidth = 0.0018f;
  // Highlight the beam when it points at one of the style buttons.
  const XrVector3f color = gHudHoverButton.load() >= 0 ? XrVector3f{0.35f, 1.0f, 0.55f}
                                                       : XrVector3f{0.25f, 0.85f, 1.0f};

  outWorldPose = XrPosef{};
  outWorldPose.orientation.w = 1.0f;
  outVerts.clear();
  outIdx.clear();
  auto addRibbon = [&](const XrVector3f& side) {
    const uint16_t base = static_cast<uint16_t>(outVerts.size());
    const XrVector3f offset{side.x * halfWidth, side.y * halfWidth, side.z * halfWidth};
    const XrVector3f corners[4] = {
        {mRayOrigin.x - offset.x, mRayOrigin.y - offset.y, mRayOrigin.z - offset.z},
        {mRayOrigin.x + offset.x, mRayOrigin.y + offset.y, mRayOrigin.z + offset.z},
        {mRayEnd.x + offset.x, mRayEnd.y + offset.y, mRayEnd.z + offset.z},
        {mRayEnd.x - offset.x, mRayEnd.y - offset.y, mRayEnd.z - offset.z},
    };
    for (const auto& corner : corners) {
      Geometry::Vertex vertex{};
      vertex.Position = corner;
      vertex.Color = color;
      outVerts.push_back(vertex);
    }
    outIdx.push_back(base + 0);
    outIdx.push_back(base + 1);
    outIdx.push_back(base + 2);
    outIdx.push_back(base + 0);
    outIdx.push_back(base + 2);
    outIdx.push_back(base + 3);
  };
  addRibbon(sideA);
  addRibbon(sideB);
  // The contact cursor is a separate topmost composition layer (see openxr_program.cpp) so it
  // is never covered by the mirror quad, buttons or the server address keyboard.
  return true;
}

void ReadbackCheck::LogStatsIfDue() {
  const auto now = std::chrono::steady_clock::now();
  if (mStatsWindowStart.time_since_epoch().count() == 0) return;
  const double windowMs = std::chrono::duration<double, std::milli>(now - mStatsWindowStart).count();
  if (windowMs < 1000.0) return;

  const uint32_t submits = mPipelineSubmits.load();
  const uint32_t submitsInWindow = submits - mPipelineSubmitsAtWindowStart;
  const double fps = mFramesInWindow * 1000.0 / windowMs;
  const double submitFps = submitsInWindow * 1000.0 / windowMs;
  const double uniqueFps = mUniqueFramesInWindow * 1000.0 / windowMs;
  const double avgLatencyMs = mFramesInWindow > 0 ? mLatencySumMs / mFramesInWindow : 0.0;
  LOGI("VST display: %.1f fps on screen (%.1f unique/s), %.1f pipeline submits/s, avg readback latency %.1f ms, "
       "total frames %u",
       fps, uniqueFps, submitFps, avgLatencyMs, mFramesAcquired);

  mFramesInWindow = 0;
  mUniqueFramesInWindow = 0;
  mLatencySumMs = 0.0;
  mPipelineSubmitsAtWindowStart = submits;
  mStatsWindowStart = now;

  LogStreamStatsIfDue();

  // Publish the readout for the overlay HUD and repaint even when the picture is frozen
  // (e.g. the stream stalled), so the numbers on screen keep updating.
  bool hasOutput = false;
  {
    std::lock_guard<std::mutex> guard(gDisplayMutex);
    hasOutput = gStream.hasOutput;
  }
  const float shownFps = hasOutput ? gStatDownFps.load() : static_cast<float>(uniqueFps);
  const float shownLatencyMs = hasOutput ? gStatEndToEndMs.load() : static_cast<float>(avgLatencyMs);
  RefreshHudLines(shownFps, static_cast<float>(uniqueFps), shownLatencyMs, gStatUpFps.load(),
                  gStatUpKBps.load(), gStatDownFps.load(), gStatDownKBps.load());
  ComposeOverlayFromCurrent();
}

void ReadbackCheck::RunPipelines() {
  pipelineRunners.emplace_back([this]() {
    {
      std::unique_lock<std::mutex> guard(initialized_mtx);
      initialized.wait(guard);
    }
    while (keepRunning) {
      RunRelaxMrReadBackPipeline();
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
  });
}

void ReadbackCheck::RequestPermission(struct android_app* app) {
  LOGI("RelaxMR Request Permission");
  ReadbackCheck::gapp = app;
  JNIEnv* env = nullptr;
  app->activity->vm->AttachCurrentThread(&env, nullptr);

  jobject activity = app->activity->clazz;        
  jclass  cls      = env->GetObjectClass(activity);
  jmethodID mid    = env->GetMethodID(cls, "requestCameraFromNative", "()V");
  env->CallVoidMethod(activity, mid);
}
void ReadbackCheck::OutputReadbackBufferToFile(const XrReadbackTensorBufferPICO* tensorBuffer, const std::string &path) {
  ImageRGB img;
  img.rgb.resize(tensorBuffer->bufferCapacityInput);
  std::memcpy(img.rgb.data(), tensorBuffer->buffer, tensorBuffer->bufferCapacityInput);
  img.w = mConfig.w;
  img.h = mConfig.h;
  LOGI("output path %s", path.c_str());
  stbi_write_png(path.c_str(), img.w, img.h, 3, img.rgb.data(), img.w * 3);
}

void ReadbackCheck::CreateRelaxMrReadBackPipeline() {
  LOGI("RelaxMR CreateRelaxMrReadBackPipeline");
  m_RelaxMrReadBackPipeline = std::make_shared<Pipeline>(frameworkSession);
  vstOutputLeftUint8Placeholder =
      PipelineTensor::PipelinePlaceholderLike(m_RelaxMrReadBackPipeline, vstOutputLeftUint8Global);
  m_RelaxMrReadBackPipeline->cameraAccess(nullptr, vstOutputLeftUint8Placeholder, nullptr, nullptr);
}

XrSecureMrPipelineRunPICO ReadbackCheck::RunRelaxMrReadBackPipeline(const XrSecureMrPipelineRunPICO pre) {
  mPipelineSubmits.fetch_add(1);
  return  m_RelaxMrReadBackPipeline->submit({{vstOutputLeftUint8Placeholder, vstOutputLeftUint8Global}},
                                            XR_NULL_HANDLE, nullptr);
}

std::shared_ptr<ISecureMR> CreateSecureMrProgram(const XrInstance& instance, const XrSession& session) {
  return std::make_shared<ReadbackCheck>(instance, session);
}
}  // namespace SecureMR