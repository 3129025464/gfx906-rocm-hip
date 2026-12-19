# Zstandard declares ASM on Windows and checks CMAKE_ASM_COMPILER to disable assembly sources for MSVC.
# Retain its validated legacy compiler-detection behavior under CMake 4.1 and newer.
if(POLICY CMP0194)
  cmake_policy(SET CMP0194 OLD)
endif()