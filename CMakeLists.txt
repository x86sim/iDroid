# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(idroid LANGUAGES CXX ASM)

# Android arm64 (the NDK toolchain: scripts/build.sh) and arm64 Linux run guest code natively.
# Any other host (x86-64 Linux) runs it under the dynarmic translator: kernel/jit.cpp, with
# IDROID_DYNARMIC naming a dynarmic source tree with the A64 frontend (arm64e pointer
# authentication with the keys off, as x86sim's fork has it).
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
  set(IDROID_JIT OFF)
else()
  set(IDROID_JIT ON)
  set(IDROID_DYNARMIC "${CMAKE_CURRENT_SOURCE_DIR}/work/src/dynarmic" CACHE PATH "dynarmic source tree")
  set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
  set(DYNARMIC_FRONTENDS A64 CACHE STRING "" FORCE)
  set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
  set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
  # Before the kernel's own compile options: dynarmic keeps its own.
  add_subdirectory(${IDROID_DYNARMIC} dynarmic EXCLUDE_FROM_ALL)
endif()

add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti
                    -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

if(IDROID_JIT)
  set(IDROID_BACKEND kernel/jit.cpp kernel/jit_fp16.cpp kernel/gdbstub.cpp kernel/prof.cpp)
  # Host backtraces in reports (jit.cpp walks the frame chain).
  add_compile_options(-fno-omit-frame-pointer)
else()
  # Guest callbacks execute host text with the guest's TLS and reserved x18.
  # Atomic operations must not call host runtime dispatch helpers either.
  set_source_files_properties(kernel/avc.cpp PROPERTIES COMPILE_OPTIONS "-ffixed-x18;-mno-outline-atomics")
  set(IDROID_BACKEND kernel/avc.cpp kernel/entry.S)
endif()

add_executable(ikernel
  kernel/main.cpp
  kernel/slow_clock.cpp
  ${IDROID_BACKEND}
  kernel/log.cpp
  kernel/darwin.cpp
  kernel/diskimage.cpp
  kernel/cred.cpp
  kernel/vm.cpp
  kernel/loader.cpp
  kernel/pacga.cpp
  kernel/commpage.cpp
  kernel/counter.cpp
  kernel/path.cpp
  kernel/device_id.cpp
  kernel/rlimit.cpp
  kernel/identity.cpp
  kernel/signals.cpp
  kernel/isa_compat.cpp
  kernel/trap.cpp
  kernel/bsd.cpp
  kernel/bsd_aio.cpp
  kernel/bsd_lock.cpp
  kernel/bsd_fd.cpp
  kernel/bsd_sysctl.cpp
  kernel/bsd_proc.cpp
  kernel/bsd_fs.cpp
  kernel/sysv_msg.cpp
  kernel/sysv_sem.cpp
  kernel/sysv_shm.cpp
  kernel/bsd_net.cpp
  kernel/bsd_if.cpp
  kernel/bsd_misc.cpp
  kernel/fileport.cpp
  kernel/fsevents.cpp
  kernel/codesign.cpp
  kernel/mach.cpp
  kernel/mig.cpp
  kernel/ipc.cpp
  kernel/kcdata.cpp
  kernel/iosurface.cpp
  kernel/scaler.cpp
  kernel/gpu.cpp
  kernel/shm.cpp
  kernel/sandbox.cpp
  kernel/sem.cpp
  kernel/jetsam.cpp
  kernel/proc.cpp
  kernel/start_order.cpp
  kernel/memobj.cpp
  kernel/iokit.cpp
  kernel/battery.cpp
  kernel/calendar.cpp
  kernel/cellular.cpp
  kernel/bluetooth.cpp
  kernel/bluetooth_audio.cpp
  kernel/sensors.cpp
  kernel/torch.cpp
  kernel/wifi.cpp
  kernel/hostlink.cpp
  kernel/threads.cpp
  kernel/kevent.cpp
)
target_include_directories(ikernel PRIVATE kernel)
target_link_options(ikernel PRIVATE -static)
if(CMAKE_READELF)
  add_custom_command(TARGET ikernel POST_BUILD
    COMMAND ${CMAKE_COMMAND} -DREADELF=${CMAKE_READELF} -DBINARY=$<TARGET_FILE:ikernel>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check-tls.cmake VERBATIM)
endif()
# The phone's clock (kernel/slow_clock.h): every clock read and timed wait of ikernel's
foreach(call clock_gettime gettimeofday time setitimer nanosleep usleep ppoll poll pthread_cond_timedwait pthread_cond_clockwait syscall)
  target_link_options(ikernel PRIVATE -Wl,--wrap=${call})
endforeach()
if(IDROID_JIT)
  target_link_libraries(ikernel PRIVATE dynarmic)
  # LDXP/STXP and CASP: 16-byte compare-and-swap (cmpxchg16b).
  set_source_files_properties(kernel/jit.cpp PROPERTIES COMPILE_OPTIONS "-mcx16")
  # The video decoders' callbacks run as guest code: an image of their own, which jit.cpp maps into the guest.
  # Any clang targets arm64, and lld links it. Freestanding, so no arm64 sysroot is needed.
  find_program(IDROID_GUEST_CXX NAMES clang++ REQUIRED)
  find_program(IDROID_OBJCOPY NAMES llvm-objcopy REQUIRED)
  set(AVC_SRC ${CMAKE_CURRENT_SOURCE_DIR}/kernel)
  add_custom_command(
    OUTPUT avc_image.bin
    COMMAND ${IDROID_GUEST_CXX} --target=aarch64-none-elf -std=c++20 -O2 -Wall -Wextra -Wno-unused-parameter
            -ffreestanding -nostdlib -fno-exceptions -fno-rtti -fno-stack-protector -fno-asynchronous-unwind-tables
            -ffixed-x18 -mno-outline-atomics -fuse-ld=lld -Wl,-e,0 -Wl,-T,${AVC_SRC}/avc_image.ld
            ${AVC_SRC}/avc_image.cpp -o avc_image.elf
    COMMAND ${IDROID_OBJCOPY} -O binary avc_image.elf avc_image.bin
    DEPENDS ${AVC_SRC}/avc_image.cpp ${AVC_SRC}/avc_image.ld ${AVC_SRC}/avc.cpp ${AVC_SRC}/avc_guest.h
    VERBATIM)
  set_source_files_properties(kernel/jit.cpp PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/avc_image.bin
                              INCLUDE_DIRECTORIES ${CMAKE_CURRENT_BINARY_DIR})
  # Host mappings of guest memory drop the translations of what they replace (jit.cpp).
  target_link_options(ikernel PRIVATE -Wl,--wrap=mmap -Wl,--wrap=munmap -Wl,--wrap=mprotect -Wl,--wrap=mremap)
endif()
