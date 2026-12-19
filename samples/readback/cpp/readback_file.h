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

#pragma once

#include "pch.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <random>
#include <xr_linear.h>
#include "logger.h"
#include "common.h"
#include "securemr_base.h"
#include "securemr_utils/adapter.hpp"
#include "securemr_utils/pipeline.h"
#include "securemr_utils/tensor.h"
#include "securemr_utils/rendercommand.h"
#include "securemr_utils/session.h"
#include "securemr_utils/readback.h"

#define READBACK_MODEL_PATH "detection.serialized.bin"
#define POSE_LANDMARK_MODEL_PATH "landmark.serialized.bin"
#define GLTF_PATH "pose_marker.gltf"
#define ANCHOR_MAT "anchors_1.mat"
#include "stb_image.h"
#include "stb_image_write.h"

#ifdef __cplusplus
extern "C" {
#endif

static std::mutex g_permMutex;
static bool gPermissionCamera = false;

JNIEXPORT void JNICALL
Java_com_bytedance_pico_secure_1mr_1demo_readback_ReadbackActivity_nativeSetPermission(
    JNIEnv* env,
    jclass,
    jstring permission,
    jboolean granted);
#ifdef __cplusplus
}
#endif

namespace SecureMR {

class ReadbackCheck : public ISecureMR {
 public:
  struct Config {
    int w = 768;
    int h = 768;
  };
  struct ImageRGB {
    int w = 0, h = 0;
    std::vector<uint8_t> rgb;
    bool valid() const { return w > 0 && h > 0 && rgb.size() == (size_t)w * h * 3; }
  };

  static struct android_app *gapp;

  ReadbackCheck(const XrInstance& instance, const XrSession& session);
  ~ReadbackCheck() override;
  void CreateFramework() override;
  void CreatePipelines() override;
  void RunPipelines() override;
  void RequestPermission(struct android_app* app) override;
  void Tick() override;

  [[nodiscard]] bool LoadingFinished() const override { return pipelineAllInitialized; }

  // The readback frame is shown on a head-locked quad, so the overlay must be enabled.
  [[nodiscard]] bool WantsScanOverlay() const override { return true; }
  void GetOverlayPreferredSize(int& width, int& height) const override {
    width = mConfig.w;
    height = mConfig.h;
  }
  void SetOverlaySize(int width, int height) override;
  bool UpdateOverlayRgba(int width, int height, std::vector<uint8_t>& outRgba) override;

  // Cycles the styling prompt (+1 = next preset, -1 = previous) and restarts the server session.
  void CyclePrompt(int delta) override;

  // Switches directly to a prompt preset (used by the style buttons below the overlay picture).
  void SetPromptPreset(int index);

  // Controller aim ray pointing at the overlay buttons; also drives the visible ray beam.
  void SetOverlayPointer(bool active, const XrVector3f& rayOrigin, const XrVector3f& rayEnd, float u,
                         float v, bool pressed) override;
  // Right grip held: show the raw VST frame instead of the stylized server output.
  void SetRawPreview(bool show) override;

  [[nodiscard]] bool WantsControllerVisualization() const override { return false; }
  [[nodiscard]] bool WantsUserMesh() const override { return true; }
  bool UpdateUserMesh(std::vector<struct Geometry::Vertex>& outVerts, std::vector<uint16_t>& outIdx,
                      XrPosef& outWorldPose) override;

 protected:
  /**
   * Create all the global tensors, must be called before create any pipelines
   */
  void CreateGlobalTensor();
  void CreateRelaxMrReadBackPipeline();

  XrSecureMrPipelineRunPICO RunRelaxMrReadBackPipeline(const XrSecureMrPipelineRunPICO pre = XR_NULL_HANDLE);

  void initializeGraphicsContext();
  void OutputReadbackBufferToFile(const XrReadbackTensorBufferPICO* tensorBuffer, const std::string &path);
  bool OutputReadbackTextureToPath(const XrReadbackTexturePICO& texture, const std::string& path);

  // Copies the last readback frame (RGB24) into the pending display frame and updates the stats window.
  void CacheReadbackFrame(const XrReadbackTensorBufferPICO* tensorBuffer);
  void LogStatsIfDue();

  // Runs on a worker thread: H264-encodes the newest readback frame and pushes it to the server.
  void StartUplinkThread();
  void StopUplinkThread();
  void UplinkLoop();

  // Runs on a worker thread: decodes the newest server JPEG and updates the overlay.
  void StartDecodeThread();
  void StopDecodeThread();
  void DecodeLoop();

  // Converts the newest available source frame (server output or raw readback) into the
  // overlay RGBA size on a worker thread, so the render thread only swaps buffers.
  void ComposeOverlayFromCurrent();
  bool ComposeOverlayRgba(const uint8_t* src, int srcW, int srcH, int width, int height,
                          std::vector<uint8_t>& out);
#ifdef XR_USE_GRAPHICS_API_VULKAN
  VkQueue queue;
  VkCommandPool cmdPool;
  void OutputVulkanTextureToPath(XrReadbackTextureImageVulkanPICO * vTexture, const std::string &path);
#endif
#ifdef XR_USE_GRAPHICS_API_OPENGL_ES
  void OutputOpenGLTextureToPath(XrReadbackTextureImageOpenGLPICO * vTexture, const std::string &path);
#endif

  XrInstance xr_instance;
  XrSession xr_session;
  static bool isCpuBuffer;

 private:
  /**
   *  Root framework
   */
  std::shared_ptr<FrameworkSession> frameworkSession;

  // Global tensors
  // Recall that global tensors are used to share data
  // between pipelines, and can also server as pipeline
  // execution condition

  /**
   * Caching the latest left-eye image --- shared between
   * the VST, the inference and the 2D-to-3D pipelines
   * <br/>
   * In R8G8B8 format
   */
  std::shared_ptr<GlobalTensor> vstOutputLeftUint8Global;

  std::shared_ptr<GlobalTensor> vstOutputLeftEyeUint8Global;

  /**
   * The pipeline where the detection algorithm is running. It intakes RGB image,
   * determine the region which it believes contains a human body, and outputs a
   * confidence score and an affine matrix from the RGB image to the region, in
   * <code>roiAffineGlobal</code>
   */
  std::shared_ptr<Pipeline> m_RelaxMrReadBackPipeline;

  // Placeholders for each pipeline
  // Recall placeholders are pipeline's local references to
  // global tensors, to avoid memory copy and competition
  // on the shared data between pipelines executed in different
  // threads.

  // Placeholders for the VST pipeline

  std::shared_ptr<PipelineTensor> vstOutputLeftUint8Placeholder;
 
  // Run-time control

  std::vector<std::thread> pipelineRunners;
  std::unique_ptr<std::thread> pipelineInitializer;
  std::condition_variable initialized;
  std::mutex initialized_mtx;

  bool keepRunning = true;
  bool pipelineAllInitialized = false;

  // controller for readback
  ReadbackController* mReadbackController = nullptr;
  ReadbackController::ReadbackRequest *mCurrentReadbackRequest = nullptr;
  XrReadbackTexturePICO readbackTexture = XR_NULL_HANDLE;
  Config mConfig;

  /**
   * Latest VST frame read back from SecureMR, kept as RGB24 so that
   * UpdateOverlayRgba (called on the render thread) can convert it straight
   * into the overlay RGBA buffer without an extra full-size copy.
   */
  std::vector<uint8_t> mFrameRgb;
  int mFrameW = 0;
  int mFrameH = 0;
  bool mHasFrame = false;

  // Nearest-neighbour lookup tables for the RGB24 -> overlay RGBA conversion
  // (both image sizes are constant for the lifetime of the session).
  std::vector<int> mColOffsetX;
  std::vector<int> mRowOffsetY;
  int mColMapSrcW = 0;
  int mRowMapSrcH = 0;
  int mOverlayW = 0;
  int mOverlayH = 0;

  // Frame-rate / latency statistics, logged once per second.
  std::chrono::steady_clock::time_point mRequestIssuedAt{};
  std::chrono::steady_clock::time_point mStatsWindowStart{};
  uint32_t mFramesAcquired = 0;
  uint32_t mFramesInWindow = 0;
  uint32_t mUniqueFramesInWindow = 0;
  double mLatencySumMs = 0.0;
  std::atomic<uint32_t> mPipelineSubmits{0};
  uint32_t mPipelineSubmitsAtWindowStart = 0;
  bool mFirstFrameLogged = false;

  // Off-thread uplink state (H264 encode + send). The generation counter tells the
  // uplink thread whether the readback produced a picture that differs from the last sent one.
  std::thread mUplinkThread;
  std::mutex mUplinkMutex;
  std::condition_variable mUplinkCv;
  bool mUplinkWake = false;
  std::atomic<bool> mUplinkRunning{false};
  uint32_t mFrameGeneration = 0;
  uint32_t mLastEncodedGeneration = 0;

  // Off-thread downlink worker (JPEG decode -> overlay compose).
  std::thread mDecodeThread;
  std::atomic<bool> mDecodeRunning{false};

  // Overlay RGBA double buffer: producers compose into mBackRgba, the render thread
  // swaps mFrontRgba into its staging buffer only when a new picture is ready.
  std::mutex mComposeMutex;
  std::vector<uint8_t> mComposeSrc;
  std::vector<uint8_t> mBackRgba;
  std::vector<uint8_t> mFrontRgba;
  int mFrontW = 0;
  int mFrontH = 0;
  bool mFrontNew = false;

  // Controller pointer state (main thread): ray endpoints in app space + overlay UV hit.
  bool mPointerActive = false;
  XrVector3f mRayOrigin{0.f, 0.f, 0.f};
  XrVector3f mRayEnd{0.f, 0.f, 0.f};
  float mPointerU = -1.f;
  float mPointerV = -1.f;
  bool mPointerPressed = false;

  // One-shot log once the overlay switches from the raw VST frame to the edited stream.
  bool mOutputDisplayed = false;
};

}  // namespace SecureMR
