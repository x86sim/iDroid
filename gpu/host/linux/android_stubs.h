// SPDX-License-Identifier: GPL-3.0-or-later
// x86sim: gpu-host on a Linux host. Its --display (an Android app's window, through an AImageReader) does not
// exist here: the frames come back over ikernel's panel link (the host answers a swap "unsupported" and ikernel
// copies the surface itself), so these are the declarations display_out.hpp compiles against, and
// android_stubs.cpp's definitions fail every call.
#pragma once
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct AHardwareBuffer AHardwareBuffer;
typedef struct ANativeWindow ANativeWindow;
typedef struct AImage AImage;
typedef struct AImageReader AImageReader;
typedef int32_t media_status_t;

enum { AMEDIA_OK = 0, AMEDIA_ERROR_UNSUPPORTED = -10000 };
enum { ADATASPACE_SRGB = 142671872 };
enum { AIMAGE_FORMAT_RGBA_8888 = 1 };
enum {
  AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN = 3ULL,
  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE = 1ULL << 8,
  AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER = 1ULL << 9,
  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY = 1ULL << 11,
};

typedef struct AHardwareBuffer_Desc {
  uint32_t width, height, layers, format;
  uint64_t usage;
  uint32_t stride, rfu0;
  uint64_t rfu1;
} AHardwareBuffer_Desc;

typedef struct AImageReader_ImageListener {
  void* context;
  void (*onImageAvailable)(void* context, AImageReader* reader);
} AImageReader_ImageListener;

typedef struct AImageReader_BufferRemovedListener {
  void* context;
  void (*onBufferRemoved)(void* context, AImageReader* reader, AHardwareBuffer* buffer);
} AImageReader_BufferRemovedListener;

void AHardwareBuffer_acquire(AHardwareBuffer* buffer);
void AHardwareBuffer_release(AHardwareBuffer* buffer);
void AHardwareBuffer_describe(const AHardwareBuffer* buffer, AHardwareBuffer_Desc* desc);
int AHardwareBuffer_getId(const AHardwareBuffer* buffer, uint64_t* id);
int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer* buffer, int fd);
int32_t ANativeWindow_setBuffersDataSpace(ANativeWindow* window, int32_t space);
media_status_t AImageReader_newWithUsage(int32_t width, int32_t height, int32_t format, uint64_t usage,
                                         int32_t max_images, AImageReader** reader);
void AImageReader_delete(AImageReader* reader);
media_status_t AImageReader_getWindow(AImageReader* reader, ANativeWindow** window);
media_status_t AImageReader_setImageListener(AImageReader* reader, AImageReader_ImageListener* listener);
media_status_t AImageReader_setBufferRemovedListener(AImageReader* reader, AImageReader_BufferRemovedListener* listener);
media_status_t AImageReader_acquireNextImageAsync(AImageReader* reader, AImage** image, int* fence);
void AImage_deleteAsync(AImage* image, int fence);
media_status_t AImage_getTimestamp(const AImage* image, int64_t* ns);
media_status_t AImage_getHardwareBuffer(const AImage* image, AHardwareBuffer** buffer);

#ifdef __cplusplus
}
#endif
