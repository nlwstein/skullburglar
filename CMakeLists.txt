# bots - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(bots LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Before the SDK: built from source (REXSDK_DIR), its SDL compiles Objective-C, which otherwise gets C++ flags.
if(APPLE)
    enable_language(C OBJC OBJCXX)
endif()

# The SDK compiles Tracy zones and its perf counters into every non-Release build; the counters add an atomic
# increment to every guest indirect call (~3% of the guest main thread on the Deck). Off unless asked for.
option(BOTS_PROFILING "Build the SDK from source with Tracy and its perf counters" OFF)
if(NOT BOTS_PROFILING)
    set(REXGLUE_ENABLE_TRACY OFF CACHE BOOL "" FORCE)
    set(REXGLUE_ENABLE_PERF_COUNTERS OFF CACHE BOOL "" FORCE)
endif()

# Release builds compile through ccache (tools/ci/build.sh). Precompiled headers then must not record header mtimes,
# or ccache can't reuse them; it also needs the sloppiness build.sh sets.
option(BOTS_CCACHE "Compile through ccache" OFF)
if(BOTS_CCACHE)
    find_program(CCACHE_PROGRAM ccache REQUIRED)
    foreach(lang C CXX OBJC OBJCXX)
        set(CMAKE_${lang}_COMPILER_LAUNCHER ${CCACHE_PROGRAM})
    endforeach()
    add_compile_options($<$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>:-Xclang=-fno-pch-timestamp>)
endif()

# Linux x86_64: keep C++ exceptions working with the SDK's large code model (cmake/linux_ltext.ld). Before the SDK, so
# its libraries are linked the same way.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    add_link_options(-Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/cmake/linux_ltext.ld)
endif()

include(generated/rexglue.cmake)

# SDK built from source (REXSDK_DIR): its macOS helper stages MoltenVK's ICD file from paths that only the installed
# package's config defines. Without them the post-build copy reads "/cmake/MoltenVK_icd.json" and fails.
if(APPLE AND REXSDK_DIR)
    set(REXGLUE_ROOT ${REXSDK_DIR})
    set(REXGLUE_MOLTENVK_ICD ${REXSDK_DIR}/cmake/MoltenVK_icd.json)
endif()

# Sources
set(BOTS_SOURCES
    src/main.cpp
    src/coop.cpp
    src/game_hooks.cpp
    src/aim_assist.cpp
    src/mnk_input.cpp
    src/motion_blur.cpp
    src/screen_shake.cpp
    src/movie_volume.cpp
    src/hybrid.cpp
    src/instr.cpp
    src/diagnostics.cpp
    src/disc_error.cpp
    src/vk_layers.cpp
    src/input_summary.cpp
    src/test_range.cpp
    src/idle_backoff.cpp
    src/scene_feed.cpp
    src/slow_frame.cpp
    src/level_stream.cpp
    src/gc.cpp
    src/deferred_queue.cpp
    src/widescreen.cpp
    src/gfx/d3d_hooks.cpp
    src/gfx/capture.cpp
    src/gfx/shadow.cpp
    src/setup/iso_extract.cpp
    src/setup/settings.cpp
    src/setup/settings_catalog.cpp
    src/setup/launcher_menu.cpp
    src/setup/launcher_shot.cpp
    src/setup/loading_screen.cpp
    src/setup/launcher_fonts.cpp
    src/setup/analytics_text.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/launcher_font_data.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/analytics_text.cpp
    src/setup/config_migrate.cpp
    src/setup/config_recover.cpp
    src/setup/update_check.cpp
    src/setup/local_addrs.cpp
    src/setup/ed25519.cpp
    src/setup/update_logic.cpp
    src/setup/update_install.cpp
    src/setup/portable_offer.cpp
)
# The launcher's fonts (assets/fonts: Inter and Oswald, SIL Open Font License; src/setup/launcher_style.h) compiled in
# as byte arrays. Written through configure_file so unchanged fonts don't rebuild.
set(_fonts_src "#include <cstddef>\n")
foreach(_font Inter-Regular:InterRegular Inter-SemiBold:InterSemiBold Oswald-SemiBold:OswaldSemiBold)
    string(REPLACE ":" ";" _font "${_font}")
    list(GET _font 0 _name)
    list(GET _font 1 _symbol)
    set(_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts/${_name}.ttf)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_file})
    file(READ ${_file} _hex HEX)
    string(LENGTH "${_hex}" _len)
    math(EXPR _len "${_len} / 2")
    string(REGEX REPLACE "(..)" "0x\\1," _hex "${_hex}")
    string(APPEND _fonts_src "extern const unsigned char k${_symbol}Ttf[] = {${_hex}};\n"
        "extern const size_t k${_symbol}TtfSize = ${_len};\n")
endforeach()
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/launcher_font_data.cpp.in "${_fonts_src}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/launcher_font_data.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/launcher_font_data.cpp
    COPYONLY)

# ANALYTICS.md (what the update check and the download site record) compiled into the launcher as a string, so the
# update screen shows the same text as the repository and the website, with no file to read at run time. Rebuilt when
# the file changes (src/setup/analytics_text.h).
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ANALYTICS.md)
file(READ ANALYTICS.md _analytics_hex HEX)
string(REGEX REPLACE "(..)" "0x\\1," _analytics_hex "${_analytics_hex}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/analytics_text.cpp.in
    "// Generated from ANALYTICS.md by CMakeLists.txt.\nextern const unsigned char kAnalyticsBytes[] = {${_analytics_hex}0};\n")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/analytics_text.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/analytics_text.cpp COPYONLY)

# Release builds carry their version and where to check for a newer one (src/setup/update_check.h); the release CI
# sets both. Only that file sees them, so a new version recompiles one file.
set(BOTS_VERSION "dev" CACHE STRING "Version shown in the launcher")
set(BOTS_UPDATE_URL "" CACHE STRING "Address of the releases JSON the launcher checks (empty: no check; https only)")
# The public key (64 hex digits) that the releases file's signature must verify against before "Update now" is offered.
# Default: packaging/update-pubkey.txt, empty until the project's update signing key exists (then "Update now" stays
# off and only "Download it" shows). Tests pass their own throwaway key.
set(_bots_pubkey_default "")
file(STRINGS packaging/update-pubkey.txt _bots_pubkey_lines REGEX "^[0-9a-fA-F]+$")
if(_bots_pubkey_lines)
    list(GET _bots_pubkey_lines 0 _bots_pubkey_default)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS packaging/update-pubkey.txt)
set(BOTS_UPDATE_PUBKEY "${_bots_pubkey_default}" CACHE STRING "Ed25519 public key (hex) that signs the releases file")
option(BOTS_ALLOW_HTTP_UPDATE_URL "Accept a plain http BOTS_UPDATE_URL (a local test server); never in a release" OFF)
# The commit goes in the log header. The release CI passes it; otherwise it is read from git when CMake configures.
set(BOTS_COMMIT "" CACHE STRING "Git commit shown in the log header (empty: ask git at configure time)")
if(NOT BOTS_COMMIT)
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short=10 HEAD WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            OUTPUT_VARIABLE _bots_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _bots_commit_rc)
        if(_bots_commit_rc EQUAL 0 AND _bots_commit)
            set(BOTS_COMMIT "${_bots_commit}")
        endif()
    endif()
endif()
if(NOT BOTS_COMMIT)
    set(BOTS_COMMIT "unknown")
endif()
set(_bots_update_defs "BOTS_VERSION=\"${BOTS_VERSION}\";BOTS_COMMIT=\"${BOTS_COMMIT}\";BOTS_UPDATE_URL=\"${BOTS_UPDATE_URL}\";BOTS_UPDATE_PUBKEY=\"${BOTS_UPDATE_PUBKEY}\"")
if(BOTS_ALLOW_HTTP_UPDATE_URL)
    list(APPEND _bots_update_defs "BOTS_ALLOW_HTTP_UPDATE_URL=1")
endif()
set_source_files_properties(src/setup/update_check.cpp PROPERTIES
    COMPILE_DEFINITIONS "${_bots_update_defs}"
    SKIP_PRECOMPILE_HEADERS ON)
# First-run setup window's native file picker (B-061).
if(WIN32)
    list(APPEND BOTS_SOURCES src/setup/file_picker_win.cpp src/setup/firewall_win.cpp)
elseif(CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS)$")
    # Experimental iOS and tvOS builds (tools/ios/build.sh): no launcher; on iOS an on-screen controller.
    enable_language(OBJCXX)
    list(APPEND BOTS_SOURCES src/setup/file_picker_ios.cpp src/ios/ios_app.mm src/ios/game_import.mm)
elseif(APPLE)
    enable_language(OBJCXX)
    list(APPEND BOTS_SOURCES src/setup/file_picker_mac.mm)
elseif(ANDROID)
    # Experimental Android build (tools/android/build.sh): no launcher, like iOS; the app's Java screens call into
    # src/android.
    list(APPEND BOTS_SOURCES src/setup/file_picker_android.cpp src/android/android_app.cpp)
else()
    list(APPEND BOTS_SOURCES src/setup/file_picker_linux.cpp)
endif()

if(WIN32)
    list(APPEND BOTS_SOURCES src/crash_win.cpp src/win_accessibility.cpp src/cpu_sampler_win.cpp src/display_awake_win.cpp)
    add_executable(bots WIN32 ${BOTS_SOURCES})
elseif(ANDROID)
    # SDL's Java activity (tools/android) loads the game as libmain.so and calls its SDL_main.
    add_library(bots SHARED ${BOTS_SOURCES})
    set_target_properties(bots PROPERTIES OUTPUT_NAME main)
else()
    add_executable(bots ${BOTS_SOURCES})
endif()

rexglue_setup_target(bots GPU_PLUGINS xenos)
# Experiments with the recompiled code's flags (-O3, LTO, PGO, memory-access modes) without rebuilding the SDK:
#   -DBOTS_RECOMP_EXTRA_OPTIONS="-DREX_MEM_PLAIN;-O3"  -DBOTS_EXTRA_LINK_OPTIONS="-flto=thin"
set(BOTS_RECOMP_EXTRA_OPTIONS "" CACHE STRING "Extra compile options for the recompiled guest code (; separated)")
set(BOTS_EXTRA_LINK_OPTIONS "" CACHE STRING "Extra link options for the game executable (; separated)")
if(TARGET bots_recomp AND BOTS_RECOMP_EXTRA_OPTIONS)
    target_compile_options(bots_recomp PRIVATE ${BOTS_RECOMP_EXTRA_OPTIONS})
endif()
if(BOTS_EXTRA_LINK_OPTIONS)
    target_link_options(bots PRIVATE ${BOTS_EXTRA_LINK_OPTIONS})
endif()
if(CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS)$")
    target_link_libraries(bots PRIVATE "-framework UIKit" "-framework GameController" "-framework Network" "-framework CoreImage"
        "-framework UniformTypeIdentifiers")
    target_include_directories(bots PRIVATE src)
    set_source_files_properties(src/ios/ios_app.mm src/ios/game_import.mm PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS -fobjc-arc)
    # The app bundle (tools/ios/build.sh) keeps the dylibs next to the executable, as on macOS.
    set_target_properties(bots PROPERTIES INSTALL_RPATH "@executable_path" BUILD_WITH_INSTALL_RPATH ON)
elseif(APPLE)
    target_link_libraries(bots PRIVATE "-framework AppKit" "-framework DiskArbitration")
    # The precompiled header is C++ only.
    set_source_files_properties(src/setup/file_picker_mac.mm PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
elseif(ANDROID)
    target_link_libraries(bots PRIVATE android log)
elseif(WIN32)
    target_link_libraries(bots PRIVATE ole32 oleaut32 shell32 winhttp ws2_32 advapi32)
    # winsock2.h has to come before windows.h, which the precompiled header pulls in.
    set_source_files_properties(src/setup/firewall_win.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
endif()

# SDK built from source (REXSDK_DIR, the Windows cross build): rex_app.cpp includes imgui.h, which
# rexui only exposes through its own link interface. Headers only - the objects stay in the SDK.
if(TARGET imgui)
    target_include_directories(bots PRIVATE $<TARGET_PROPERTY:imgui,INTERFACE_INCLUDE_DIRECTORIES>)
endif()

# Native renderer (src/gfx/vk): bots-replay, and in-process shadow mode (BOTS_GFX_SHADOW) in the game where enabled.
# Needs the SDK source tree: the Xenos register and shader-translation code it reuses lives in the rexgpu-xenos
# plugin, a shared library that exports nothing, so it is compiled in again here. On Windows the SDK builds Vulkan
# only when asked (-DREXGLUE_USE_VULKAN=ON; D3D12 is its default there).
if(REXSDK_DIR AND (NOT WIN32 OR REXGLUE_USE_VULKAN))
    set(REX_GRAPHICS_SRC ${REXSDK_DIR}/src/graphics)

    # Keyboard/mouse and PlayStation prompt glyphs (assets/prompts: Kenney Input Prompts, CC0) compiled in as byte
    # arrays. Written through configure_file so an unchanged sheet doesn't rebuild.
    set(_glyphs_src "#include <cstddef>\n")
    foreach(_sheet keyboard-mouse:PromptGlyphs playstation:PlayStationGlyphs)
        string(REPLACE ":" ";" _sheet "${_sheet}")
        list(GET _sheet 0 _name)
        list(GET _sheet 1 _symbol)
        foreach(_kind Png Xml)
            string(TOLOWER ${_kind} _ext)
            set(_file ${CMAKE_CURRENT_SOURCE_DIR}/assets/prompts/${_name}.${_ext})
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_file})
            file(READ ${_file} _hex HEX)
            string(LENGTH "${_hex}" _len)
            math(EXPR _len "${_len} / 2")
            string(REGEX REPLACE "(..)" "0x\\1," _hex "${_hex}")
            string(APPEND _glyphs_src "extern const unsigned char k${_symbol}${_kind}[] = {${_hex}};\n"
                "extern const size_t k${_symbol}${_kind}Size = ${_len};\n")
        endforeach()
    endforeach()
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/prompt_glyphs.cpp.in "${_glyphs_src}")
    configure_file(${CMAKE_CURRENT_BINARY_DIR}/prompt_glyphs.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/prompt_glyphs.cpp
        COPYONLY)
    set_source_files_properties(src/gfx/prompt_atlas.cpp PROPERTIES INCLUDE_DIRECTORIES ${REXSDK_DIR}/thirdparty/stb)

    set(BOTS_NATIVE_GFX_SOURCES
        src/gfx/prompt_atlas.cpp
        ${CMAKE_CURRENT_BINARY_DIR}/prompt_glyphs.cpp
        src/gfx/pm4.cpp
        src/gfx/vk/draw.cpp
        src/gfx/vk/dr_shim.cpp
        src/gfx/vk/manifest.cpp
        src/gfx/vk/occlusion.cpp
        src/gfx/vk/present.cpp
        src/gfx/vk/renderer.cpp
        src/gfx/vk/shaders.cpp
        src/gfx/vk/texture.cpp
        src/gfx/vk/transfer.cpp
        src/gfx/vk/hybrid_fill.cpp
        ${REX_GRAPHICS_SRC}/register_file.cpp
        ${REX_GRAPHICS_SRC}/registers.cpp
        # Xenos microcode -> SPIR-V
        ${REX_GRAPHICS_SRC}/flags.cpp
        ${REX_GRAPHICS_SRC}/format/ucode.cpp
        ${REX_GRAPHICS_SRC}/sampler_info.cpp
        ${REX_GRAPHICS_SRC}/pipeline/texture/conversion.cpp
        ${REX_GRAPHICS_SRC}/pipeline/texture/extent.cpp
        ${REX_GRAPHICS_SRC}/pipeline/texture/info.cpp
        ${REX_GRAPHICS_SRC}/pipeline/texture/info_formats.cpp
        ${REX_GRAPHICS_SRC}/pipeline/texture/util.cpp
        ${REX_GRAPHICS_SRC}/util/draw.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/shader.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/translator.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/translator_disasm.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_builder.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_translator.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_translator_alu.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_translator_fetch.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_translator_memexport.cpp
        ${REX_GRAPHICS_SRC}/pipeline/shader/spirv_translator_rb.cpp
        ${REX_GRAPHICS_SRC}/vulkan/shader.cpp
    )
    # These two define GPU cvars, which belong to whichever GPU plugin is loaded: in our binaries they keep their
    # storage and defaults but are not registered (src/gfx/sdk_cvars.h).
    set_source_files_properties(${REX_GRAPHICS_SRC}/flags.cpp ${REX_GRAPHICS_SRC}/util/draw.cpp
        PROPERTIES COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/gfx/sdk_cvars.h")
    set(BOTS_NATIVE_GFX_LIBS Vulkan::Headers GPUOpen::VulkanMemoryAllocator
        xxHash::xxhash glslang::SPIRV glslang MachineIndependent GenericCodeGen OSDependent OGLCompiler)

    if(NOT WIN32)  # the capture reader maps files with POSIX mmap
        add_executable(bots-replay src/gfx/replay/capture_file.cpp src/gfx/replay/main.cpp ${BOTS_NATIVE_GFX_SOURCES})
        target_link_libraries(bots-replay PRIVATE rexruntime ${BOTS_NATIVE_GFX_LIBS})
        target_include_directories(bots-replay PRIVATE ${REXSDK_DIR}/thirdparty/renderdoc)  # rex/ui/vulkan headers
    endif()

    # In the game: Linux first (the shadow-mode test host); macOS and Windows once it is proven there.
    option(BOTS_NATIVE_GFX "Build the native renderer into the game (shadow mode)" ${LINUX})
    if(BOTS_NATIVE_GFX)
        # Live guest memory (shadow live mode, then the cutover): the SDK's page tracking.
        set(BOTS_NATIVE_GFX_GAME_SOURCES ${BOTS_NATIVE_GFX_SOURCES}
            src/gfx/vk/memory_sync.cpp
            ${REX_GRAPHICS_SRC}/shared_memory.cpp)
        target_sources(bots PRIVATE ${BOTS_NATIVE_GFX_GAME_SOURCES})
        target_link_libraries(bots PRIVATE ${BOTS_NATIVE_GFX_LIBS})
        target_include_directories(bots PRIVATE ${REXSDK_DIR}/thirdparty/renderdoc)
        target_compile_definitions(bots PRIVATE BOTS_NATIVE_GFX=1)
        if(APPLE)
            # The GPU plugins compile glslang in too; dyld would bind their weak glslang template instances to the
            # game's (the first image exporting them), mixing two pool allocators: a crash on the first shader.
            target_link_options(bots PRIVATE LINKER:-unexported_symbol,*glslang*)
        endif()
        # The SDK sources are not written against the game's precompiled header.
        set_source_files_properties(${BOTS_NATIVE_GFX_GAME_SOURCES} TARGET_DIRECTORY bots
            PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

        # Native mode (B-075): the renderer as a GPU plugin on the SDK's command processor, staged next to the game
        # under the name the plugin loader expects (librexgpu-native[d|rd].so/.dylib, rexgpu-native[d|rd].dll).
        # REX_GPU_PLUGIN=native selects it.
        add_library(rexgpu-native SHARED
            src/gfx/native.cpp
            src/gfx/host_stats.cpp
            src/gfx/vk/memory_sync.cpp
            src/upk.cpp
            ${BOTS_NATIVE_GFX_SOURCES}
            ${REX_GRAPHICS_SRC}/shared_memory.cpp
            ${REX_GRAPHICS_SRC}/graphics_system.cpp
            ${REX_GRAPHICS_SRC}/command_processor.cpp)
        set_target_properties(rexgpu-native PROPERTIES
            CXX_VISIBILITY_PRESET hidden
            VISIBILITY_INLINES_HIDDEN ON
            DEBUG_POSTFIX d
            RELWITHDEBINFO_POSTFIX rd
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})  # a Windows DLL is a runtime output
        target_include_directories(rexgpu-native PRIVATE src ${REXSDK_DIR}/thirdparty/renderdoc)
        target_link_libraries(rexgpu-native PRIVATE rex::runtime ${BOTS_NATIVE_GFX_LIBS})
        if(WIN32)
            target_link_libraries(rexgpu-native PRIVATE powrprof)  # host_stats.cpp: CPU clocks, power plan
        endif()
        if(APPLE)
            # Export only the plugin entry points. Otherwise dyld coalesces the plugin's weak glslang template
            # instances with the game's copies (it links glslang too), and the plugin's parser runs the game's
            # code against its own pool allocator: a crash in TIntermediate::addSwizzle on the first shader.
            target_link_options(rexgpu-native PRIVATE
                LINKER:-exported_symbol,_rex_gpu_abi_version LINKER:-exported_symbol,_rex_gpu_create)
        endif()
        add_dependencies(bots rexgpu-native)

        # The n1 renderer (n1/, a Rust workspace; src/gfx/vk/hybrid_fill.cpp), linked into the plugin as a static
        # library behind the C ABI in n1/n1ffi/include/n1ffi.h. On by default on every platform. The library is built
        # here with cargo (release profile, `--locked`), or BOTS_N1FFI_LIBRARY names a prebuilt one (libn1ffi.a /
        # n1ffi.lib), which skips cargo. The cross builds need the Rust target installed for the pinned toolchain
        # (`rustup target add <target>`; tools/ios/build.sh and tools/android/build.sh do it). tvOS is a tier-3 Rust
        # target with no prebuilt standard library: cargo builds it from the toolchain's own sources (the rust-src
        # component) with -Zbuild-std, which a stable toolchain allows with RUSTC_BOOTSTRAP=1, so every platform stays
        # on the one pinned version. BOTS_N1=OFF builds without n1.
        option(BOTS_N1 "Build the n1 renderer (Rust, n1/) into the native renderer" ON)
        set(BOTS_N1FFI_LIBRARY "" CACHE FILEPATH "Prebuilt n1 static library; skips the cargo build")
        set(BOTS_N1FFI_INCLUDE_DIR "" CACHE PATH "Directory holding n1ffi.h (default: n1/n1ffi/include)")
        if(BOTS_N1)
            if(NOT BOTS_N1FFI_INCLUDE_DIR)
                set(BOTS_N1FFI_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/n1/n1ffi/include)
            endif()
            if(NOT BOTS_N1FFI_LIBRARY)
                # The Rust target for what this build produces. Left out when it is the host's own.
                set(_n1_target "")
                set(_n1_build_std OFF)
                if(ANDROID)
                    if(ANDROID_ABI STREQUAL "x86_64")
                        set(_n1_target x86_64-linux-android)
                    else()
                        set(_n1_target aarch64-linux-android)
                    endif()
                    set(_n1_libname libn1ffi.a)
                elseif(CMAKE_SYSTEM_NAME MATCHES "^(iOS|tvOS)$")
                    # Device or Simulator, from the SDK the build compiles against.
                    set(_n1_sim "")
                    if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
                        set(_n1_sim -sim)
                    endif()
                    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
                        set(_n1_target aarch64-apple-ios${_n1_sim})
                    else()
                        set(_n1_target aarch64-apple-tvos${_n1_sim})
                        set(_n1_build_std ON)
                    endif()
                    set(_n1_libname libn1ffi.a)
                elseif(WIN32)
                    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(ARM64|arm64|aarch64)$")
                        set(_n1_target aarch64-pc-windows-msvc)
                    else()
                        set(_n1_target x86_64-pc-windows-msvc)  # also the Linux -> Windows cross build
                    endif()
                    set(_n1_libname n1ffi.lib)
                else()
                    set(_n1_libname libn1ffi.a)
                    if(APPLE)
                        set(_n1_arch "${CMAKE_OSX_ARCHITECTURES}")
                        if(NOT _n1_arch)
                            set(_n1_arch "${CMAKE_HOST_SYSTEM_PROCESSOR}")
                        endif()
                        if(_n1_arch MATCHES "arm64")
                            set(_n1_target aarch64-apple-darwin)
                        else()
                            set(_n1_target x86_64-apple-darwin)
                        endif()
                    endif()
                endif()
                find_program(BOTS_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{HOME}/.cargo/bin" "$ENV{USERPROFILE}/.cargo/bin"
                    DOC "cargo, to build n1 (https://rustup.rs); n1/rust-toolchain.toml pins the toolchain")
                if(NOT BOTS_CARGO)
                    message(FATAL_ERROR "cargo not found: install Rust (https://rustup.rs), or configure with "
                        "-DBOTS_N1=OFF (no n1 renderer) or -DBOTS_N1FFI_LIBRARY=<prebuilt n1ffi library>")
                endif()
                set(_n1_dir ${CMAKE_CURRENT_BINARY_DIR}/n1-cargo)
                set(_n1_args build --release --locked --manifest-path ${CMAKE_CURRENT_SOURCE_DIR}/n1/Cargo.toml
                    --target-dir ${_n1_dir} -p n1ffi --lib)
                if(_n1_target)
                    list(APPEND _n1_args --target ${_n1_target})
                    set(BOTS_N1FFI_LIBRARY ${_n1_dir}/${_n1_target}/release/${_n1_libname})
                else()
                    set(BOTS_N1FFI_LIBRARY ${_n1_dir}/release/${_n1_libname})
                endif()
                set(_n1_env "")
                if(APPLE AND CMAKE_OSX_DEPLOYMENT_TARGET)  # the object files carry the same minimum OS as the game
                    if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
                        set(_n1_env IPHONEOS_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
                    elseif(CMAKE_SYSTEM_NAME STREQUAL "tvOS")
                        set(_n1_env TVOS_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
                    else()
                        set(_n1_env MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET})
                    endif()
                endif()
                if(_n1_build_std)
                    list(APPEND _n1_env RUSTC_BOOTSTRAP=1)
                    list(INSERT _n1_args 1 -Zbuild-std=std,panic_abort)
                endif()
                # Always run: cargo is incremental and leaves the library alone when nothing changed, so the link
                # only repeats when n1 does. It runs in n1/: rustup picks the toolchain from the working directory's
                # rust-toolchain.toml, not the manifest's.
                add_custom_target(n1ffi
                    COMMAND ${CMAKE_COMMAND} -E env ${_n1_env} ${BOTS_CARGO} ${_n1_args}
                    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/n1
                    BYPRODUCTS ${BOTS_N1FFI_LIBRARY}
                    COMMENT "Building n1 (cargo, release)"
                    USES_TERMINAL VERBATIM)
                add_dependencies(rexgpu-native n1ffi)
            endif()
            target_compile_definitions(rexgpu-native PRIVATE BOTS_N1FFI=1)
            target_compile_definitions(bots PRIVATE BOTS_HAS_N1=1)  # src/renderer_choice.h: the launcher offers n1
            target_include_directories(rexgpu-native PRIVATE ${BOTS_N1FFI_INCLUDE_DIR})
            target_link_libraries(rexgpu-native PRIVATE ${BOTS_N1FFI_LIBRARY})
            if(ANDROID)
                target_link_libraries(rexgpu-native PRIVATE log dl m)  # rustc --print native-static-libs
            elseif(APPLE)
                target_link_libraries(rexgpu-native PRIVATE "-framework CoreFoundation" "-framework Security" iconv)
            elseif(WIN32)
                # What rustc reports for the staticlib (--print native-static-libs). Its /defaultlib:msvcrt is the
                # dynamic CRT, the same as this build's default (/MD), so the two agree.
                target_link_libraries(rexgpu-native PRIVATE kernel32 ntdll userenv ws2_32 dbghelp)
            elseif(UNIX)
                target_link_libraries(rexgpu-native PRIVATE dl pthread m)
            endif()
            set_property(TARGET rexgpu-native APPEND PROPERTY LINK_DEPENDS ${BOTS_N1FFI_LIBRARY})
        endif()
    endif()
endif()

# bots_register.cpp is one function with ~143k SetFunction() calls (runs once at startup).
# Clang goes superlinear on it: >25 min at -O2 -g, and >16 min at -O0 too, where arm64 uses
# GlobalISel and its Localizer pass is quadratic here. -O0 with SelectionDAG avoids both.
set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/generated/default/bots_register.cpp
    PROPERTIES COMPILE_OPTIONS "-O0;-g0;-fno-global-isel" SKIP_PRECOMPILE_HEADERS ON)  # PCH is built -O2; clang rejects the mismatch
