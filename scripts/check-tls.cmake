# SPDX-License-Identifier: GPL-3.0-or-later

# cmake -DREADELF=... -DBINARY=... -P check-tls.cmake: fails where BINARY's static TLS is over 32 KB. Every thread of
# every process gets that block, zeroed: a big `thread_local` array costs its size a few thousand times over on one
# device (kernel/scratch.h).
execute_process(COMMAND ${READELF} -lW ${BINARY} OUTPUT_VARIABLE headers COMMAND_ERROR_IS_FATAL ANY)
if(NOT headers MATCHES "TLS +0x[0-9a-f]+ +0x[0-9a-f]+ +0x[0-9a-f]+ +0x[0-9a-f]+ +(0x[0-9a-f]+)")
  message(FATAL_ERROR "${BINARY}: no TLS segment found")
endif()
math(EXPR size "${CMAKE_MATCH_1}")
if(size GREATER 32768)
  message(FATAL_ERROR "${BINARY}: ${size} bytes of static TLS, which every thread holds: use Scratch (kernel/scratch.h)")
endif()
