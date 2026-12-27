# Build the ARM64 guest libraries with a stock Android NDK (Windows/Linux/macOS host)
# instead of the HarmonyOS PC toolchain used by android11_arm64.toolchain.cmake.
# Usage: cmake -DANDROID_NDK_ROOT=<ndk> -DCMAKE_TOOLCHAIN_FILE=<this file> ...

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

if(NOT ANDROID_NDK_ROOT)
    set(ANDROID_NDK_ROOT "$ENV{ANDROID_NDK_ROOT}")
endif()
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES ANDROID_NDK_ROOT)
file(TO_CMAKE_PATH "${ANDROID_NDK_ROOT}" _NDK)
file(GLOB _HOST_DIRS "${_NDK}/toolchains/llvm/prebuilt/*")
list(LENGTH _HOST_DIRS _N)
if(NOT _N EQUAL 1)
    message(FATAL_ERROR "ANDROID_NDK_ROOT does not point to an Android NDK: '${ANDROID_NDK_ROOT}'")
endif()
set(_LLVM_BIN "${_HOST_DIRS}/bin")
if(CMAKE_HOST_WIN32)
    set(_EXE ".exe")
endif()

set(CMAKE_C_COMPILER "${_LLVM_BIN}/clang${_EXE}")
set(CMAKE_CXX_COMPILER "${_LLVM_BIN}/clang++${_EXE}")
set(CMAKE_AR "${_LLVM_BIN}/llvm-ar${_EXE}" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_LLVM_BIN}/llvm-ranlib${_EXE}" CACHE FILEPATH "")
set(CMAKE_STRIP "${_LLVM_BIN}/llvm-strip${_EXE}" CACHE FILEPATH "")

set(CMAKE_C_COMPILER_TARGET aarch64-linux-android30)
set(CMAKE_CXX_COMPILER_TARGET aarch64-linux-android30)
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libc++ -include \"${CMAKE_CURRENT_LIST_DIR}/rootfs_libcxx_compat.h\"")

# -nostdlib++: link the libc++_shared.so of the rootfs (named explicitly by CMakeLists.txt).
set(_LINK_FLAGS "-fuse-ld=lld -nostdlib++ -Wl,--build-id=sha1")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_LINK_FLAGS}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_LINK_FLAGS}")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_LINK_FLAGS}")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)

# Do not bake build-machine paths into the libraries (Android's linker warns about them).
set(CMAKE_SKIP_RPATH ON CACHE BOOL "" FORCE)
