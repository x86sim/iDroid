// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstring>
#include <string_view>

#include "avc_guest.h"

namespace idroid::avc {
// Reject the old unqualified acknowledgement (1) on a mixed-version reattach.
constexpr bool admitted(uint8_t reply, unsigned codec) {
  return (codec & kVideo) && (reply & ~(kVideo | kAerial | kSurfaces)) == 0x80 &&
         (reply & codec) == codec;
}
inline unsigned requested = 0;
inline std::atomic<unsigned> registered{0};
inline std::atomic<bool> ios_hevc_hooked{false};
inline constexpr char kService[] = "/usr/libexec/videocodecd";
inline constexpr char kMacWebKitGpuSuffix[] =
    "/WebKit.framework/Versions/A/XPCServices/com.apple.WebKit.GPU.xpc/Contents/MacOS/com.apple.WebKit.GPU";
inline constexpr char kMacAerial[] =
    "/System/Library/ExtensionKit/Extensions/WallpaperAerialsExtension.appex/Contents/MacOS/WallpaperAerialsExtension";

inline unsigned device_codec(const char* path) {
  if (!strcmp(path, kDevice)) return kAvc;
  if (!strcmp(path, kHevcDevice)) return kHevc;
  if (!strcmp(path, kVp9Device)) return kVp9;
  if (!strcmp(path, kAv1Device)) return kAv1;
  return 0;
}

inline unsigned mac_codecs(const char* exe) {
  if (!exe) return 0;
  std::string_view path(exe);
  if (path == kMacAerial) return kHevc;
  // VideoToolbox selects a factory in the client before it creates a
  // remote decoder. Keep the hook out of unrelated system processes.
  if (path.ends_with(kMacWebKitGpuSuffix) ||
      path == "/System/Applications/QuickTime Player.app/Contents/MacOS/QuickTime Player" ||
      path == "/System/Applications/Photos.app/Contents/MacOS/Photos" ||
      path == "/System/Library/Frameworks/QuickLookUI.framework/Versions/A/XPCServices/"
              "QuickLookUIService.xpc/Contents/MacOS/QuickLookUIService")
    return kVideo;
  return 0;
}

inline bool is_service(const char* exe) {
  return exe && (!strcmp(exe, kService) || mac_codecs(exe));
}

// iPhone14,7 24B156 and MacBookAir10,1 26B131, then 24C101 and 26C91. VTRegisterVideoDecoderWithInfo,
// VTDecompressionSessionCreateWithOptions, VTIsHardwareDecodeSupported and dlsym are guest exports.
// Never assume the same entry points or decoder ABI on another release or device.
inline constexpr Target kTargets[] = {
    {false, 0x8f9fb4f80a791a26ull, 0x18e93db08, 0x18046058c, 0x245fc5234, 0x246181c98, 0, 0},
    {true, 0x26908b8edcb12448ull, 0x196e24f9c, 0x180461bcc, 0, 0, 0x196c23444, 0},
    {false, 0x6ae7e7f6b6c11032ull, 0x18ebc0b08, 0x18046058c, 0x24b034234, 0x24b1f0c98, 0, 0},
    {true, 0xb017ccdea7d5b787ull, 0x19716a110, 0x180461bcc, 0, 0, 0x196f68444, 0x196f87570},
};

inline Entries entries{};
// Puts the callbacks where guest code can run them, for the `active` target.
#ifdef __aarch64__
inline bool install() {
  entries = {create, register_ios_hevc, mac_create_session, mac_hardware_query, &active};
  return true;
}
#else
bool install();  // jit.cpp: the image of guest code
#endif
}  // namespace idroid::avc
