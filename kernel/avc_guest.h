// SPDX-License-Identifier: GPL-3.0-or-later

// What the guest's callbacks (avc.cpp) and the kernel both know. Freestanding: under the translator
// avc.cpp is also built as an image of guest code (avc_image.cpp), without a C or C++ library.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace idroid::avc {
// Bit 5 was the unfenced surface protocol. Reject it on mixed-version boots.
inline constexpr unsigned kAvc = 1, kHevc = 2, kAerial = 4, kVp9 = 8, kAv1 = 16, kSurfaces = 64;
inline constexpr unsigned kVideo = kAvc | kHevc | kVp9 | kAv1;
inline constexpr char kDevice[] = "/dev/idroid-avc";
inline constexpr char kHevcDevice[] = "/dev/idroid-hevc";
inline constexpr char kVp9Device[] = "/dev/idroid-vp9";
inline constexpr char kAv1Device[] = "/dev/idroid-av1";

// Private request on the decoder device. Translate a locked, contiguous
// pool buffer to a range of the GPU's surface RAM. No host pointer or
// file descriptor is returned to the guest.
struct VideoSurface {
  uint64_t y, uv;
  uint32_t id, luma;
};
inline constexpr uint32_t kVideoSurface = 0x80185601;  // _IOW('V', 1, VideoSurface)

struct Target {
  bool mac;
  uint64_t cache_fingerprint;  // FNV-1a of the release cache UUID
  uintptr_t registration;      // VTRegisterVideoDecoderWithInfo
  uintptr_t resolve;           // dlsym
  uintptr_t factory;           // iOS built-in avc1 factory (0 on macOS: bundle fallback)
  uintptr_t hevc_factory;      // iOS built-in hvc1 factory (0 on macOS: bundle fallback)
  uintptr_t create_session;    // macOS VTDecompressionSessionCreateWithOptions (0 on iOS)
  uintptr_t hardware_query;    // macOS VTIsHardwareDecodeSupported (0: not hooked)
  unsigned mac_codecs = 0;
  bool aerial = false;
  unsigned panel_width = 0, panel_height = 0;
};

// Active target selected by signals.cpp once the release cache UUID and code ranges match.
inline Target active{};
inline int mac_reg_state = 0;  // 0 = uninit, 1 = registering, 2 = done

// Called in guest context, with the VideoToolbox decoder factory ABI.
int create(unsigned codec, void* allocator, void** decoder);
int create_hevc(unsigned codec, void* allocator, void** decoder);
// Called in guest context once when iOS videocodecd registers its built-in hvc1 factory:
// keeps the built-in decoder registered for HEIC/alpha/still-image fallback and adds
// create_hevc alongside it at a higher VTRating for hardware video playback.
int register_ios_hevc(unsigned codec, void* info, void* original_factory);
// Called in guest context once each on the first VTDecompressionSessionCreateWithOptions and
// VTIsHardwareDecodeSupported in macOS: whichever comes first registers the decoders. WebKit's
// GPU process asks for VP9 and AV1 hardware before its first session, and keeps the answer.
int mac_create_session(void* a0, void* a1, void* a2, void* a3, void* a4, void* a5, void* a6);
uint8_t mac_hardware_query(unsigned codec);

// Where guest code finds the callbacks, and the target they read.
struct Entries {
  decltype(&avc::create) create;
  decltype(&avc::register_ios_hevc) register_ios_hevc;
  decltype(&avc::mac_create_session) mac_create_session;
  decltype(&avc::mac_hardware_query) mac_hardware_query;
  Target* active;
};
}  // namespace idroid::avc
