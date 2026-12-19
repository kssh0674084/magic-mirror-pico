// Image hot paths kept in their own translation unit so they can be compiled with -O2
// without touching the SecureMR framework files (which must stay unoptimized).
#include "fast_image.h"
#include <cstdint>
#include <vector>

namespace mmfast {

void ResizeCenterCrop(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh) {
  if (src == nullptr || dst == nullptr || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
  int cropW = sw;
  int cropH = sh;
  int cropX = 0;
  int cropY = 0;
  if (static_cast<int64_t>(sw) * dh > static_cast<int64_t>(sh) * dw) {
    cropW = static_cast<int>(static_cast<int64_t>(sh) * dw / dh);
    if (cropW < 1) cropW = 1;
    if (cropW > sw) cropW = sw;
    cropX = (sw - cropW) / 2;
  } else if (static_cast<int64_t>(sw) * dh < static_cast<int64_t>(sh) * dw) {
    cropH = static_cast<int>(static_cast<int64_t>(sw) * dh / dw);
    if (cropH < 1) cropH = 1;
    if (cropH > sh) cropH = sh;
    cropY = (sh - cropH) / 2;
  }
  std::vector<int> xs(static_cast<size_t>(dw));
  const int sxStepNum = 2 * cropW;
  for (int x = 0; x < dw; ++x) {
    int sx = cropX + (x * sxStepNum + cropW) / (2 * dw);
    if (sx >= sw) sx = sw - 1;
    xs[static_cast<size_t>(x)] = sx * 3;
  }
  const int srcStride = sw * 3;
  const int dstStride = dw * 3;
  for (int y = 0; y < dh; ++y) {
    int sy = cropY + (y * (2 * cropH) + cropH) / (2 * dh);
    if (sy >= sh) sy = sh - 1;
    const uint8_t* row = src + static_cast<size_t>(sy) * srcStride;
    uint8_t* out = dst + static_cast<size_t>(y) * dstStride;
    for (int x = 0; x < dw; ++x) {
      const uint8_t* p = row + xs[static_cast<size_t>(x)];
      out[0] = p[0];
      out[1] = p[1];
      out[2] = p[2];
      out += 3;
    }
  }
}

void FitRgbToOverlay(const uint8_t* src, uint8_t* dst, int dstW, const int* colOffsets,
                     const int* rowOffsets, int fitW, int fitH, int offX, int offY) {
  if (src == nullptr || dst == nullptr) return;
  for (int y = 0; y < fitH; ++y) {
    const uint8_t* srcRow = src + rowOffsets[y];
    uint8_t* dstRow = dst + (static_cast<size_t>(offY + y) * dstW + offX) * 4;
    for (int x = 0; x < fitW; ++x) {
      const uint8_t* p = srcRow + colOffsets[x];
      dstRow[0] = p[0];
      dstRow[1] = p[1];
      dstRow[2] = p[2];
      dstRow[3] = 255;
      dstRow += 4;
    }
  }
}

void Yuv420ToRgb(const uint8_t* yBase, int yRowStride, int yPixelStride, const uint8_t* uBase,
                 int uRowStride, int uPixelStride, const uint8_t* vBase, int vRowStride,
                 int vPixelStride, uint8_t* out, int width, int height) {
  if (yBase == nullptr || uBase == nullptr || vBase == nullptr || out == nullptr) return;
  for (int j = 0; j < height; ++j) {
    const uint8_t* yRow = yBase + static_cast<size_t>(j) * yRowStride;
    const uint8_t* uRow = uBase + static_cast<size_t>(j >> 1) * uRowStride;
    const uint8_t* vRow = vBase + static_cast<size_t>(j >> 1) * vRowStride;
    uint8_t* dst = out + static_cast<size_t>(j) * width * 3;
    for (int i = 0; i < width; i += 2) {
      const int uVal = static_cast<int>(uRow[0]) - 128;
      const int vVal = static_cast<int>(vRow[0]) - 128;
      for (int k = 0; k < 2; ++k) {
        if (i + k >= width) break;
        const int c = static_cast<int>(yRow[k * yPixelStride]) - 16;
        const int r = (298 * c + 409 * vVal + 128) >> 8;
        const int g = (298 * c - 100 * uVal - 208 * vVal + 128) >> 8;
        const int b = (298 * c + 516 * uVal + 128) >> 8;
        dst[0] = static_cast<uint8_t>(r < 0 ? 0 : (r > 255 ? 255 : r));
        dst[1] = static_cast<uint8_t>(g < 0 ? 0 : (g > 255 ? 255 : g));
        dst[2] = static_cast<uint8_t>(b < 0 ? 0 : (b > 255 ? 255 : b));
        dst += 3;
      }
      yRow += 2 * yPixelStride;
      uRow += uPixelStride;
      vRow += vPixelStride;
    }
  }
}

}  // namespace mmfast
