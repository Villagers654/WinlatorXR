cmake_minimum_required(VERSION 3.22.1)

project(Winlator)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -Wno-unused-function -Wimplicit-function-declaration")

add_subdirectory(OpenXR-SDK)
add_subdirectory(patchelf)

# Only signed, single-stream XZ assets. Decode on first launch without
# another shared library or a Java-side LZMA dictionary.
set(xz_src xz-embedded/linux/lib/xz)
add_library(runtime_xz STATIC
        ${xz_src}/xz_crc32.c
        ${xz_src}/xz_crc64.c
        ${xz_src}/xz_dec_stream.c
        ${xz_src}/xz_dec_lzma2.c
        ${xz_src}/xz_dec_bcj.c
)
set_target_properties(runtime_xz PROPERTIES C_VISIBILITY_PRESET hidden POSITION_INDEPENDENT_CODE ON)
target_include_directories(runtime_xz PUBLIC xz-embedded/userspace xz-embedded/linux/include/linux)
target_compile_definitions(runtime_xz PUBLIC XZ_DEC_DYNALLOC XZ_USE_CRC64 XZ_DEC_ARM64 XZ_DEC_X86)

# Add Winlator shared library
add_library(winlator SHARED
        winlator/drawable.c
        winlator/gpu_image.c
        winlator/sysvshared_memory.c
        winlator/xconnector_epoll.c
        winlator/alsa_client.c
        winlator/vulkan.cpp
        winlator/xz_stream.c
)

target_link_libraries(winlator
        runtime_xz
        log
        android
        jnigraphics
        aaudio
        EGL
        GLESv2
)

# Add XR shared library
add_library(xr SHARED
        xr/engine.c
        xr/edgeglow.c
        xr/framebuffer.c
        xr/input.c
        xr/direct.c
        xr/main.cpp
        xr/math.c
        xr/oneeuro.c
        xr/renderer.c
)

target_link_libraries(xr
        log
        openxr_loader
        EGL
        GLESv3
        nativewindow
        jnigraphics
)


# The guest already has SDL 2. Resolve its functions at runtime instead of
# building and packaging a second copy with a different ABI.
add_library(evshim SHARED winlator/evshim.c)
target_include_directories(evshim PRIVATE sdl2/include)
target_link_libraries(evshim PRIVATE dl)

add_library(kgsl_turnip_shim SHARED winlator/kgsl_turnip_shim.c)
target_link_libraries(kgsl_turnip_shim PRIVATE log dl)
add_library(map_merge_shim SHARED winlator/map_merge_shim.c)
add_library(turnip_compat_shim SHARED winlator/turnip_compat_shim.c)

# The package manager installs executable files from lib/arm64-v8a.
add_executable(wine_loader winlator/wine_loader.c)
set_target_properties(wine_loader PROPERTIES OUTPUT_NAME libwine_loader.so ENABLE_EXPORTS TRUE)
target_link_libraries(wine_loader PRIVATE dl)

# The PC VR image ships API 30 builds of GIO, libffi and the FFmpeg
# dependencies. Only the Android 10 Wine processes load this library.
if(ANDROID_PLATFORM_LEVEL EQUAL 29 OR CMAKE_SYSTEM_VERSION EQUAL 29)
    # The NDK builds its unwinder for private linkage. Expose just the entry
    # point that newer Android releases export from libc.
    execute_process(COMMAND "${CMAKE_C_COMPILER}" --target=${CMAKE_C_COMPILER_TARGET}
                    -print-file-name=libunwind.a OUTPUT_VARIABLE ndk_unwind
                    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set(compat_unwind "${CMAKE_CURRENT_BINARY_DIR}/libcompat_unwind.a")
    add_custom_command(OUTPUT "${compat_unwind}"
        COMMAND "${CMAKE_OBJCOPY}" --set-symbol-visibility=_Unwind_Resume=default
                "${ndk_unwind}" "${compat_unwind}" DEPENDS "${ndk_unwind}" VERBATIM)
    add_library(android10 SHARED winlator/android10.c "${compat_unwind}")
    target_link_options(android10 PRIVATE -Wl,-u,_Unwind_Resume)
    target_link_libraries(android10 PRIVATE "${compat_unwind}")
    install(TARGETS android10 LIBRARY DESTINATION ${ANDROID_ABI} COMPONENT Runtime)
endif()

# Use one output directory, including for the tools consumed via
# ApplicationInfo.nativeLibraryDir. Never write to the source checkout.
install(TARGETS wine_loader winlator xr openxr_loader evshim kgsl_turnip_shim map_merge_shim
        turnip_compat_shim libpatchelf_bin.so
        LIBRARY DESTINATION ${ANDROID_ABI} COMPONENT Runtime
        RUNTIME DESTINATION ${ANDROID_ABI} COMPONENT Runtime)
