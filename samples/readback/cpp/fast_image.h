#pragma once
#include <cstdint>

namespace mmfast {

void ResizeCenterCrop(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh);
void FitRgbToOverlay(const uint8_t* src, uint8_t* dst, int dstW, const int* colOffsets,
                     const int* rowOffsets, int fitW, int fitH, int offX, int offY);
void Yuv420ToRgb(const uint8_t* yBase, int yRowStride, int yPixelStride, const uint8_t* uBase,
                 int uRowStride, int uPixelStride, const uint8_t* vBase, int vRowStride,
                 int vPixelStride, uint8_t* out, int width, int height);

}  // namespace mmfast
