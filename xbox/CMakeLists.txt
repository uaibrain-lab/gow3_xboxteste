cmake_minimum_required(VERSION 3.20)
project(gow3_uwp LANGUAGES C CXX)
option(GOW3_BUILD_GRAPHICS "Build the existing renderer for UWP" OFF)
option(GOW3_LINK_RENDERER "Connect the existing renderer to the UWP loader" ON)
option(GOW3_EMBEDDED_HOST "Build an engine for an existing UWP host" OFF)
option(GOW3_EMBEDDED_DLL "Isolate the embedded engine's native symbols in a packaged DLL" OFF)
option(GOW3_LINK_ONLY_VALIDATION "Compile/link actual embedded DLL without deployment assets" OFF)
if(GOW3_LINK_ONLY_VALIDATION AND NOT GOW3_EMBEDDED_DLL)
  message(FATAL_ERROR "Link-only validation requires the embedded DLL")
endif()
if(GOW3_EMBEDDED_DLL AND NOT GOW3_EMBEDDED_HOST)
  message(FATAL_ERROR "GOW3_EMBEDDED_DLL requires GOW3_EMBEDDED_HOST")
endif()
if(GOW3_EMBEDDED_HOST AND (NOT GOW3_BUILD_GRAPHICS OR NOT GOW3_LINK_RENDERER))
  message(FATAL_ERROR "Embedded GoW III requires the real UWP renderer")
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_C_STANDARD_LIBRARIES "")
set(CMAKE_CXX_STANDARD_LIBRARIES "")
if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR "Use clang-cl: guest code uses the System V x64 ABI")
endif()
set(GOW3_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")
set(GOW3_DEPS_ROOT "${CMAKE_CURRENT_LIST_DIR}/.local/deps" CACHE PATH "Pinned third-party dependencies (scripts/build-deps.ps1)")
set(GOW3_PTHREAD "${GOW3_DEPS_ROOT}/winpthreads" CACHE PATH "UCRT winpthread headers and import library")
# platform/compat/unistd.h owns mode_t; winpthreads 14 would declare its own, narrower one.
add_compile_definitions(_MODE_T_)
# The app prepares the game files from the player's dump at run time; only their format is built in.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/prepared-format.txt" GOW3_PREPARED_FORMAT LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_LIST_DIR}/prepared-format.txt")
set(GOW3_UWP_SOURCES
  runtime runtime_content runtime_file runtime_kernel runtime_memory runtime_mutex
  runtime_rtc runtime_rwlock runtime_savedata runtime_sema runtime_services runtime_thread runtime_time
  compat_win cpu_check isa_emulate isa_rewrite probe)
list(TRANSFORM GOW3_UWP_SOURCES PREPEND "${GOW3_ROOT}/src/")
list(TRANSFORM GOW3_UWP_SOURCES APPEND ".c")
set(GOW3_LOADER_SOURCES platform/main.cpp platform/prepare_game.cpp platform/runtime_compat.c platform/milestone_services.c ${GOW3_UWP_SOURCES})
if(GOW3_EMBEDDED_HOST)
  if(GOW3_EMBEDDED_DLL)
    # Separate clang-cl build; no mixing the guest ABI or internal GPU/SDL
    # symbols with Eden's MSVC objects. Export only the host C contract.
    add_library(gow3_uwp SHARED ${GOW3_LOADER_SOURCES} platform/embedded.def)
    set_target_properties(gow3_uwp PROPERTIES OUTPUT_NAME uaibrain_gow3_embedded WINDOWS_EXPORT_ALL_SYMBOLS OFF)
    target_link_options(gow3_uwp PRIVATE /APPCONTAINER /HIGHENTROPYVA:NO /OPT:REF)
  else()
    add_library(gow3_uwp STATIC ${GOW3_LOADER_SOURCES})
  endif()
  add_library(gow3::embedded ALIAS gow3_uwp)
  target_compile_definitions(gow3_uwp PRIVATE GOW3_EMBEDDED_HOST)
  target_sources(gow3_uwp PRIVATE "${GOW3_ROOT}/src/runtime_stop.c" "${GOW3_ROOT}/src/runtime_terminal.c")
  # The host owns its executable, manifest, CoreWindow and linker settings.
  # It must meet the original guest address/stack contract before boot.
  set_property(TARGET gow3_uwp PROPERTY GOW3_EMBEDDED_HEADERS "${CMAKE_CURRENT_LIST_DIR}/platform/embedded_prepare.h")
else()
  add_executable(gow3_uwp WIN32 ${GOW3_LOADER_SOURCES})
endif()
target_include_directories(gow3_uwp PRIVATE "${GOW3_ROOT}" "${GOW3_ROOT}/src" platform platform/compat "${GOW3_PTHREAD}/include")
target_compile_definitions(gow3_uwp PRIVATE GOW3_UWP NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _TIMESPEC_DEFINED
  GOW3_PREPARED_FORMAT="${GOW3_PREPARED_FORMAT}")
target_compile_options(gow3_uwp PRIVATE /W3 $<$<COMPILE_LANGUAGE:C>:/clang:-Wno-deprecated-declarations> $<$<COMPILE_LANGUAGE:C>:/clang:-masm=att> $<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
set_source_files_properties("${GOW3_ROOT}/src/isa_emulate.c" PROPERTIES COMPILE_OPTIONS "/clang:-mgeneral-regs-only")
if(GOW3_EMBEDDED_HOST)
  target_link_directories(gow3_uwp BEFORE PUBLIC "$ENV{VCToolsInstallDir}/lib/x64/store")
else()
  target_link_options(gow3_uwp PRIVATE /APPCONTAINER /HIGHENTROPYVA:NO /STACK:16777216,16777216 /OPT:REF)
  target_link_directories(gow3_uwp BEFORE PRIVATE "$ENV{VCToolsInstallDir}/lib/x64/store")
endif()
target_link_libraries(gow3_uwp PRIVATE WindowsApp "${GOW3_PTHREAD}/lib/libwinpthread.dll.a")
# Engineering tests of the production embedded modules with synthetic guest
# code: no game, renderer, package or Xbox required. tests/run_embedded_win.sh
# runs the same sources under Wine.
if(GOW3_EMBEDDED_HOST)
  function(gow3_embedded_test name)
    cmake_parse_arguments(T "" "" "SOURCES;DEFINITIONS" ${ARGN})
    add_executable(${name} EXCLUDE_FROM_ALL ${T_SOURCES})
    target_include_directories(${name} PRIVATE "${GOW3_ROOT}" "${GOW3_ROOT}/src" "${GOW3_ROOT}/tests" platform platform/compat "${GOW3_PTHREAD}/include")
    target_compile_definitions(${name} PRIVATE GOW3_EMBEDDED_HOST NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _TIMESPEC_DEFINED ${T_DEFINITIONS})
    target_compile_options(${name} PRIVATE /clang:-masm=att /clang:-Wno-deprecated-non-prototype)
    # Guest stacks must lie below 1 TiB; the executable decides that.
    target_link_options(${name} PRIVATE /HIGHENTROPYVA:NO)
    target_link_libraries(${name} PRIVATE WindowsApp bcrypt "${GOW3_PTHREAD}/lib/libwinpthread.dll.a")
  endfunction()
  set(S "${GOW3_ROOT}/src")
  gow3_embedded_test(gow3-stop-evict-test DEFINITIONS GOW3_STOP_STANDALONE_TEST
    SOURCES "${GOW3_ROOT}/tests/test_stop_evict_win.c" "${S}/runtime_stop.c" "${S}/compat_win.c")
  gow3_embedded_test(gow3-session-cycle-test DEFINITIONS GOW3_UWP
    SOURCES "${GOW3_ROOT}/tests/test_session_cycle_win.c" "${S}/runtime.c" "${S}/runtime_thread.c" "${S}/runtime_mutex.c"
            "${S}/runtime_rwlock.c" "${S}/runtime_sema.c" "${S}/runtime_kernel.c" "${S}/runtime_stop.c" "${S}/runtime_terminal.c" "${S}/compat_win.c" platform/runtime_compat.c)
  gow3_embedded_test(gow3-terminal-test DEFINITIONS GOW3_UWP GOW3_TERMINAL_WAIT_MS=1500
    SOURCES "${GOW3_ROOT}/tests/test_terminal_win.c" "${S}/runtime.c" "${S}/runtime_thread.c" "${S}/runtime_mutex.c"
            "${S}/runtime_rwlock.c" "${S}/runtime_sema.c" "${S}/runtime_kernel.c" "${S}/runtime_stop.c" "${S}/runtime_terminal.c" "${S}/compat_win.c" platform/runtime_compat.c)
  gow3_embedded_test(gow3-save-transactions-test DEFINITIONS GOW3_UWP
    SOURCES "${GOW3_ROOT}/tests/test_save_transactions_win.c" "${S}/runtime_file.c" "${S}/runtime_stop.c" "${S}/compat_win.c" platform/runtime_compat.c)
  # Boots a synthetic game through the production loader and guest memory. Its
  # guest code is copied out of the executable, so it must be self-contained.
  gow3_embedded_test(gow3-loader-boot-test DEFINITIONS GOW3_UWP
    SOURCES "${GOW3_ROOT}/tests/test_loader_boot_win.c" "${S}/runtime.c" "${S}/runtime_thread.c" "${S}/runtime_mutex.c"
            "${S}/runtime_rwlock.c" "${S}/runtime_sema.c" "${S}/runtime_kernel.c" "${S}/runtime_stop.c" "${S}/runtime_terminal.c" "${S}/runtime_memory.c"
            "${S}/runtime_file.c" "${S}/runtime_savedata.c" "${S}/runtime_content.c" "${S}/runtime_services.c" "${S}/runtime_rtc.c"
            "${S}/runtime_time.c" "${S}/compat_win.c" "${S}/cpu_check.c" "${S}/isa_emulate.c" "${S}/isa_rewrite.c" "${S}/probe.c"
            platform/runtime_compat.c)
  target_compile_options(gow3-loader-boot-test PRIVATE /GS- /clang:-fno-jump-tables)
  target_link_libraries(gow3-loader-boot-test PRIVATE ws2_32)
  gow3_embedded_test(gow3-trophy-bridge-test DEFINITIONS GOW3_UWP
    SOURCES "${GOW3_ROOT}/tests/test_trophy_bridge.c" "${S}/compat_win.c" platform/runtime_compat.c)
  target_link_libraries(gow3-trophy-bridge-test PRIVATE ws2_32)
  add_executable(gow3-sema-embedded-test EXCLUDE_FROM_ALL
    "${GOW3_ROOT}/tests/test_sema_embedded_win.c" "${GOW3_ROOT}/src/runtime_sema.c")
  target_include_directories(gow3-sema-embedded-test PRIVATE "${GOW3_ROOT}/src" platform platform/compat "${GOW3_PTHREAD}/include")
  target_compile_definitions(gow3-sema-embedded-test PRIVATE GOW3_UWP GOW3_EMBEDDED_HOST GOW3_SEMA_TEST_CLOSE_EVENT NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _TIMESPEC_DEFINED)
  target_link_libraries(gow3-sema-embedded-test PRIVATE WindowsApp "${GOW3_PTHREAD}/lib/libwinpthread.dll.a")
endif()
if(GOW3_EMBEDDED_HOST)
  # Separate staging root: the host copies its contents into the one APPX.
  set(GOW3_LAYOUT "${CMAKE_CURRENT_BINARY_DIR}/embedded-layout")
  set_property(TARGET gow3_uwp PROPERTY GOW3_EMBEDDED_LAYOUT "${GOW3_LAYOUT}")
else()
  set(GOW3_LAYOUT "${CMAKE_BINARY_DIR}/layout")
endif()
if(GOW3_BUILD_GRAPHICS)
  add_compile_options(/clang:-Wno-unused-command-line-argument)
  set(GOW3_UWP ON)
  set(SPARTAN_LTO OFF CACHE BOOL "" FORCE)
  add_subdirectory("${GOW3_ROOT}/gpu" "${CMAKE_CURRENT_BINARY_DIR}/gpu")
  add_executable(uwp-dialog-input-test EXCLUDE_FROM_ALL ../tests/test_uwp_dialog_input.cpp graphics/window.cpp)
  target_include_directories(uwp-dialog-input-test PRIVATE "${GOW3_ROOT}/gpu/shim" "${GOW3_ROOT}/gpu/shadps4")
  target_compile_definitions(uwp-dialog-input-test PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
  target_link_libraries(uwp-dialog-input-test PRIVATE Vulkan::Headers PkgConfig::SDL3)
  target_sources(spartanportgpu PRIVATE graphics/overlay.cpp graphics/texture_probe.cpp)
  target_sources(gow3_uwp PRIVATE graphics/probe.cpp graphics/present_bridge.cpp graphics/descriptor_fallback.cpp)
  target_include_directories(gow3_uwp PRIVATE "${GOW3_ROOT}/gpu/shadps4")
  target_compile_definitions(gow3_uwp PRIVATE GOW3_BUILD_GRAPHICS VK_USE_PLATFORM_WIN32_KHR)
  target_link_libraries(gow3_uwp PRIVATE Vulkan::Headers d3d12 dxgi)
  if(GOW3_LINK_RENDERER)
    target_compile_definitions(gow3_uwp PRIVATE GOW3_LINK_RENDERER)
    target_sources(gow3_uwp PRIVATE platform/input.cpp platform/audio.cpp "${GOW3_ROOT}/src/runtime_pad.c"
      "${GOW3_ROOT}/src/runtime_audio.c" "${GOW3_ROOT}/src/runtime_ajm.c"
      "${GOW3_ROOT}/src/runtime_mp3.c" "${GOW3_ROOT}/src/runtime_videodec.c"
      platform/desktop_shims.cpp)
    file(GLOB SPARTAN_ATRAC9 "${GOW3_ROOT}/third_party/LibAtrac9/C/src/*.c")
    add_library(gow3_atrac9 STATIC ${SPARTAN_ATRAC9})
    set_source_files_properties("${GOW3_ROOT}/src/runtime_ajm.c" PROPERTIES COMPILE_DEFINITIONS COMPILING_DLL)
    target_link_libraries(gow3_uwp PRIVATE spartanportgpu gow3_atrac9 PkgConfig::SDL3 PkgConfig::FFMPEG xaudio2)
    target_compile_definitions(spartanportgpu PRIVATE VK_USE_PLATFORM_WIN32_KHR)
  endif()
  if(NOT GOW3_LINK_ONLY_VALIDATION)
  # Dozen comes from the Mesa fork's UWP build (a local checkout, or its release on GitHub), dxil.dll from DXC.
  set(GOW3_DOZEN_DLL "${GOW3_MESA_ROOT}/build/dozen-uwp/src/microsoft/vulkan/vulkan_dzn.dll" CACHE FILEPATH "Dozen built for UWP")
  set(GOW3_MESA_LICENSE "${GOW3_MESA_ROOT}/mesa/licenses/MIT" CACHE FILEPATH "Mesa's MIT license")
  set(GOW3_DXC_ROOT "${GOW3_MESA_ROOT}/tools/dxc" CACHE PATH "DirectX Shader Compiler release (bin/x64/dxil.dll and licenses)")
  # The license of every library in the package (CREDITS.md lists them).
  set(GOW3_LICENSE_COMMANDS)
  foreach(entry IN ITEMS
      "${GOW3_MESA_LICENSE}|Mesa-MIT.txt"
      "${GOW3_DXC_ROOT}/LICENCE-MIT.txt|DXC-LICENCE-MIT.txt" "${GOW3_DXC_ROOT}/LICENSE-LLVM.txt|DXC-LICENSE-LLVM.txt"
      "${GOW3_DXC_ROOT}/LICENSE-MS.txt|DXC-LICENSE-MS.txt"
      "${GOW3_ROOT}/gpu/shadps4/LICENSE|shadPS4-GPL-2.0.txt"
      "${GOW3_DEPS_ROOT}/licenses/ffmpeg.txt|FFmpeg-LGPL-2.1.txt" "${GOW3_DEPS_ROOT}/licenses/sdl.txt|SDL3-zlib.txt"
      "${GOW3_DEPS_ROOT}/licenses/fmt.txt|fmt-MIT.txt" "${GOW3_DEPS_ROOT}/licenses/zydis.txt|Zydis-MIT.txt"
      "${GOW3_DEPS_ROOT}/licenses/zycore.txt|Zycore-MIT.txt" "${GOW3_DEPS_ROOT}/licenses/xxhash.txt|xxHash-BSD-2.txt"
      "${GOW3_DEPS_ROOT}/licenses/vma.txt|VulkanMemoryAllocator-MIT.txt"
      "${GOW3_DEPS_ROOT}/licenses/vulkan-headers.txt|Vulkan-Headers.txt"
      "${GOW3_DEPS_ROOT}/licenses/robin-map.txt|robin-map-MIT.txt" "${GOW3_DEPS_ROOT}/boost/licenses/config.txt|Boost-BSL-1.0.txt"
      "${GOW3_ROOT}/third_party/LibAtrac9/LICENSE|LibAtrac9-MIT.txt" "${GOW3_ROOT}/gpu/third_party/imgui/LICENSE.txt|imgui-MIT.txt"
      "${GOW3_ROOT}/gpu/third_party/miniz/LICENSE|miniz-MIT.txt" "${GOW3_ROOT}/gpu/third_party/magic_enum/LICENSE|magic_enum-MIT.txt"
      "${GOW3_ROOT}/gpu/third_party/half/LICENSE.txt|half-MIT.txt" "${GOW3_ROOT}/gpu/third_party/sirit/LICENSE.txt|sirit-BSD-3.txt"
      "${GOW3_ROOT}/gpu/third_party/xbyak/COPYRIGHT|xbyak-BSD-3.txt"
      "${GOW3_ROOT}/gpu/third_party/fsr-vulkan/LICENSE.txt|fsr-vulkan-MIT.txt"
      "${GOW3_ROOT}/gpu/third_party/fonts/LICENSE-DejaVu.txt|DejaVu-fonts.txt")
    string(REPLACE "|" ";" pair "${entry}")
    list(GET pair 0 source)
    list(GET pair 1 name)
    list(APPEND GOW3_LICENSE_COMMANDS COMMAND ${CMAKE_COMMAND} -E copy_if_different "${source}" "${GOW3_LAYOUT}/ThirdParty/${name}")
  endforeach()
  add_custom_command(TARGET gow3_uwp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${GOW3_LAYOUT}/ThirdParty"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_DOZEN_DLL}" "${GOW3_LAYOUT}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_DXC_ROOT}/bin/x64/dxil.dll" "${GOW3_LAYOUT}"
    ${GOW3_LICENSE_COMMANDS})
  endif()
endif()
if(NOT GOW3_LINK_ONLY_VALIDATION)
if(GOW3_EMBEDDED_HOST)
  # Stage only runtime dependencies and corresponding attribution. Never stage
  # an engine executable, static archive, standalone manifest or game content.
  if(GOW3_EMBEDDED_DLL)
    add_custom_command(TARGET gow3_uwp POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${GOW3_LAYOUT}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:gow3_uwp>" "${GOW3_LAYOUT}/uaibrain_gow3_embedded.dll")
  endif()
  add_custom_command(TARGET gow3_uwp POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${GOW3_LAYOUT}/ThirdParty" "${GOW3_LAYOUT}/Patches"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_ROOT}/patches/CUSA01623.xml" "${GOW3_LAYOUT}/Patches"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_DEPS_ROOT}/libwinpthread/bin/libwinpthread-1.dll" "${GOW3_LAYOUT}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_PTHREAD}/share/licenses/winpthreads/COPYING" "${GOW3_LAYOUT}/ThirdParty/winpthread-COPYING.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_ROOT}/LICENSE" "${GOW3_LAYOUT}/ThirdParty/GoW3-LICENSE.txt"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_LIST_DIR}/CREDITS.md" "${GOW3_LAYOUT}/ThirdParty/GoW3-CREDITS.md")
else()
add_custom_command(TARGET gow3_uwp POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "${GOW3_LAYOUT}/Assets" "${GOW3_LAYOUT}/ThirdParty" "${GOW3_LAYOUT}/Patches"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_ROOT}/patches/CUSA01623.xml" "${GOW3_LAYOUT}/Patches"
  COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:gow3_uwp>" "${GOW3_LAYOUT}"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_DEPS_ROOT}/libwinpthread/bin/libwinpthread-1.dll" "${GOW3_LAYOUT}"
  COMMAND ${CMAKE_COMMAND} -E copy "${GOW3_PTHREAD}/share/licenses/winpthreads/COPYING" "${GOW3_LAYOUT}/ThirdParty/winpthread-COPYING.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${GOW3_ROOT}/LICENSE" "${GOW3_LAYOUT}/LICENSE.txt"
  COMMAND ${CMAKE_COMMAND} -E copy_if_different "${CMAKE_CURRENT_LIST_DIR}/CREDITS.md" "${GOW3_LAYOUT}"
  COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_LIST_DIR}/AppxManifest.xml" "${GOW3_LAYOUT}")

endif()

endif() # NOT GOW3_LINK_ONLY_VALIDATION
