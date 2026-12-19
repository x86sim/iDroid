// SPDX-License-Identifier: GPL-3.0-or-later
// x86sim: what gpu-host's Android display calls, failing (android_stubs.h). gpu-host runs without --display here.
#include "android_stubs.h"

extern "C" {
void AHardwareBuffer_acquire(AHardwareBuffer*) {}
void AHardwareBuffer_release(AHardwareBuffer*) {}
void AHardwareBuffer_describe(const AHardwareBuffer*, AHardwareBuffer_Desc* d) { *d = {}; }
int AHardwareBuffer_getId(const AHardwareBuffer*, uint64_t*) { return -1; }
int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer*, int) { return -1; }
int32_t ANativeWindow_setBuffersDataSpace(ANativeWindow*, int32_t) { return -1; }
media_status_t AImageReader_newWithUsage(int32_t, int32_t, int32_t, uint64_t, int32_t, AImageReader** r) {
  *r = nullptr;
  return AMEDIA_ERROR_UNSUPPORTED;
}
void AImageReader_delete(AImageReader*) {}
media_status_t AImageReader_getWindow(AImageReader*, ANativeWindow** w) {
  *w = nullptr;
  return AMEDIA_ERROR_UNSUPPORTED;
}
media_status_t AImageReader_setImageListener(AImageReader*, AImageReader_ImageListener*) { return AMEDIA_ERROR_UNSUPPORTED; }
media_status_t AImageReader_setBufferRemovedListener(AImageReader*, AImageReader_BufferRemovedListener*) {
  return AMEDIA_ERROR_UNSUPPORTED;
}
media_status_t AImageReader_acquireNextImageAsync(AImageReader*, AImage** i, int* f) {
  *i = nullptr;
  *f = -1;
  return AMEDIA_ERROR_UNSUPPORTED;
}
void AImage_deleteAsync(AImage*, int) {}
media_status_t AImage_getTimestamp(const AImage*, int64_t* ns) {
  *ns = 0;
  return AMEDIA_ERROR_UNSUPPORTED;
}
media_status_t AImage_getHardwareBuffer(const AImage*, AHardwareBuffer** b) {
  *b = nullptr;
  return AMEDIA_ERROR_UNSUPPORTED;
}
}
