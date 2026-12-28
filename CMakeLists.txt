cmake_minimum_required(VERSION 3.20)
# The project version here is the single source of truth: read from the root
# VERSION file and passed to include/blackwall/version.hpp as BLACKWALL_VERSION_*
# and to Lilith as LILITH_VERSION_*. Bump VERSION in one place only.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" BLACKWALL_VERSION_RAW)
string(STRIP "${BLACKWALL_VERSION_RAW}" BLACKWALL_VERSION_VALUE)
project(Blackwall VERSION ${BLACKWALL_VERSION_VALUE} LANGUAGES C CXX)

# Issue #1105: stamp a small build identity at configure time into the generated
# header include/blackwall/build_identity.hpp. The commit is unknown when git is
# absent or the source tree is not a checkout, the dirty flag is true when git
# reports a modified or untracked worktree, and the UTC build date honors
# SOURCE_DATE_EPOCH when it is set. Only the commit, dirty flag, build type,
# compiler id and version and date are recorded: no user path or machine name.
set(BLACKWALL_BUILD_COMMIT "unknown")
set(BLACKWALL_BUILD_DIRTY "false")
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _bw_commit
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE _bw_commit_rc)
    if(_bw_commit_rc EQUAL 0 AND "${_bw_commit}" MATCHES "^[0-9a-fA-F]+$")
        string(TOLOWER "${_bw_commit}" BLACKWALL_BUILD_COMMIT)
    endif()
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" status --porcelain
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _bw_status
        ERROR_QUIET
        RESULT_VARIABLE _bw_status_rc)
    if(_bw_status_rc EQUAL 0 AND NOT "${_bw_status}" STREQUAL "")
        set(BLACKWALL_BUILD_DIRTY "true")
    endif()
endif()
if(NOT CMAKE_BUILD_TYPE STREQUAL "")
    set(BLACKWALL_BUILD_TYPE "${CMAKE_BUILD_TYPE}")
else()
    set(BLACKWALL_BUILD_TYPE "unknown")
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "")
    set(BLACKWALL_BUILD_COMPILER "unknown")
elseif(CMAKE_CXX_COMPILER_VERSION STREQUAL "")
    set(BLACKWALL_BUILD_COMPILER "${CMAKE_CXX_COMPILER_ID}")
else()
    set(BLACKWALL_BUILD_COMPILER "${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
endif()
string(TIMESTAMP BLACKWALL_BUILD_DATE "%Y-%m-%dT%H:%M:%SZ" UTC)
foreach(_bw_var
        BLACKWALL_BUILD_COMMIT
        BLACKWALL_BUILD_TYPE
        BLACKWALL_BUILD_COMPILER
        BLACKWALL_BUILD_DATE)
    string(REPLACE "\\" "\\\\" ${_bw_var} "${${_bw_var}}")
    string(REPLACE "\"" "\\\"" ${_bw_var} "${${_bw_var}}")
endforeach()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/blackwall")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/blackwall/build_identity.hpp.in"
    "${CMAKE_BINARY_DIR}/generated/blackwall/build_identity.hpp"
    @ONLY)
# Every target, including the portable host targets that do not link
# blackwall_core, can include the generated build identity header.
include_directories("${CMAKE_BINARY_DIR}/generated")

# MASM (ml64) for the register-faithful QueryApiImpl entry shim: the title's
# start-up calls QueryApiImpl and then reuses rdx/r8 without reloading them,
# which no portable C++ implementation can guarantee. Windows only; the Linux
# CI job configures without it.
if(WIN32)
    enable_language(ASM_MASM)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Every target in this tree uses C++ exceptions: the standard library streams
# and containers rely on them, and the loader and GPU paths catch them
# explicitly. MSVC enables no exception model by default, so without /EHsc it
# emits no unwind tables and warns C4530, which the CI /WX configure turns into
# a hard error inside <chrono>. Set the model once for the whole tree rather
# than per target so a new target cannot silently miss it.
if(MSVC)
    add_compile_options(/EHsc)
endif()

# ---------------------------------------------------------------------------
# Warnings
#
# The N1 scaffolding targets (the `blackwall` runner and the version test)
# compile warning-clean at the levels below, and CI sets
# BLACKWALL_WARNINGS_AS_ERRORS so they stay that way. The option is off by
# default so a local tree with a newer compiler still builds.
#
# `blackwall_core` (the loader, GPU and shim sources) is not brought up to
# /W4 yet: pass it to blackwall_enable_warnings() only once the warnings it
# reports today (unused locals, structure padding) are gone, so this does not
# turn into a /WX build that fails on code nobody touched in the change.
# ---------------------------------------------------------------------------
option(BLACKWALL_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

function(blackwall_enable_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive-)
        if(BLACKWALL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
        if(BLACKWALL_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# The same policy for a single source of a target that is not warning-clean as a
# whole. `blackwall_core` deliberately stays without these flags (see above), so
# a source that is clean opts in on its own instead of pulling the rest of the
# library with it. Works for a source listed by more than one target.
function(blackwall_enable_warnings_for_source source)
    if(MSVC)
        set(warning_options /W4 /permissive-)
        if(BLACKWALL_WARNINGS_AS_ERRORS)
            list(APPEND warning_options /WX)
        endif()
    else()
        set(warning_options -Wall -Wextra)
        if(BLACKWALL_WARNINGS_AS_ERRORS)
            list(APPEND warning_options -Werror)
        endif()
    endif()
    set_source_files_properties(${source} PROPERTIES COMPILE_OPTIONS "${warning_options}")
endfunction()

enable_testing()

# The XMA2 decoder's AVX2 stage is compiled with AVX2 enabled on MSVC; the
# runtime dispatch in xma2_decoder.cpp only calls it when the host supports it,
# and the scalar path stays the bit-exact fallback. Other compilers use the
# per-function target attribute in xma2_avx2.cpp.
if(MSVC)
    set_source_files_properties(src/shims/xma2_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    # Issue #1002: the BCPack AVX2/BMI2 kernels. The runtime CPUID dispatch in
    # src/io/bcpack.cpp only calls them when the host supports the features.
    set_source_files_properties(src/io/bcpack_avx2.cpp PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
else()
    # GCC/Clang need the feature flags for the intrinsics; this source holds
    # only kernels called after the CPUID check.
    set_source_files_properties(src/io/bcpack_avx2.cpp PROPERTIES COMPILE_OPTIONS "-mavx2;-mbmi2")
endif()

# Core emulator static library
add_library(blackwall_core STATIC
    src/core/status.cpp
    src/core/atomic_write.cpp
    src/core/memory_hotspots.cpp
    src/core/thread_placement.cpp
    src/core/thread_priority.cpp
    src/loader/game_config.cpp
    src/loader/pe_loader.cpp
    src/loader/pe_mapper.cpp
    src/loader/pe_tls.cpp
    src/loader/tls_slot0.cpp
    src/loader/load_config.cpp
    src/loader/api_set.cpp
    src/loader/thread_lifecycle.cpp
    src/loader/import_router.cpp
    src/loader/guest_modules.cpp
    src/loader/title_thread_attach.cpp
    src/loader/stub_thunk.cpp
    src/loader/package_vfs.cpp
    src/loader/xvd_container.cpp
    src/loader/console_insn.cpp
    src/kernel/xmemory.cpp
    src/kernel/virtual_query_cache.cpp
    src/kernel/guest_virtual_query.cpp
    src/kernel/xmem_mapping.cpp
    src/kernel/xmem_sections.cpp
    src/kernel/xmem_dirty_watch.cpp
    src/kernel/xmem_release_queue.cpp
    src/kernel/xmem_section_promotion.cpp
    src/kernel/xmem_existing_heaps.cpp
    src/kernel/xruntime.cpp
    src/gpu/amd_gpu_classifier.cpp
    src/gpu/adapter_selection.cpp
    src/gpu/adapter_vendor.cpp
    src/gpu/d3d12_backend.cpp
    src/gpu/d3d12_core_probe.cpp
    src/gpu/d3d12_strings.cpp
    src/gpu/dred_forensics.cpp
    src/gpu/pix3_events.cpp
    src/gpu/pass_profiler.cpp
    src/gpu/d3d12x_translate.cpp
    src/gpu/d3d12x_pso_store.cpp
    src/gpu/barrier_scope.cpp
    src/gpu/gpu_state_shadow.cpp
    src/gpu/state_shadow_wiring.cpp
    src/gpu/root_binding.cpp
    src/gpu/coherence.cpp
    src/gpu/async_submit.cpp
    src/gpu/deferred_cmdlist.cpp
    src/gpu/dirty_diff.cpp
    src/gpu/bcpack_gpu.cpp
    src/gpu/vulkan_backend.cpp
    src/gpu/vulkan_quirks.cpp
    src/gpu/vulkan_descriptor_heap.cpp
    src/gpu/udmabuf.cpp
    src/gpu/vulkan_translate.cpp
    src/gpu/vulkan_bridge.cpp
    src/gpu/vulkan_present.cpp
    src/gpu/frame_capture.cpp
    src/gpu/frame_replay.cpp
    src/gpu/live_frame_capture.cpp
    src/gpu/rt_bvh.cpp
    src/gpu/rdna2_isa.cpp
    src/gpu/rdna2_native.cpp
    src/gpu/rdna2_ir.cpp
    src/gpu/rdna2_cfg.cpp
    src/gpu/rdna2_spirv.cpp
    src/gpu/rdna2_bdd.cpp
    src/gpu/rdna2_wave.cpp
    src/gpu/rdna2_waterfall.cpp
    src/gpu/dxil_bitcode.cpp
    src/gpu/rdna2_dxil_opt.cpp
    src/gpu/dxbc_linkage.cpp
    src/gpu/dxil_metadata.cpp
    src/gpu/rdna2_lifter.cpp
    src/gpu/dxil_validator.cpp
    src/gpu/dxil_batch.cpp
    src/gpu/structural_validators.cpp
    src/gpu/dxil_lifted_dump.cpp
    src/gpu/conformance_shapes.cpp
    src/gpu/shader_fallback_learn.cpp
    src/gpu/shader_ir.cpp
    src/gpu/shader_heap.cpp
    src/gpu/descriptor_mirror.cpp
    src/gpu/pipeline_pool.cpp
    src/gpu/pipeline_stall.cpp
    src/gpu/pipeline_warmup.cpp
    src/gpu/warm_manifest.cpp
    src/gpu/commit_headroom.cpp
    src/gpu/mip_dedup.cpp
    src/gpu/mip_residency_guard.cpp
    src/gpu/residency_policy.cpp
    src/gpu/placed_shadow_slab_allocator.cpp
    src/gpu/texture_stream_pressure.cpp
    src/gpu/texture_pressure_wiring.cpp
    src/gpu/drawn_pso_hotset.cpp
    src/gpu/pso_seh_guard.cpp
    src/gpu/pso_guard_policy.cpp
    src/gpu/streamed_buffer_range_pool.cpp
    src/gpu/device_class.cpp
    src/gpu/lift_cache.cpp
    src/gpu/pso_signature_coverage.cpp
    src/gpu/fp_state_guard.cpp
    src/gpu/present_pacing.cpp
    src/gpu/present_recovery.cpp
    src/gpu/frame_gen_hooks.cpp
    src/gpu/submission_split.cpp
    src/gpu/execute_hazards.cpp
    src/gpu/fence_wait.cpp
    src/gpu/xg_layout.cpp
    src/io/bcpack.cpp
    src/io/bcpack_avx2.cpp
    src/io/bcpack_rans.cpp
    src/io/dstorage_codec.cpp
    src/io/dstorage_scheduler.cpp
    src/io/streaming_pagefault.cpp
    src/runtime/emulator.cpp
    src/runtime/boot_report.cpp
    src/runtime/boot_plan.cpp
    src/runtime/xmem_alloc_hooks.cpp
    src/runtime/virtual_drive.cpp
    src/runtime/hle_api.cpp
    src/runtime/audio_guardrails.cpp
    src/runtime/av_sync_harness.cpp
    src/runtime/av_sync_live.cpp
    src/runtime/input_evidence.cpp
    src/runtime/timer_resolution.cpp
    src/runtime/ecoqos.cpp
    src/runtime/unbuffered_file.cpp
    src/runtime/console_alloc.cpp
    src/runtime/low4g_cushion.cpp
    src/runtime/console_reservation.cpp
    src/runtime/readiness_gate.cpp
    src/runtime/tdr_diagnostics.cpp
    src/runtime/crash_symbolizer.cpp
    src/runtime/crash_report.cpp
    src/runtime/thread_dump.cpp
    src/runtime/throw_info.cpp
    src/runtime/bringup_watchdog.cpp
    src/runtime/thread_sampler.cpp
    src/runtime/guest_breakpoints.cpp
    src/runtime/guest_reg_probe.cpp
    src/runtime/driver_cache_trim.cpp
    src/runtime/spare_heap_trim.cpp
    src/runtime/device_lost_trap.cpp
    src/runtime/boot_trace.cpp
    src/runtime/boot_status.cpp
    src/runtime/x64_prologue_relocator.cpp
    src/runtime/av_trace.cpp
    src/runtime/title_profile.cpp
    src/runtime/safe_mode.cpp
    src/runtime/unclean_end_marker.cpp
    src/runtime/save_roots.cpp
    src/runtime/save_journal.cpp
    src/seh_call.cpp
    src/gpu/diagnostic_hud.cpp
    src/gpu/diagnostic_hud_feed.cpp
    src/runtime/preflight_doctor.cpp
    src/runtime/settings_catalog.cpp
    src/runtime/memory_telemetry.cpp
    src/runtime/diag_mcp.cpp
    src/runtime/diag_process_state.cpp
    src/runtime/diagnose_report.cpp
    src/runtime/crash_classification.cpp
    src/runtime/diagnose_command.cpp
    src/runtime/bounded_boot.cpp
    src/runtime/matrix_report.cpp
    src/runtime/matrix_command.cpp
    src/runtime/impact_counter.cpp
    src/runtime/frame_log.cpp
    src/runtime/frame_log_session.cpp
    src/runtime/frame_stall_watchdog.cpp
    src/runtime/child_run_state.cpp
    src/bench/frame_time.cpp
    src/bench/memory_cost.cpp
    src/bench/adapter_compare.cpp
    src/bench/title_json.cpp
    src/bench/title_text.cpp
    src/bench/process_memory.cpp
    src/bench/cache.cpp
    src/bench/workload.cpp
    src/bench/gpu_workload.cpp
    src/bench/targets.cpp
    src/bench/playability.cpp
    src/runtime/run_evidence.cpp
)

target_include_directories(blackwall_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# Version and licence identity, from project(... VERSION ...) above into
# include/blackwall/version.hpp. PUBLIC so every binary and test that links
# blackwall_core sees the same values.
target_compile_definitions(blackwall_core PUBLIC
    BLACKWALL_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    BLACKWALL_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    BLACKWALL_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    BLACKWALL_VERSION_STRING="${PROJECT_VERSION}"
    BLACKWALL_LICENSE="GPL-3.0-or-later"
)

if(WIN32)
    target_compile_definitions(blackwall_core PUBLIC
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        BLACKWALL_PLATFORM_WINDOWS=1
    )
    if(MSVC)
        target_link_libraries(blackwall_core PUBLIC
            d3d12
            dxgi
            d3dcompiler
            version
            ole32
            uuid
            winmm
            psapi
            advapi32
        )
    else()
        target_link_libraries(blackwall_core PUBLIC
            d3d12
            dxgi
            d3dcompiler_47
            version
            ole32
            uuid
            advapi32
        )
        # Also the thread runtime (libwinpthread): a shim that needs a DLL from
        # the toolchain only loads while the toolchain is on PATH.
        add_link_options(-static -static-libgcc -static-libstdc++)
    endif()
endif()

# ---------------------------------------------------------------------------
# Scarlett HLE System DLL Shims
# ---------------------------------------------------------------------------
add_library(d3d12_xs SHARED src/shims/d3d12_xs_shim.cpp src/shims/d3d12_xs_exports.cpp)
set_target_properties(d3d12_xs PROPERTIES PREFIX "" OUTPUT_NAME "d3d12_xs")
target_link_libraries(d3d12_xs PRIVATE blackwall_core)
target_compile_definitions(d3d12_xs PRIVATE BLACKWALL_BUILDING_D3D12_XS=1)
if(MSVC)
    # Issue #936: one guarded wrapper per proxy vtable slot (several hundred
    # template instantiations in the one shim translation unit) passes the
    # default object section limit, so the shim compiles with /bigobj.
    target_compile_options(d3d12_xs PRIVATE /bigobj)
endif()

add_library(xg_xs SHARED src/shims/xg_xs_shim.cpp)
set_target_properties(xg_xs PROPERTIES PREFIX "" OUTPUT_NAME "xg_xs")
target_link_libraries(xg_xs PRIVATE blackwall_core)
target_compile_definitions(xg_xs PRIVATE BLACKWALL_BUILDING_XG_XS=1)

add_library(AcpHal SHARED src/shims/acphal_shim.cpp src/shims/xma2_decoder.cpp src/shims/xma2_avx2.cpp)
set_target_properties(AcpHal PROPERTIES PREFIX "" OUTPUT_NAME "AcpHal")
target_link_libraries(AcpHal PRIVATE blackwall_core)
target_compile_definitions(AcpHal PRIVATE BLACKWALL_BUILDING_ACPHAL=1)

add_library(xapu SHARED
    src/shims/xapu_shim.cpp
    src/shims/opus_packet.cpp
    src/shims/opus_range.cpp
    src/shims/opus_celt_tables.cpp
    src/shims/opus_celt.cpp
    src/shims/xma2_decoder.cpp
    src/shims/xma2_avx2.cpp)
set_target_properties(xapu PROPERTIES PREFIX "" OUTPUT_NAME "xapu")
target_link_libraries(xapu PRIVATE blackwall_core)
target_compile_definitions(xapu PRIVATE BLACKWALL_BUILDING_XAPU=1)

add_library(chad SHARED src/shims/chad_shim.cpp src/shims/chad_convolver.cpp)
set_target_properties(chad PROPERTIES PREFIX "" OUTPUT_NAME "chad")
target_link_libraries(chad PRIVATE blackwall_core)
target_compile_definitions(chad PRIVATE BLACKWALL_BUILDING_CHAD=1)

add_library(xgameruntime SHARED
    src/shims/xgameruntime_shim.cpp
    src/shims/xgr_api_tables.cpp
    src/shims/xgr_task_queue.cpp
    src/shims/xwinrt_activation.cpp)
if(WIN32)
    target_sources(xgameruntime PRIVATE src/shims/xgr_qapi_entry.asm)
endif()
set_target_properties(xgameruntime PROPERTIES PREFIX "" OUTPUT_NAME "xgameruntime")
target_link_libraries(xgameruntime PRIVATE blackwall_core)
target_compile_definitions(xgameruntime PRIVATE BLACKWALL_BUILDING_XGAMERUNTIME=1)
# The exported QueryApiImpl is the MASM entry shim; the C++ body is
# QueryApiImplBody, which no header declares.
if(WIN32)
    target_link_options(xgameruntime PRIVATE /EXPORT:QueryApiImpl)
endif()

add_library(XboxBvhBuilder SHARED src/shims/xbox_bvh_builder_shim.cpp src/shims/xbox_bvh_builder.def)
set_target_properties(XboxBvhBuilder PROPERTIES PREFIX "" OUTPUT_NAME "XboxBvhBuilder")
target_link_libraries(XboxBvhBuilder PRIVATE blackwall_core)
target_compile_definitions(XboxBvhBuilder PRIVATE BLACKWALL_BUILDING_XBOX_BVH=1)

add_library(xmem SHARED src/shims/xmem_shim.cpp src/shims/xmem.def)
set_target_properties(xmem PROPERTIES PREFIX "" OUTPUT_NAME "xmem")
target_link_libraries(xmem PRIVATE blackwall_core xgameruntime)

add_library(dstorage SHARED src/shims/dstorage_shim.cpp)
set_target_properties(dstorage PROPERTIES PREFIX "" OUTPUT_NAME "dstorage")
target_link_libraries(dstorage PRIVATE blackwall_core)
target_compile_definitions(dstorage PRIVATE BLACKWALL_BUILDING_DSTORAGE=1)

add_library(dstorage_xs SHARED src/shims/dstorage_shim.cpp)
set_target_properties(dstorage_xs PROPERTIES PREFIX "" OUTPUT_NAME "dstorage_xs")
target_link_libraries(dstorage_xs PRIVATE blackwall_core)
target_compile_definitions(dstorage_xs PRIVATE BLACKWALL_BUILDING_DSTORAGE=1)

# The guest COM objects a title reaches through XCRDAPI.dll!DStorageGetFactory
# decode a request's source with the same codecs the handle-based shim uses.
add_library(xcrdapi SHARED src/shims/dstorage_guest.cpp)
set_target_properties(xcrdapi PROPERTIES PREFIX "" OUTPUT_NAME "xcrdapi")
target_link_libraries(xcrdapi PRIVATE blackwall_core)

# Minimal producer for the AV trace cross-module test (issue #319): records into
# the shared `Local\BlackwallAvTrace-<pid>` page the runner's reader reads.
add_library(av_trace_probe SHARED src/shims/av_trace_probe.cpp)
set_target_properties(av_trace_probe PROPERTIES PREFIX "" OUTPUT_NAME "av_trace_probe")
target_link_libraries(av_trace_probe PRIVATE blackwall_core)

add_library(xaudio2_9 SHARED src/shims/xaudio2_shim.cpp src/shims/xma2_decoder.cpp src/shims/xma2_avx2.cpp src/shims/xaudio2_guest.cpp src/shims/xaudio2_null_output.cpp src/shims/xaudio2_9.def)
set_target_properties(xaudio2_9 PROPERTIES PREFIX "" OUTPUT_NAME "xaudio2_9")
target_link_libraries(xaudio2_9 PRIVATE blackwall_core)
target_compile_definitions(xaudio2_9 PRIVATE BLACKWALL_BUILDING_XAUDIO2=1)

add_library(GameInput SHARED src/shims/gameinput_shim.cpp src/shims/gameinput_hid.cpp)
set_target_properties(GameInput PROPERTIES PREFIX "" OUTPUT_NAME "GameInput")
target_link_libraries(GameInput PRIVATE blackwall_core)
target_compile_definitions(GameInput PRIVATE BLACKWALL_BUILDING_GAMEINPUT=1)
if(WIN32)
    # Raw HID gamepads are enumerated through SetupAPI and their reports read
    # through the HID class driver.
    target_link_libraries(GameInput PRIVATE setupapi hid)
endif()

# The Bink 2 shim is warning-clean at /W4, so it opts in on its own instead of
# pulling the rest of blackwall_core with it (see the warnings note above).
blackwall_enable_warnings_for_source(src/shims/bink2_scarlett_shim.cpp)
add_library(Bink2Scarlett SHARED src/shims/bink2_scarlett_shim.cpp)
set_target_properties(Bink2Scarlett PROPERTIES PREFIX "" OUTPUT_NAME "Bink2Scarlett")
target_link_libraries(Bink2Scarlett PRIVATE blackwall_core)
target_compile_definitions(Bink2Scarlett PRIVATE BLACKWALL_BUILDING_BINK2=1)

blackwall_enable_warnings_for_source(src/shims/ffx_upscaler_shim.cpp)
add_library(amd_fidelityfx_upscaler_xbox SHARED src/shims/ffx_upscaler_shim.cpp)
set_target_properties(amd_fidelityfx_upscaler_xbox PROPERTIES PREFIX "" OUTPUT_NAME "amd_fidelityfx_upscaler_xbox")
target_link_libraries(amd_fidelityfx_upscaler_xbox PRIVATE blackwall_core)
target_compile_definitions(amd_fidelityfx_upscaler_xbox PRIVATE BLACKWALL_BUILDING_FFX_UPSCALER=1)

add_library(amd_fidelityfx_loader_xbox SHARED src/shims/ffx_loader_shim.cpp)
set_target_properties(amd_fidelityfx_loader_xbox PROPERTIES PREFIX "" OUTPUT_NAME "amd_fidelityfx_loader_xbox")
target_link_libraries(amd_fidelityfx_loader_xbox PRIVATE blackwall_core amd_fidelityfx_upscaler_xbox)
target_compile_definitions(amd_fidelityfx_loader_xbox PRIVATE BLACKWALL_BUILDING_FFX_LOADER=1)

add_library(libHttpClient_GDK SHARED src/shims/libhttpclient_shim.cpp)
set_target_properties(libHttpClient_GDK PROPERTIES PREFIX "" OUTPUT_NAME "libHttpClient.GDK")
target_link_libraries(libHttpClient_GDK PRIVATE blackwall_core xgameruntime $<$<PLATFORM_ID:Windows>:winhttp>)
target_compile_definitions(libHttpClient_GDK PRIVATE BLACKWALL_BUILDING_LIBHTTPCLIENT=1)

add_library(XCurl SHARED src/shims/xcurl_shim.cpp)
set_target_properties(XCurl PROPERTIES PREFIX "" OUTPUT_NAME "XCurl")
target_link_libraries(XCurl PRIVATE blackwall_core $<$<PLATFORM_ID:Windows>:winhttp>)
target_compile_definitions(XCurl PRIVATE BLACKWALL_BUILDING_XCURL=1)

# ---------------------------------------------------------------------------
# Blackwall CLI Title Runner
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# D3D12 Agility SDK
#
# The loader reads `D3D12SDKVersion` and `D3D12SDKPath` from the application's
# own image. Point BLACKWALL_AGILITY_SDK_DIR at a directory holding D3D12Core.dll
# and those two exports are compiled into the runner, with the runtime copied
# next to the executable under the path the export names. Without a directory
# nothing is exported and the runner uses the inbox runtime, which the startup
# capability probe states as "not announced" instead of leaving it implicit.
# ---------------------------------------------------------------------------
set(BLACKWALL_AGILITY_SDK_DIR "" CACHE PATH
    "Directory holding the Agility SDK's D3D12Core.dll; when set, the runner announces it")
set(BLACKWALL_AGILITY_SDK_VERSION "4" CACHE STRING
    "D3D12SDKVersion to export when BLACKWALL_AGILITY_SDK_DIR is set")

add_executable(blackwall src/main.cpp)
target_link_libraries(blackwall PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall)
if(BLACKWALL_AGILITY_SDK_DIR)
    if(NOT EXISTS "${BLACKWALL_AGILITY_SDK_DIR}/D3D12Core.dll")
        message(FATAL_ERROR
            "BLACKWALL_AGILITY_SDK_DIR is set but ${BLACKWALL_AGILITY_SDK_DIR}/D3D12Core.dll does not exist")
    endif()
    target_sources(blackwall PRIVATE src/gpu/d3d12_agility_exports.cpp)
    target_compile_definitions(blackwall PRIVATE
        BLACKWALL_AGILITY_SDK
        BLACKWALL_AGILITY_SDK_VERSION=${BLACKWALL_AGILITY_SDK_VERSION})
    # The export names the directory `D3D12` beside the executable, so the
    # runtime it names is copied there: the loader joins the two.
    add_custom_command(TARGET blackwall POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:blackwall>/D3D12"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${BLACKWALL_AGILITY_SDK_DIR}/D3D12Core.dll"
            "$<TARGET_FILE_DIR:blackwall>/D3D12/D3D12Core.dll"
        COMMENT "Copying the announced D3D12Core.dll beside the runner")
    message(STATUS
        "Agility SDK announced: version ${BLACKWALL_AGILITY_SDK_VERSION} from ${BLACKWALL_AGILITY_SDK_DIR}")
else()
    message(STATUS "Agility SDK: not announced (no BLACKWALL_AGILITY_SDK_DIR); the inbox D3D12Core.dll is used")
endif()

add_dependencies(blackwall
    d3d12_xs
    xg_xs
    AcpHal
    xapu
    chad
    xmem
    xgameruntime
    XboxBvhBuilder
    dstorage
    dstorage_xs
    xcrdapi
    xaudio2_9
    GameInput
    Bink2Scarlett
    amd_fidelityfx_upscaler_xbox
    amd_fidelityfx_loader_xbox
    libHttpClient_GDK
    XCurl
)

# ---------------------------------------------------------------------------
# M1 Benchmark Harness Runner
#
# Measures the synthetic frame loop once per adapter the host offers and prints
# the per-title report of docs/BENCHMARKS.md. It takes no game, package or
# title data: see include/blackwall/bench/benchmark.h.
# ---------------------------------------------------------------------------
add_executable(blackwall_bench src/bench/main.cpp)
target_link_libraries(blackwall_bench PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall_bench)
blackwall_enable_warnings_for_source(src/bench/frame_time.cpp)
blackwall_enable_warnings_for_source(src/bench/memory_cost.cpp)
blackwall_enable_warnings_for_source(src/bench/adapter_compare.cpp)
blackwall_enable_warnings_for_source(src/bench/title_json.cpp)
blackwall_enable_warnings_for_source(src/bench/title_text.cpp)
blackwall_enable_warnings_for_source(src/bench/process_memory.cpp)
blackwall_enable_warnings_for_source(src/bench/cache.cpp)
blackwall_enable_warnings_for_source(src/bench/workload.cpp)
blackwall_enable_warnings_for_source(src/bench/gpu_workload.cpp)
blackwall_enable_warnings_for_source(src/bench/targets.cpp)

# ---------------------------------------------------------------------------
# The COM-boundary frame recorder and the offline replayer.
#
# `blackwall_frame_capture` records a frame's D3D12.X calls and resource
# snapshots at the COM boundary and replays a capture offline: the framebuffer
# hash, the per-command cost, one texel's history and a shader hot-swap A/B
# comparison. It needs no device, no title and no game data, so a capture kept
# in a test is enough to keep a regression.
#
# The three sources join `blackwall_core`; the bridge, the recorder and the
# replayer are warning-clean at the policy levels above and are pinned to them
# here, because the rest of the library is not.
# ---------------------------------------------------------------------------
# ---------------------------------------------------------------------------
# The offline DXIL batch validator (#356).
#
# The one place dxil.dll runs over a set of emitted modules: it walks a boot
# dump's `*-lifted.bin` containers, groups the refusals by the class the
# validator's own message names, and writes a capped set of examples per class.
# `--hash-contract` answers the question the issue leaves open: whether the
# D3D12 runtime itself refuses a container whose header hash is wrong.
# ---------------------------------------------------------------------------
add_executable(blackwall_dxil_batch src/gpu/dxil_batch_main.cpp)
target_link_libraries(blackwall_dxil_batch PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall_dxil_batch)
blackwall_enable_warnings_for_source(src/gpu/dxil_batch.cpp)

add_executable(blackwall_frame_capture src/bench/frame_replay_main.cpp)
target_link_libraries(blackwall_frame_capture PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall_frame_capture)

# Issue #529: the offline comparison of two versioned frame logs. It reads two
# text files, so it needs no title, no device and no clock, and it follows the
# other offline tools here (`blackwall_frame_capture`, `blackwall_dxil_batch`).
add_executable(blackwall_frame_log_compare src/bench/frame_log_compare_main.cpp)
target_link_libraries(blackwall_frame_log_compare PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall_frame_log_compare)

# Issue #562: the Stage 4 playability run evidence verifier. Offline like the
# other tools here: it reads one evidence record and prints PASS or FAIL per
# criterion, with the evidence fields it needed and did not find.
add_executable(blackwall_playability_verify src/bench/playability_verify_main.cpp)
target_link_libraries(blackwall_playability_verify PRIVATE blackwall_core)
blackwall_enable_warnings(blackwall_playability_verify)
blackwall_enable_warnings_for_source(src/bench/playability.cpp)
blackwall_enable_warnings_for_source(src/runtime/av_sync_harness.cpp)
blackwall_enable_warnings_for_source(src/runtime/av_sync_live.cpp)
blackwall_enable_warnings_for_source(src/runtime/boot_report.cpp)
blackwall_enable_warnings_for_source(src/runtime/boot_plan.cpp)
blackwall_enable_warnings_for_source(src/runtime/unclean_end_marker.cpp)
blackwall_enable_warnings_for_source(src/runtime/input_evidence.cpp)
blackwall_enable_warnings_for_source(src/runtime/frame_log.cpp)
blackwall_enable_warnings_for_source(src/runtime/frame_log_session.cpp)
blackwall_enable_warnings_for_source(src/runtime/frame_stall_watchdog.cpp)
blackwall_enable_warnings_for_source(src/runtime/child_run_state.cpp)
blackwall_enable_warnings_for_source(src/runtime/run_evidence.cpp)
blackwall_enable_warnings_for_source(src/gpu/vulkan_bridge.cpp)
blackwall_enable_warnings_for_source(src/gpu/vulkan_present.cpp)
blackwall_enable_warnings_for_source(src/gpu/frame_capture.cpp)
blackwall_enable_warnings_for_source(src/gpu/frame_replay.cpp)

# ---------------------------------------------------------------------------
# Lilith Desktop Launcher (ADR 0006, Milestone L1)
# ---------------------------------------------------------------------------
add_library(lilith_core STATIC
    apps/lilith/src/lilith_scaffold.cpp
    apps/lilith/src/lilith_json.cpp
    apps/lilith/src/lilith_config.cpp
    apps/lilith/src/lilith_env.cpp
    apps/lilith/src/lilith_runner.cpp
    apps/lilith/src/lilith_diag.cpp
)
target_include_directories(lilith_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/apps/lilith/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(lilith_core PUBLIC
    LILITH_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    LILITH_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    LILITH_VERSION_PATCH=${PROJECT_VERSION_PATCH}
    LILITH_VERSION_STRING="${PROJECT_VERSION}"
    LILITH_LICENSE="GPL-3.0-or-later"
)
blackwall_enable_warnings(lilith_core)

option(BLACKWALL_BUILD_LILITH "Build the Lilith Dear ImGui desktop launcher" ON)
if(BLACKWALL_BUILD_LILITH)
    add_subdirectory(apps/lilith)
endif()

# ---------------------------------------------------------------------------
# Synthetic Scarlett GDK Test Games (compile as real x86-64 PEs linking HLE DLLs)
# ---------------------------------------------------------------------------
add_executable(hello_scarlett tests/synthetic_games/hello_scarlett/main.cpp)
blackwall_enable_warnings(hello_scarlett)
target_link_libraries(hello_scarlett PRIVATE d3d12_xs xgameruntime XboxBvhBuilder)
target_include_directories(hello_scarlett PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(hello_scarlett PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/hello_scarlett"
)
add_custom_command(TARGET hello_scarlett POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/hello_scarlett/MicrosoftGame.Config"
        "$<TARGET_FILE_DIR:hello_scarlett>/MicrosoftGame.Config"
)

add_executable(rt_showcase tests/synthetic_games/rt_showcase/main.cpp)
blackwall_enable_warnings(rt_showcase)
target_link_libraries(rt_showcase PRIVATE d3d12_xs xgameruntime XboxBvhBuilder)
target_include_directories(rt_showcase PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
set_target_properties(rt_showcase PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/rt_showcase"
)
add_custom_command(TARGET rt_showcase POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/rt_showcase/MicrosoftGame.Config"
        "$<TARGET_FILE_DIR:rt_showcase>/MicrosoftGame.Config"
)

# Synthetic Scarlett Game 3: iat_probe (in-process PE64 + ordinal + auto-stub test target)
if(WIN32)
    function(blackwall_add_dummy_import_lib target_name c_src def_file)
        add_library(${target_name} SHARED ${c_src} ${def_file})
        set_target_properties(${target_name} PROPERTIES
            PREFIX ""
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dummy_import_dlls"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dummy_import_libs"
        )
        # Remove the dummy runtime DLL so it cannot be loaded by Windows LoadLibrary;
        # only its import library (.lib/.dll.a) is used at link time.
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E remove -f "$<TARGET_FILE:${target_name}>"
        )
    endfunction()

    blackwall_add_dummy_import_lib(xordinal_hle
        tests/synthetic_games/iat_probe/xordinal_hle_stub.c
        tests/synthetic_games/iat_probe/xordinal_hle.def
    )
    blackwall_add_dummy_import_lib(xgameoverlay_missing
        tests/synthetic_games/iat_probe/xgameoverlay_missing_stub.c
        tests/synthetic_games/iat_probe/xgameoverlay_missing.def
    )
    blackwall_add_dummy_import_lib(xtelemetry_missing
        tests/synthetic_games/iat_probe/xtelemetry_missing_stub.c
        tests/synthetic_games/iat_probe/xtelemetry_missing.def
    )
    blackwall_add_dummy_import_lib(xdelayload_probe
        tests/synthetic_games/iat_probe/xdelayload_probe_stub.c
        tests/synthetic_games/iat_probe/xdelayload_probe.def
    )

    # A real module that ships side-by-side with the title (E1 rule 2).
    add_library(xtitleside SHARED
        tests/synthetic_games/iat_probe/xtitleside.cpp
        tests/synthetic_games/iat_probe/xtitleside.def
    )
    set_target_properties(xtitleside PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/iat_probe"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/dummy_import_libs"
    )

    # N09: a module with real static TLS, mapped by this loader rather than by
    # the host. Its epoch lives in the image's TLS block and starts at a known
    # value, so a test can tell runner memory from a section of the image.
    add_library(tls_probe SHARED
        tests/synthetic_games/tls_probe/tls_probe.cpp
    )
    set_target_properties(tls_probe PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/iat_probe"
    )

    add_library(iat_probe SHARED
        tests/synthetic_games/iat_probe/iat_probe.cpp
    )
    target_link_libraries(iat_probe PRIVATE
        xgameruntime
        xordinal_hle
        xgameoverlay_missing
        xtelemetry_missing
        xdelayload_probe
        xtitleside
    )
    # One delay-load import (never shipped) exercises the delay IAT path.
    target_link_options(iat_probe PRIVATE "/DELAYLOAD:xdelayload_probe.dll")
    target_link_libraries(iat_probe PRIVATE delayimp)
    set_target_properties(iat_probe PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/iat_probe"
    )
    add_custom_command(TARGET iat_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/iat_probe/MicrosoftGame.Config"
            "${CMAKE_BINARY_DIR}/packages/iat_probe/MicrosoftGame.Config"
    )

    # Synthetic Scarlett title for the Bink 2 imports (issue #132): its import
    # table names the sixteen Bink2Scarlett entry points a real title imports.
    # `test_bink2_bitstream` maps it in-process with import routing on, and
    # `blackwall boot packages/bink_imports --in-process --import-routing
    # --report report.json` records the same routes from the command line.
    add_library(bink_imports SHARED tests/synthetic_games/bink_imports/main.cpp)
    target_link_libraries(bink_imports PRIVATE Bink2Scarlett)
    target_include_directories(bink_imports PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(bink_imports PROPERTIES
        PREFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/bink_imports"
    )
    add_custom_command(TARGET bink_imports POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/bink_imports/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:bink_imports>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:Bink2Scarlett>"
            "$<TARGET_FILE_DIR:bink_imports>"
    )
endif()

# Synthetic Scarlett Game 4: scarlett_arena (full-stack Gen9 E2E demo)
add_executable(scarlett_arena tests/synthetic_games/scarlett_arena/main.cpp)
blackwall_enable_warnings(scarlett_arena)
target_link_libraries(scarlett_arena PRIVATE
    xgameruntime
    d3d12_xs
    XboxBvhBuilder
    dstorage
    xaudio2_9
    GameInput
)
target_include_directories(scarlett_arena PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(MINGW)
    target_link_options(scarlett_arena PRIVATE -Wl,--dynamicbase)
endif()
set_target_properties(scarlett_arena PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/scarlett_arena"
)
add_custom_command(TARGET scarlett_arena POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/scarlett_arena/MicrosoftGame.Config"
        "$<TARGET_FILE_DIR:scarlett_arena>/MicrosoftGame.Config"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:xgameruntime>"
        "$<TARGET_FILE:d3d12_xs>"
        "$<TARGET_FILE:XboxBvhBuilder>"
        "$<TARGET_FILE:dstorage>"
        "$<TARGET_FILE:xaudio2_9>"
        "$<TARGET_FILE:GameInput>"
        "$<TARGET_FILE_DIR:scarlett_arena>"
)

# ---------------------------------------------------------------------------
# Synthetic Scarlett Game 5: gen9_bringup (the F21 full-stack Gen9 title)
#
# The title links the shim DLLs a console title imports, the same way
# scarlett_arena does: it is a real x86-64 PE64 whose imports the runner routes
# to the HLE DLLs. `test_gen9_bringup_e2e` streams its package and judges what it
# reports.
# ---------------------------------------------------------------------------
add_executable(gen9_bringup tests/synthetic_games/gen9_bringup/main.cpp)
blackwall_enable_warnings(gen9_bringup)
target_link_libraries(gen9_bringup PRIVATE
    xgameruntime
    d3d12_xs
    XboxBvhBuilder
    dstorage
    xaudio2_9
    GameInput
    xmem
)
target_include_directories(gen9_bringup PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
if(MINGW)
    target_link_options(gen9_bringup PRIVATE -Wl,--dynamicbase)
endif()
set_target_properties(gen9_bringup PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/gen9_bringup"
)
add_custom_command(TARGET gen9_bringup POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/gen9_bringup/MicrosoftGame.Config"
        "$<TARGET_FILE_DIR:gen9_bringup>/MicrosoftGame.Config"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_FILE:xgameruntime>"
        "$<TARGET_FILE:d3d12_xs>"
        "$<TARGET_FILE:XboxBvhBuilder>"
        "$<TARGET_FILE:dstorage>"
        "$<TARGET_FILE:xaudio2_9>"
        "$<TARGET_FILE:GameInput>"
        "$<TARGET_FILE:xmem>"
        "$<TARGET_FILE_DIR:gen9_bringup>"
)

# Issue #563: the smallest retail-shaped synthetic guest. It reads its own TLS
# slot 0, imports a console-only d3d12_xs symbol and presents one frame, so a
# boot through the default interactive mode has to resolve, patch and present
# with no boot flag set.
if(WIN32)
    add_executable(default_boot_probe tests/synthetic_games/default_boot_probe/main.cpp)
    blackwall_enable_warnings(default_boot_probe)
    target_link_libraries(default_boot_probe PRIVATE d3d12_xs xgameruntime xaudio2_9 GameInput)
    target_include_directories(default_boot_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(default_boot_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/default_boot_probe"
    )
    add_custom_command(TARGET default_boot_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/default_boot_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:default_boot_probe>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:d3d12_xs>"
            "$<TARGET_FILE:xgameruntime>"
            "$<TARGET_FILE:xaudio2_9>"
            "$<TARGET_FILE:GameInput>"
            "$<TARGET_FILE_DIR:default_boot_probe>"
    )
    # Issue #569: the faulted synthetic guest. Its exported entry writes through
    # a null pointer at once, so a boot with --report exercises the
    # guest-fault path of the boot report end to end.
    add_executable(fault_probe tests/synthetic_games/fault_probe/main.cpp)
    blackwall_enable_warnings(fault_probe)
    target_include_directories(fault_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(fault_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/fault_probe"
    )
    add_custom_command(TARGET fault_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/fault_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:fault_probe>/MicrosoftGame.Config"
    )
    # Issue #617: the sleeping synthetic guest. It presents one frame and then
    # sleeps past a short stall threshold, so a boot with the frame-stall switch
    # armed exercises the watchdog report and exit code end to end.
    add_executable(stall_probe tests/synthetic_games/stall_probe/main.cpp)
    blackwall_enable_warnings(stall_probe)
    target_link_libraries(stall_probe PRIVATE d3d12_xs xgameruntime)
    target_include_directories(stall_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(stall_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/stall_probe"
    )
    add_custom_command(TARGET stall_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/stall_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:stall_probe>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:d3d12_xs>"
            "$<TARGET_FILE:xgameruntime>"
            "$<TARGET_FILE_DIR:stall_probe>"
    )
    # Issue #747: the silent synthetic guest. It loads the shim and creates a
    # device but presents no frame, so a child boot with the child run-state
    # page reports the page present with zero frames.
    add_executable(silent_probe tests/synthetic_games/silent_probe/main.cpp)
    blackwall_enable_warnings(silent_probe)
    target_link_libraries(silent_probe PRIVATE d3d12_xs xgameruntime)
    target_include_directories(silent_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(silent_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/silent_probe"
    )
    add_custom_command(TARGET silent_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/silent_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:silent_probe>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:d3d12_xs>"
            "$<TARGET_FILE:xgameruntime>"
            "$<TARGET_FILE_DIR:silent_probe>"
    )
    # Issue #834: the synthetic title that ignores BLACKWALL_MAX_FRAMES and
    # presents a fixed budget of frames, so the runner's frame cap enforcement
    # is what ends the run cleanly at the Nth presented frame.
    add_executable(unbounded_probe tests/synthetic_games/unbounded_probe/main.cpp)
    blackwall_enable_warnings(unbounded_probe)
    target_link_libraries(unbounded_probe PRIVATE d3d12_xs xgameruntime)
    target_include_directories(unbounded_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(unbounded_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/unbounded_probe"
    )
    add_custom_command(TARGET unbounded_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/unbounded_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:unbounded_probe>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:d3d12_xs>"
            "$<TARGET_FILE:xgameruntime>"
            "$<TARGET_FILE_DIR:unbounded_probe>"
    )
    # Issue #837: the device-removal synthetic guest. It removes its own host
    # device and reports the removal through a present call, then exits zero,
    # so a boot with --report exercises the removal latch's boot report fields.
    add_executable(device_lost_probe tests/synthetic_games/device_lost_probe/main.cpp)
    blackwall_enable_warnings(device_lost_probe)
    target_link_libraries(device_lost_probe PRIVATE d3d12_xs xgameruntime)
    target_include_directories(device_lost_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(device_lost_probe PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/packages/device_lost_probe"
    )
    add_custom_command(TARGET device_lost_probe POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/synthetic_games/device_lost_probe/MicrosoftGame.Config"
            "$<TARGET_FILE_DIR:device_lost_probe>/MicrosoftGame.Config"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:d3d12_xs>"
            "$<TARGET_FILE:xgameruntime>"
            "$<TARGET_FILE_DIR:device_lost_probe>"
    )
endif()

# ---------------------------------------------------------------------------
# Autonomous Test Suite
#
# CTest label contract (issue #570). Every managed CTest target carries labels
# from this vocabulary only; docs/TESTING.md states the contract and the local
# commands for each set, and `python tools/check_gates.py` (G6) fails when a
# managed target carries no valid label:
#
#   win32        the target is defined on Windows only (blackwall_core is a
#                Windows library, so every blackwall_add_test target is win32)
#   linux-safe   the target is defined on a non-Windows host and passes there
#                with no display and no GPU
#   cpu          audited to run and pass with no graphics adapter, no WARP
#                device requirement and no dxil.dll dependency
#   gpu          the GPU-capable lane: may create a D3D12 or Vulkan device or
#                need a graphics adapter, WARP, or the Windows runner
#   vulkan       exercises the Vulkan backend, bridge, quirk, descriptor-heap
#                or udmabuf path
#
# Every target carries exactly one platform label (win32 or linux-safe) and
# exactly one lane label (cpu or gpu). A target added through
# blackwall_add_test defaults to "win32;gpu"; it joins the cpu lane only after
# it is audited to the rule above, by replacing the default labels explicitly.
# ---------------------------------------------------------------------------
function(blackwall_add_test name src)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE blackwall_core)
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_compile_definitions(${name} PRIVATE
        BLACKWALL_BINARY_DIR="${CMAKE_BINARY_DIR}"
        BLACKWALL_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    add_test(NAME ${name} COMMAND ${name})
    # Default contract labels: Windows-only, GPU-capable lane. The audited cpu
    # set and the Vulkan targets replace this list below.
    set_tests_properties(${name} PROPERTIES LABELS "win32;gpu")
endfunction()

blackwall_add_test(test_version tests/test_version.cpp)
blackwall_enable_warnings(test_version)
blackwall_add_test(test_lilith_scaffold tests/test_lilith_scaffold.cpp)
target_link_libraries(test_lilith_scaffold PRIVATE lilith_core)
blackwall_enable_warnings(test_lilith_scaffold)
set_tests_properties(test_lilith_scaffold PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_x64_prologue_relocator tests/test_x64_prologue_relocator.cpp)
blackwall_enable_warnings(test_x64_prologue_relocator)
# Issue #634: the CTest skip contract helper. Device-free: checks the
# machine-readable skip line, the skipped-part and summary records, and the
# return code path by re-running itself in a child process.
blackwall_add_test(test_skip_contract tests/test_skip_contract.cpp)
blackwall_enable_warnings(test_skip_contract)
set_tests_properties(test_skip_contract PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_title_profile tests/test_title_profile.cpp)
blackwall_enable_warnings(test_title_profile)
if(WIN32)
    # Issue #860: the test runs the built runner's `profile validate` verb.
    add_dependencies(test_title_profile blackwall)
endif()
# Issue #588: the runner safe-mode switch, the documented safe-mode set drift
# check, the versioned title profile validation and precedence with explicit
# CLI flags, and a synthetic boot with safe mode on that still reaches present.
blackwall_add_test(test_i588_safe_mode_profile tests/test_i588_safe_mode_profile.cpp)
blackwall_enable_warnings(test_i588_safe_mode_profile)
if(WIN32)
    add_dependencies(test_i588_safe_mode_profile blackwall default_boot_probe d3d12_xs xgameruntime)
endif()
# Issue #759: the runner-owned unclean-end marker. Device-free: the marker
# record and its write, stale read, clean clear and second-boot behaviour in a
# temporary directory, a refused delete that never fails, the boot report
# unclean_end members and the one-time safe-mode retry precedence.
blackwall_add_test(test_unclean_end_marker tests/test_unclean_end_marker.cpp)
blackwall_enable_warnings(test_unclean_end_marker)
set_tests_properties(test_unclean_end_marker PROPERTIES LABELS "win32;cpu")
# Issue #563: the named boot modes, the four profile keys, their precedence and
# a default interactive boot of the synthetic probe guest.
blackwall_add_test(test_boot_mode_defaults tests/test_boot_mode_defaults.cpp)
blackwall_enable_warnings(test_boot_mode_defaults)
if(WIN32)
    add_dependencies(test_boot_mode_defaults default_boot_probe d3d12_xs xgameruntime)
endif()
# Issue #569: the boot report JSON (blackwall.boot-report/1). Covers the report
# builder and reader, the armed guest-fault writer, a missing or unwritable
# report path and the clean and faulted synthetic boots through the built runner
# with --report.
blackwall_add_test(test_boot_report tests/test_boot_report.cpp)
blackwall_enable_warnings(test_boot_report)
if(WIN32)
    # Issue #768: the boot report reads the silent XAudio2 output fallback fact
    # from the loaded xaudio2_9 shim, so the test links the shim and drives the
    # device-free fallback hook.
    target_link_libraries(test_boot_report PRIVATE xaudio2_9)
    add_dependencies(test_boot_report default_boot_probe fault_probe stall_probe silent_probe unbounded_probe device_lost_probe blackwall d3d12_xs xgameruntime xaudio2_9)
endif()
blackwall_add_test(test_game_config tests/test_game_config.cpp)
blackwall_enable_warnings(test_game_config)
blackwall_add_test(test_pe_loader tests/test_pe_loader.cpp)
blackwall_enable_warnings(test_pe_loader)
blackwall_add_test(test_loader_import_router tests/test_loader_import_router.cpp)
blackwall_enable_warnings(test_loader_import_router)
add_dependencies(test_pe_loader hello_scarlett rt_showcase)

if(WIN32)
    blackwall_add_test(test_inproc_loader tests/test_inproc_loader.cpp)
    blackwall_enable_warnings(test_inproc_loader)
    add_dependencies(test_inproc_loader iat_probe xtitleside xgameruntime)
    # F33: the guest loader's own fidelity test maps a package module with the
    # loader (TLS slot-0 redirection, GetProcAddress on a mapped image, the
    # side-by-side DLL route and the section copy bounds), so it needs the
    # synthetic package and the TLS module built.
    blackwall_add_test(test_guest_loader tests/test_guest_loader.cpp)
    blackwall_enable_warnings(test_guest_loader)
    add_dependencies(test_guest_loader iat_probe xtitleside tls_probe)
    # Issue #1012: the PE mapper contracts that do not need a built package - a
    # forwarded export refused by name and by ordinal, and one package-module
    # cache shared across a diamond of title DLL dependencies.
    blackwall_add_test(test_pe_mapper_contracts tests/test_pe_mapper_contracts.cpp)
    blackwall_enable_warnings(test_pe_mapper_contracts)
    set_tests_properties(test_pe_mapper_contracts PROPERTIES LABELS "win32;cpu")
    # Issue #1012: the console instruction contracts - FlushTarget's SIB index
    # handling, copy-on-write views treated as writable by the CLZERO path, and
    # an unaligned CLZERO loop's bounded line range and RAX phase.
    blackwall_add_test(test_console_insn_contracts tests/test_console_insn_contracts.cpp)
    blackwall_enable_warnings(test_console_insn_contracts)
    set_tests_properties(test_console_insn_contracts PROPERTIES LABELS "win32;cpu")
    # N09: the PE loader's fidelity stage. The TLS redirect is checked on a
    # synthetic image in memory and end to end on a real module with static TLS;
    # the thread lifecycle dispatch is checked with fake subscribers and with
    # real threads; the crash symbolizer against a real exception and a mapped
    # guest module.
    blackwall_add_test(test_loader_tls_lifecycle tests/test_loader_tls_lifecycle.cpp)
    add_dependencies(test_loader_tls_lifecycle tls_probe)
    blackwall_enable_warnings(test_loader_tls_lifecycle)
    blackwall_add_test(test_crash_symbolizer tests/test_crash_symbolizer.cpp)
    add_dependencies(test_crash_symbolizer xtitleside)
    blackwall_enable_warnings(test_crash_symbolizer)
    # i320: stale host frames eliminated from the terminating fault's stack
    # walk so they cannot pollute attribution.
    blackwall_add_test(test_stale_host_frames tests/test_stale_host_frames.cpp)
    add_dependencies(test_stale_host_frames xtitleside)
    blackwall_enable_warnings(test_stale_host_frames)
    # The last-chance report a run prints for itself: one filter, one block, and
    # the exception still leaves the process. The test judges a real unhandled
    # exception by re-running itself as a child, so the block it reads is the one
    # the filter wrote and not a string the test built.
    blackwall_add_test(test_crash_report tests/test_crash_report.cpp)
    blackwall_enable_warnings(test_crash_report)
    # N12: the in-process start-up trace. The test holds the switch to what it
    # promises - off means nothing recorded and every slot left alone - and
    # calls through one generated tracing thunk to prove it reaches the import
    # it was built for and records the call.
    blackwall_add_test(test_boot_trace tests/test_boot_trace.cpp)
    # Issue #1237: the pre-first-frame window status formatting and its switch.
    blackwall_add_test(test_boot_status tests/test_boot_status.cpp)
    blackwall_enable_warnings(test_boot_status)
    set_tests_properties(test_boot_status PROPERTIES LABELS "win32;cpu")
    # Pure work-area clamp/centering geometry and headless visibility decisions.
    blackwall_add_test(test_window_geometry tests/test_window_geometry.cpp)
    blackwall_enable_warnings(test_window_geometry)
    set_tests_properties(test_window_geometry PROPERTIES LABELS "win32;cpu")
    # I277: the last-N shim result ring behind the first-chance fault tracer,
    # and the SEH wrapper that prints it on the second pass of a fault a guest
    # handler let through. The ring is held against the inert and the armed
    # path, its wrap, and the wrapper against a real access violation at the
    # -1 sentinel the issue chases.
    blackwall_add_test(test_av_trace tests/test_av_trace.cpp)
    blackwall_enable_warnings(test_av_trace)
    blackwall_add_test(test_thread_sampler tests/test_thread_sampler.cpp)
    blackwall_enable_warnings(test_thread_sampler)
    # The guest-code breakpoint watcher is exercised on a page the test owns:
    # one RWX page, one `inc; ret` site, the hit counted and re-armed in
    # process, so the detach and dump-quiesce paths hold without a guest.
    blackwall_add_test(test_guest_breakpoints tests/test_guest_breakpoints.cpp)
    blackwall_enable_warnings(test_guest_breakpoints)
    # Issue #319: the probe DLL (a real shim-side module) records into the shared
    # `Local\BlackwallAvTrace-<pid>` page and this test (the runner's reader)
    # must see those records across the module boundary.
    blackwall_add_test(test_av_trace_ring tests/test_av_trace_ring.cpp)
    blackwall_enable_warnings(test_av_trace_ring)
    add_dependencies(test_av_trace_ring av_trace_probe)
    # The i338 register-capture probe runs the same trap-and-step protocol on
    # its own RWX page: five calls through a mov/mov/ret site patched on the
    # ret, the captured register values pinned from the capture lines, the
    # from-hit threshold capturing the last three, the dump quiesce
    # round-tripped, and the report and the shipped bytes checked after the
    # remove.
    blackwall_add_test(test_guest_reg_probe tests/test_guest_reg_probe.cpp)
    blackwall_enable_warnings(test_guest_reg_probe)
    # F53: the shim-open half of the trace is checked against the DirectStorage
    # shim's own open, not against the recorder, so the test calls the real
    # `DStorageOpenFile` / `DStorageOpenXvdFile` of the built DLL.
    target_link_libraries(test_boot_trace PRIVATE dstorage)
    blackwall_enable_warnings(test_boot_trace)
    # F73 (issue #219): bring-up forensics and compiler safety. The MXCSR guard
    # is checked against a real modified FP state (DAZ/FTZ set, a divide
    # unmasked) and against the architecture default inside the guard; the
    # stack dumper walks real threads including its own; the deadlock watchdog
    # is held against a real two-thread critical-section cycle; the device-lost
    # trap is driven by a real debug print on the calling thread; and the
    # ThrowInfo decoder names a real thrown C++ exception caught first chance.
    blackwall_add_test(test_f73_fp_state_guard tests/test_f73_fp_state_guard.cpp)
    blackwall_enable_warnings(test_f73_fp_state_guard)
    blackwall_add_test(test_f73_thread_dump tests/test_f73_thread_dump.cpp)
    blackwall_enable_warnings(test_f73_thread_dump)
    blackwall_add_test(test_f73_throw_info tests/test_f73_throw_info.cpp)
    blackwall_enable_warnings(test_f73_throw_info)
    blackwall_add_test(test_f73_watchdog tests/test_f73_watchdog.cpp)
    blackwall_enable_warnings(test_f73_watchdog)
    blackwall_add_test(test_f73_device_lost_trap tests/test_f73_device_lost_trap.cpp)
    blackwall_enable_warnings(test_f73_device_lost_trap)
    # F72 (issue #218): loader and Win32 bring-up hardening. The unbuffered
    # ReadFile fallback is driven against real files opened with
    # FILE_FLAG_NO_BUFFERING, sync and overlapped; the CLWB to CLFLUSH patch
    # and the faulting-flush VEH skip run a real clflush against a page that
    # is not there; the guest C++ raise goes through the throw hook with an
    # image-relative ThrowInfo and unwinds into a catch; the RtlPcToFileHeader
    # hook answers the base of a module the host loader does not know; the
    # thread-attach delivery reaches a registered title DLL from a real new
    # thread through the runner image's .CRT$XLX TLS callback; the audio
    # flag guardrails sanitize the console-only bits; the timer resolution
    # guard nests and releases.
    blackwall_add_test(test_f72_unbuffered_file tests/test_f72_unbuffered_file.cpp)
    blackwall_enable_warnings(test_f72_unbuffered_file)
    blackwall_add_test(test_f72_console_flush tests/test_f72_console_flush.cpp)
    blackwall_enable_warnings(test_f72_console_flush)
    blackwall_add_test(test_f72_guest_exceptions tests/test_f72_guest_exceptions.cpp)
    blackwall_enable_warnings(test_f72_guest_exceptions)
    blackwall_add_test(test_f72_title_thread_attach tests/test_f72_title_thread_attach.cpp)
    blackwall_enable_warnings(test_f72_title_thread_attach)
    blackwall_add_test(test_f72_audio_guardrails tests/test_f72_audio_guardrails.cpp)
    blackwall_enable_warnings(test_f72_audio_guardrails)
    blackwall_add_test(test_f72_timer_resolution tests/test_f72_timer_resolution.cpp)
    blackwall_enable_warnings(test_f72_timer_resolution)
endif()

# F78 (issue #224): the PIX3 marker decoder and the pass profiler are
# device-free, so their tests run on any host.
blackwall_add_test(test_f78_pix3_decode tests/test_f78_pix3_decode.cpp)
blackwall_enable_warnings(test_f78_pix3_decode)
blackwall_add_test(test_f78_pass_profiler tests/test_f78_pass_profiler.cpp)
blackwall_enable_warnings(test_f78_pass_profiler)

# Issue #529: the versioned frame log, its writer and the offline comparison.
# Issue #645: the bottleneck verdict record and the comparison tool output.
# Device-free like F78, so the tests run on any host and need the tool built.
blackwall_add_test(test_frame_log tests/test_frame_log.cpp)
add_dependencies(test_frame_log blackwall_frame_log_compare)
blackwall_enable_warnings(test_frame_log)
set_tests_properties(test_frame_log PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_frame_log_compare tests/test_frame_log_compare.cpp)
add_dependencies(test_frame_log_compare blackwall_frame_log_compare)
blackwall_enable_warnings(test_frame_log_compare)
set_tests_properties(test_frame_log_compare PROPERTIES LABELS "win32;cpu")

# Issue #650: the Stage 4 report built from a run's frame log
# (`blackwall_bench --from-frame-log`). Device-free: the report reads the log
# offline, and the CLI test spawns the built benchmark in its log mode, which
# opens no adapter and runs no workload.
blackwall_add_test(test_frame_log_report tests/test_frame_log_report.cpp)
add_dependencies(test_frame_log_report blackwall_bench)
blackwall_enable_warnings(test_frame_log_report)
set_tests_properties(test_frame_log_report PROPERTIES LABELS "win32;cpu")

# Issue #617: the frame-stall watchdog state machine with an injected present
# counter and clock, the wait-slot registry, the report formatter and the
# stall exit-class classification. Device-free, no sleep and no exit.
blackwall_add_test(test_frame_stall_watchdog tests/test_frame_stall_watchdog.cpp)
blackwall_enable_warnings(test_frame_stall_watchdog)
set_tests_properties(test_frame_stall_watchdog PROPERTIES LABELS "win32;cpu")

# Issue #562: the Stage 4 playability acceptance criteria and the run evidence
# verifier. Device-free, and the test spawns the built tool for its exit codes.
blackwall_add_test(test_playability_verifier tests/test_playability_verifier.cpp)
add_dependencies(test_playability_verifier blackwall_playability_verify)
blackwall_enable_warnings(test_playability_verifier)

# Issue #618: the playability run evidence writer (the live accumulator, the
# offline directory builder and `blackwall run-evidence`). Device-free, and the
# test spawns the built verifier over the writer's output.
blackwall_add_test(test_run_evidence tests/test_run_evidence.cpp)
add_dependencies(test_run_evidence blackwall_playability_verify)
blackwall_enable_warnings(test_run_evidence)
set_tests_properties(test_run_evidence PROPERTIES LABELS "win32;cpu")

# Issue #1015: the atomic writer's Windows transient open-retry classification
# and attempt accounting. Device-free, CPU lane.
blackwall_add_test(test_atomic_write tests/test_atomic_write.cpp)
blackwall_enable_warnings(test_atomic_write)
set_tests_properties(test_atomic_write PROPERTIES LABELS "win32;cpu")

# Issue #1015: the child run-state page's sequence lock under concurrent
# multi-field input and save writes. Device-free, CPU lane.
blackwall_add_test(test_child_run_state tests/test_child_run_state.cpp)
blackwall_enable_warnings(test_child_run_state)
set_tests_properties(test_child_run_state PROPERTIES LABELS "win32;cpu")

blackwall_add_test(test_kernel_hle tests/test_kernel_hle.cpp)
blackwall_enable_warnings(test_kernel_hle)
blackwall_add_test(test_xmem_mapping tests/test_xmem_mapping.cpp)
if(WIN32)
    # Issue #1065: a second module with its own copy of the shared singletons,
    # loaded by test_xmem_mapping to prove they are bridged across DLLs.
    add_library(xmem_shared_singleton_probe SHARED tests/test_shared_singleton_probe.cpp
        src/core/memory_hotspots.cpp
        src/core/status.cpp
        src/kernel/xmem_release_queue.cpp
        src/kernel/xmem_dirty_watch.cpp)
    target_include_directories(xmem_shared_singleton_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    blackwall_enable_warnings(xmem_shared_singleton_probe)
    add_dependencies(test_xmem_mapping xmem_shared_singleton_probe)
endif()
blackwall_add_test(test_xmem_existing_heaps tests/test_xmem_existing_heaps.cpp)
blackwall_enable_warnings(test_xmem_existing_heaps)
# Issue #767: Part B drives the placed-resource path through the d3d12_xs shim.
target_link_libraries(test_xmem_existing_heaps PRIVATE d3d12_xs)
blackwall_add_test(test_xmem_filebacked_veh tests/test_xmem_filebacked_veh.cpp)
if(WIN32)
    # Issue #942: the shim guest allocation route's watch and file-backed checks.
    target_link_libraries(test_xmem_filebacked_veh PRIVATE xgameruntime)
endif()
blackwall_add_test(test_xmem_section_promotion tests/test_xmem_section_promotion.cpp)
blackwall_enable_warnings(test_xmem_section_promotion)
blackwall_add_test(test_xmem_gpu_sync tests/test_xmem_gpu_sync.cpp)
# Issue #683: a bounded 16-slot cache of host VirtualQuery answers; device-free
# and deterministic, so it runs in the cpu lane.
blackwall_add_test(test_virtual_query_cache tests/test_virtual_query_cache.cpp)
blackwall_enable_warnings(test_virtual_query_cache)
set_tests_properties(test_virtual_query_cache PROPERTIES LABELS "win32;cpu")
# Issue #697: the call-site wiring of VirtualQueryRegionCache into the guest
# memory and VEH query paths, with epoch invalidation on map/unmap/protect, a
# remap-invalidation test and the A/B measurement against the direct host call.
# No device and no WARP, so it runs in the cpu lane.
blackwall_add_test(test_i697_xmem_query_cache tests/test_i697_xmem_query_cache.cpp)
target_link_libraries(test_i697_xmem_query_cache PRIVATE xgameruntime)
blackwall_enable_warnings(test_i697_xmem_query_cache)
set_tests_properties(test_i697_xmem_query_cache PROPERTIES LABELS "win32;cpu")
# F76: the GPU fault-logging UAV (u253), the host readback that backfills the
# 40-bit directory from it, and the pre-dispatch speculative page preparation.
# The first three parts need no device; the live half drives a synthetic device
# through the guest COM path on Windows, so the target links the d3d12_xs shim.
blackwall_add_test(test_xmem_gpu_fault_buffer tests/test_xmem_gpu_fault_buffer.cpp)
target_link_libraries(test_xmem_gpu_fault_buffer PRIVATE d3d12_xs)
blackwall_enable_warnings(test_xmem_gpu_fault_buffer)

# F75 (issue #221): the Zen 2 VEH emulator's CLZERO loop batching and its
# thread-local VirtualQuery permission cache. The decoder cases run anywhere;
# the generated CLZERO loops run wherever Windows gives them RWX memory, with
# the exact fault counts asserted on a host that has no native CLZERO (the
# CI runner) and native byte-exact execution where it has.
blackwall_add_test(test_f75_clzero_batch tests/test_f75_clzero_batch.cpp)
blackwall_enable_warnings(test_f75_clzero_batch)
# F47: the COPY queue's passes and their fence-held staging ring, the
# bidirectional UAV readback diff (AVX2 and its scalar reference), and the
# physical-page alias pool's packing. No device and no host API behind any of
# it, so the same test runs wherever the library builds.
blackwall_add_test(test_f47_async_copy_alias_pool tests/test_f47_async_copy_alias_pool.cpp)
blackwall_enable_warnings(test_f47_async_copy_alias_pool)

# F48: the multi-pool VRAM texture allocator (64 MiB non-RT/DS, 64 MiB RT/DS and
# 4 KiB small-texture pools) and the 4-class DXGI VRAM budget. No device and no
# host API behind any of it, so the same test runs wherever the library builds.
blackwall_add_test(test_f48_vram_multi_pool_allocator tests/test_f48_vram_multi_pool_allocator.cpp)
blackwall_enable_warnings(test_f48_vram_multi_pool_allocator)

# F77: the content-addressed mip upload deduplication store, keyed by the hash
# of a subresource's linear rows plus its dimensions and format, with the LRU
# trim cap and the charge into the F48 4-class budget tracker. No device and no
# host API behind any of it, so the same test runs wherever the library builds.
blackwall_add_test(test_f77_mip_dedup tests/test_f77_mip_dedup.cpp)
blackwall_enable_warnings(test_f77_mip_dedup)

# #412: lifted module dump dedup by content hash plus first-hit bound
# accounting. No device and no host API behind it, so the same test runs
# wherever the library builds.
blackwall_add_test(test_dxil_lifted_dump tests/test_dxil_lifted_dump.cpp)
blackwall_enable_warnings(test_dxil_lifted_dump)

# F68: the smart discrete-GPU adapter selection, the VRAM-based Series X/S
# profile auto-tuning and the 4-6 GiB low-VRAM OOM guards. No device and no
# host API behind any of it, so the same test runs wherever the library builds.
blackwall_add_test(test_adapter_selection tests/test_adapter_selection.cpp)
blackwall_enable_warnings(test_adapter_selection)

# F55: Wire F47 COPY-queue feeding, async relay AVX2 UAV diffing, GPU-owned alias pools, and 8 MiB write-watch coalescing.
# No device and no host API behind any of it, so the same test runs wherever the library builds.
blackwall_add_test(test_f55_copyqueue_async_alias_writewatch tests/test_f55_copyqueue_async_alias_writewatch.cpp)
blackwall_enable_warnings(test_f55_copyqueue_async_alias_writewatch)

# F80: the hierarchical two-level write watch (64-way address striping and the
# 2 MiB super-chunk cold-skip counters), the placed 16 MiB shadow-buffer slabs
# with the slack cap, the bounded spill-back promotion and the fence-delayed
# off-lock release. The journal, the slabs, the promoter and the release queue
# take no host call, so the whole test runs wherever the library builds.
blackwall_add_test(test_f80_hierarchical_writewatch tests/test_f80_hierarchical_writewatch.cpp)
blackwall_enable_warnings(test_f80_hierarchical_writewatch)
# Issue #682: the placed shadow slab sub-allocator (16 MiB slabs, first-fit
# free blocks with coalescing, the retention cap and the StandaloneCommit
# fallback). Device-free and portable, so the test runs wherever the library
# builds.
blackwall_add_test(test_placed_shadow_slab_allocator tests/test_placed_shadow_slab_allocator.cpp)
set_tests_properties(test_placed_shadow_slab_allocator PROPERTIES LABELS "win32;cpu")
blackwall_enable_warnings(test_placed_shadow_slab_allocator)
# Issue #686: the in-place mip-residency guard (two-phase promotion through an
# injected allocator hook, rollback on VRAM OOM keeping the previous mip chain,
# in-place demotion). Device-free and portable, so the test runs wherever the
# library builds.
blackwall_add_test(test_mip_residency_guard tests/test_mip_residency_guard.cpp)
set_tests_properties(test_mip_residency_guard PROPERTIES LABELS "win32;cpu")
blackwall_enable_warnings(test_mip_residency_guard)
# Issue #578: the card-memory residency priority policy (class mapping, recorded
# requested and applied priority, invalid input and the budget pressure decision
# that protects the frame working set). Device-free and portable, so cpu lane.
blackwall_add_test(test_i578_residency_policy tests/test_i578_residency_policy.cpp)
set_tests_properties(test_i578_residency_policy PROPERTIES LABELS "win32;cpu")
blackwall_enable_warnings(test_i578_residency_policy)
blackwall_enable_warnings_for_source(src/gpu/residency_policy.cpp)
# Issue #685: the streamed buffer range pool over abstract slab handles, with
# first-fit coalescing, fence-deferred retirement and fail-closed allocation.
# Device-free and deterministic, so it runs in the cpu lane.
blackwall_add_test(test_streamed_buffer_range_pool tests/test_streamed_buffer_range_pool.cpp)
blackwall_enable_warnings(test_streamed_buffer_range_pool)
blackwall_enable_warnings_for_source(src/gpu/streamed_buffer_range_pool.cpp)
set_tests_properties(test_streamed_buffer_range_pool PROPERTIES LABELS "win32;cpu")
# Issue #404: the 3-level 64 KiB PageBits radix table, the 16-slot committed
# region cache and its epoch invalidation, the 32-way sharded page registry, the
# 16-way sharded counters and indices and the bounded background release queue.
# Device-free and portable, so the test runs wherever the library builds.
blackwall_add_test(test_i404_xmem_sharding tests/test_i404_xmem_sharding.cpp)
blackwall_enable_warnings(test_i404_xmem_sharding)
# N6 readiness gate: the synthetic pipeline test drives the gate on its own
# clock, so boot-to-ready is measured without a title and without sleeping.
blackwall_add_test(test_readiness_gate tests/test_readiness_gate.cpp)
blackwall_enable_warnings(test_readiness_gate)
blackwall_enable_warnings_for_source(src/runtime/readiness_gate.cpp)
# N09's three pieces are warning-clean at the policy levels and are pinned to
# them here, as the N4 and N7 pairs are.
blackwall_enable_warnings_for_source(src/loader/pe_tls.cpp)
blackwall_enable_warnings_for_source(src/loader/thread_lifecycle.cpp)
# F33's loader pieces: the TLS slot-0 redirect, the LOAD_CONFIG preparation, the
# ApiSet namespace reader and the console allocation translation. Each is
# warning-clean at the policy levels and is pinned to them here.
blackwall_enable_warnings_for_source(src/loader/tls_slot0.cpp)
blackwall_enable_warnings_for_source(src/loader/load_config.cpp)
blackwall_enable_warnings_for_source(src/loader/api_set.cpp)
blackwall_enable_warnings_for_source(src/runtime/console_alloc.cpp)
if(WIN32)
    blackwall_enable_warnings_for_source(src/runtime/crash_symbolizer.cpp)
    blackwall_enable_warnings_for_source(src/runtime/crash_report.cpp)
    blackwall_enable_warnings_for_source(src/runtime/boot_trace.cpp)
    blackwall_enable_warnings_for_source(src/runtime/boot_status.cpp)
endif()
blackwall_enable_warnings_for_source(src/runtime/diag_mcp.cpp)
blackwall_enable_warnings_for_source(src/runtime/diagnose_report.cpp)
blackwall_enable_warnings_for_source(src/runtime/crash_classification.cpp)
blackwall_enable_warnings_for_source(src/runtime/x64_prologue_relocator.cpp)
# Issue #425: the bounded memory and coherence hotspot profiler is warning-clean
# at the policy levels like the rest of the telemetry it feeds.
blackwall_enable_warnings_for_source(src/core/memory_hotspots.cpp)
blackwall_enable_warnings_for_source(src/runtime/diagnose_command.cpp)
blackwall_enable_warnings_for_source(src/runtime/bounded_boot.cpp)
blackwall_enable_warnings_for_source(src/runtime/matrix_report.cpp)
blackwall_enable_warnings_for_source(src/runtime/settings_catalog.cpp)
blackwall_enable_warnings_for_source(src/runtime/save_roots.cpp)
blackwall_enable_warnings_for_source(src/runtime/save_journal.cpp)
blackwall_enable_warnings_for_source(src/runtime/matrix_command.cpp)
blackwall_enable_warnings_for_source(src/runtime/impact_counter.cpp)
# The N4 mapping engine and its test are warning-clean at the policy levels, and
# are pinned to them here. blackwall_core keeps the flags off for the rest of the
# tree on purpose; see the Warnings section at the top of this file.
blackwall_enable_warnings(test_xmem_mapping)
blackwall_enable_warnings_for_source(src/kernel/xmem_mapping.cpp)
# F77: the unified 64 KiB/4 KiB buddy arena lives in the mapping engine and is
# warning-clean at the same policy levels. No device and no host API behind its
# test, so it runs wherever the library builds.
blackwall_add_test(test_xmem_buddy_arena tests/test_xmem_buddy_arena.cpp)
blackwall_enable_warnings(test_xmem_buddy_arena)
blackwall_enable_warnings(test_xmem_filebacked_veh)
blackwall_enable_warnings(test_xmem_gpu_sync)
blackwall_enable_warnings_for_source(src/kernel/xmem_sections.cpp)
blackwall_enable_warnings_for_source(src/kernel/xmem_dirty_watch.cpp)
blackwall_enable_warnings_for_source(src/kernel/xmem_release_queue.cpp)
blackwall_enable_warnings_for_source(src/kernel/xmem_section_promotion.cpp)
blackwall_enable_warnings_for_source(src/kernel/xmemory.cpp)
blackwall_enable_warnings_for_source(src/kernel/virtual_query_cache.cpp)
blackwall_enable_warnings_for_source(src/kernel/guest_virtual_query.cpp)
# Issue #1007: the RDNA2 IR-to-SPIR-V emitter is portable and warning-clean at
# the policy levels.
blackwall_enable_warnings_for_source(src/gpu/rdna2_spirv.cpp)
# F77: the content-addressed mip upload deduplication store is portable too -
# no device and no host API behind it - and warning-clean at the policy levels.
blackwall_enable_warnings_for_source(src/gpu/mip_dedup.cpp)
# Issue #406: the detile scratch arena pool, the 4-level VRAM pressure ladder,
# the in-place update guard and the stream pager are portable decisions over
# plain values, warning-clean at the policy levels.
blackwall_enable_warnings_for_source(src/gpu/texture_stream_pressure.cpp)
blackwall_enable_warnings_for_source(src/gpu/mip_residency_guard.cpp)
blackwall_enable_warnings_for_source(src/gpu/placed_shadow_slab_allocator.cpp)
blackwall_enable_warnings_for_source(src/gpu/texture_pressure_wiring.cpp)
if(NOT WIN32)
    # The runner target is Windows-only, but the mapping engine and its tests
    # are portable. Build them standalone on other hosts, so the non-Windows
    # reservation path and the copy fallback are compiled and exercised in CI.
    # The target is excluded from the default build and built by name. The
    # section backing and the dirty-page watch come with it: both are portable
    # files whose Windows bodies fall back to a stated NotImplemented, and the
    # store links against them on every host.
    find_package(Threads REQUIRED)
    add_executable(test_xmem_mapping_host EXCLUDE_FROM_ALL
        tests/test_xmem_mapping.cpp
        src/kernel/xmem_mapping.cpp
        src/kernel/xmem_sections.cpp
        src/kernel/xmem_dirty_watch.cpp
        src/kernel/xmem_release_queue.cpp
        src/kernel/xmem_section_promotion.cpp
        src/kernel/xmem_existing_heaps.cpp
        src/core/memory_hotspots.cpp
        src/core/status.cpp
    )
    target_include_directories(test_xmem_mapping_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_xmem_mapping_host PRIVATE Threads::Threads)
    blackwall_enable_warnings(test_xmem_mapping_host)
    add_test(NAME test_xmem_mapping_host COMMAND test_xmem_mapping_host)
    set_tests_properties(test_xmem_mapping_host PROPERTIES LABELS "linux-safe;cpu")
    # Issue #715: the placed shadow slab allocator is portable bookkeeping, so
    # its device-free test is built standalone on Linux. Running it under
    # libstdc++ exercises the vector move-assignment path a Windows host's
    # standard library hides. Issue #1023 registers it as a CTest target with
    # the linux-safe;cpu labels so the label contract and Linux CI CTest cover
    # it.
    add_executable(test_placed_shadow_slab_allocator_host
        tests/test_placed_shadow_slab_allocator.cpp
        src/gpu/placed_shadow_slab_allocator.cpp
        src/core/status.cpp
    )
    target_include_directories(test_placed_shadow_slab_allocator_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    # Issue #999: the standing copy slab pool runs a background worker thread,
    # so the standalone host build links the thread runtime.
    target_link_libraries(test_placed_shadow_slab_allocator_host PRIVATE Threads::Threads)
    blackwall_enable_warnings(test_placed_shadow_slab_allocator_host)
    add_test(NAME test_placed_shadow_slab_allocator_host
             COMMAND test_placed_shadow_slab_allocator_host)
    set_tests_properties(test_placed_shadow_slab_allocator_host PROPERTIES
        LABELS "linux-safe;cpu")
    # Issue #454: the RDNA2 ISA smoke test runs as a host CPU build on Linux so
    # the opcode tables and the decoder are exercised without a GPU or a
    # Windows-only runner dependency.
    add_executable(test_rdna2_cpu_host EXCLUDE_FROM_ALL
        tests/test_rdna2_cpu_smoke.cpp
        src/gpu/rdna2_isa.cpp
        src/gpu/rdna2_ir.cpp
        src/gpu/rdna2_cfg.cpp
        src/core/status.cpp
    )
    target_include_directories(test_rdna2_cpu_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_rdna2_cpu_host)
    add_test(NAME test_rdna2_cpu_host COMMAND test_rdna2_cpu_host)
    set_tests_properties(test_rdna2_cpu_host PROPERTIES LABELS "linux-safe;cpu")
    # Issue #551: the CFG structuring and ISA coverage tests are host CPU tests
    # too. Both lift programs to DXIL, so they link the portable RDNA2 and DXIL
    # sources the lifter needs, built once in a shared static library so the
    # lifter is not compiled twice. The validator's non-Windows body reports
    # itself unavailable, so no dxil.dll and no GPU are required, and the
    # assertions that depend on it are skipped there.
    add_library(blackwall_rdna2_host STATIC EXCLUDE_FROM_ALL
        src/gpu/rdna2_isa.cpp
        src/gpu/rdna2_native.cpp
        src/gpu/rdna2_ir.cpp
        src/gpu/rdna2_cfg.cpp
        src/gpu/rdna2_bdd.cpp
        src/gpu/rdna2_wave.cpp
        src/gpu/rdna2_waterfall.cpp
        src/gpu/rdna2_lifter.cpp
        src/gpu/rdna2_dxil_opt.cpp
        src/gpu/lift_cache.cpp
        src/gpu/dxil_bitcode.cpp
        src/gpu/dxil_validator.cpp
        src/gpu/descriptor_mirror.cpp
        src/gpu/dxil_lifted_dump.cpp
        src/gpu/pipeline_pool.cpp
        # Issue #1173: the pooled compile callback now runs under the same
        # structured-exception guard the driver call uses, and the guard is
        # portable (a plain call on a host with no SEH), so the host library
        # links it beside the pool that calls it.
        src/gpu/pso_seh_guard.cpp
        # Issue #753: the faulted-pipeline store beside the warm manifest uses
        # WarmCacheIdentity and WarmManifestDigest64 from warm_manifest.cpp.
        src/gpu/warm_manifest.cpp
        src/core/atomic_write.cpp
        src/core/thread_placement.cpp
        src/core/thread_priority.cpp
        src/core/status.cpp
    )
    target_include_directories(blackwall_rdna2_host PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(blackwall_rdna2_host PUBLIC Threads::Threads)
    blackwall_enable_warnings(blackwall_rdna2_host)
    add_executable(test_rdna2_cfg_host EXCLUDE_FROM_ALL tests/test_rdna2_cfg.cpp)
    target_include_directories(test_rdna2_cfg_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_rdna2_cfg_host PRIVATE blackwall_rdna2_host)
    blackwall_enable_warnings(test_rdna2_cfg_host)
    add_test(NAME test_rdna2_cfg_host COMMAND test_rdna2_cfg_host)
    set_tests_properties(test_rdna2_cfg_host PROPERTIES LABELS "linux-safe;cpu")
    # Issue #1007: the RDNA2 IR-to-SPIR-V emitter is portable host code. The
    # Linux host target builds the device-free emitter and structural tests.
    add_executable(test_rdna2_spirv_host EXCLUDE_FROM_ALL
        tests/test_rdna2_spirv.cpp
        src/gpu/rdna2_spirv.cpp
        src/gpu/rdna2_isa.cpp
        src/gpu/rdna2_ir.cpp
        src/gpu/rdna2_cfg.cpp
        src/core/status.cpp
    )
    target_include_directories(test_rdna2_spirv_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_rdna2_spirv_host)
    add_test(NAME test_rdna2_spirv_host COMMAND test_rdna2_spirv_host)
    set_tests_properties(test_rdna2_spirv_host PROPERTIES LABELS "linux-safe;cpu")
    add_executable(test_rdna2_isa_coverage_host EXCLUDE_FROM_ALL
        tests/test_rdna2_isa_coverage.cpp
    )
    target_include_directories(test_rdna2_isa_coverage_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_compile_definitions(test_rdna2_isa_coverage_host PRIVATE
        BLACKWALL_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
    )
    target_link_libraries(test_rdna2_isa_coverage_host PRIVATE blackwall_rdna2_host)
    blackwall_enable_warnings(test_rdna2_isa_coverage_host)
    add_test(NAME test_rdna2_isa_coverage_host COMMAND test_rdna2_isa_coverage_host)
    set_tests_properties(test_rdna2_isa_coverage_host PROPERTIES LABELS "linux-safe;cpu")
    # Issue #570: the portable Vulkan tests, built standalone for a non-Windows
    # host with no display and no GPU. The quirks table, the descriptor-heap
    # gate and the udmabuf plan pass with no device; the bridge translation
    # half runs with no device and its live half records a named skip reason
    # in the log when the host has no Vulkan device. The Linux Vulkan CI job
    # builds these four targets by name and runs them through the vulkan label.
    add_executable(test_vulkan_quirks_host EXCLUDE_FROM_ALL
        tests/test_vulkan_quirks.cpp
        src/gpu/vulkan_quirks.cpp
    )
    target_include_directories(test_vulkan_quirks_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_quirks_host)
    add_test(NAME test_vulkan_quirks_host COMMAND test_vulkan_quirks_host)
    set_tests_properties(test_vulkan_quirks_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    add_executable(test_vulkan_descriptor_heap_host EXCLUDE_FROM_ALL
        tests/test_vulkan_descriptor_heap.cpp
        src/gpu/vulkan_descriptor_heap.cpp
        src/gpu/vulkan_quirks.cpp
    )
    target_include_directories(test_vulkan_descriptor_heap_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_descriptor_heap_host)
    add_test(NAME test_vulkan_descriptor_heap_host COMMAND test_vulkan_descriptor_heap_host)
    set_tests_properties(test_vulkan_descriptor_heap_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    add_executable(test_udmabuf_host EXCLUDE_FROM_ALL
        tests/test_udmabuf.cpp
        src/gpu/udmabuf.cpp
    )
    target_include_directories(test_udmabuf_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_udmabuf_host)
    add_test(NAME test_udmabuf_host COMMAND test_udmabuf_host)
    set_tests_properties(test_udmabuf_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    add_executable(test_vulkan_bridge_host EXCLUDE_FROM_ALL
        tests/test_vulkan_bridge.cpp
        src/gpu/vulkan_backend.cpp
        src/gpu/vulkan_bridge.cpp
        src/gpu/vulkan_translate.cpp
        src/gpu/vulkan_descriptor_heap.cpp
        src/gpu/vulkan_quirks.cpp
        src/gpu/frame_capture.cpp
        src/gpu/frame_replay.cpp
        src/gpu/barrier_scope.cpp
        src/gpu/gpu_state_shadow.cpp
        src/gpu/state_shadow_wiring.cpp
        src/core/status.cpp
    )
    target_include_directories(test_vulkan_bridge_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_bridge_host)
    target_link_libraries(test_vulkan_bridge_host PRIVATE Threads::Threads dl)
    add_test(NAME test_vulkan_bridge_host COMMAND test_vulkan_bridge_host)
    set_tests_properties(test_vulkan_bridge_host PROPERTIES LABELS "linux-safe;gpu;vulkan")
    # Issue #1003: the device-free synchronization2 and timeline semaphore
    # planning decisions, portable with no display and no GPU.
    add_executable(test_vulkan_sync2_host EXCLUDE_FROM_ALL tests/test_vulkan_sync2.cpp)
    target_include_directories(test_vulkan_sync2_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_sync2_host)
    add_test(NAME test_vulkan_sync2_host COMMAND test_vulkan_sync2_host)
    set_tests_properties(test_vulkan_sync2_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    # Issue #1004: the device-free descriptor-buffer and push-descriptor
    # planning decisions, portable with no display and no GPU.
    add_executable(test_vulkan_descriptor_buffer_host EXCLUDE_FROM_ALL
        tests/test_vulkan_descriptor_buffer.cpp)
    target_include_directories(test_vulkan_descriptor_buffer_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_descriptor_buffer_host)
    add_test(NAME test_vulkan_descriptor_buffer_host COMMAND test_vulkan_descriptor_buffer_host)
    set_tests_properties(test_vulkan_descriptor_buffer_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    # Issue #1005: device-free slab/ReBAR heap, sparse virtual arena and trim
    # bookkeeping, portable with no display and no GPU.
    add_executable(test_vulkan_memory_host EXCLUDE_FROM_ALL tests/test_vulkan_memory.cpp)
    target_include_directories(test_vulkan_memory_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_memory_host)
    add_test(NAME test_vulkan_memory_host COMMAND test_vulkan_memory_host)
    set_tests_properties(test_vulkan_memory_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    # Issue #1006: the device-free HDR10 swapchain and present wait/timing
    # planning decisions, portable with no display and no GPU.
    add_executable(test_vulkan_present_ext_host EXCLUDE_FROM_ALL tests/test_vulkan_present_ext.cpp)
    target_include_directories(test_vulkan_present_ext_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    blackwall_enable_warnings(test_vulkan_present_ext_host)
    add_test(NAME test_vulkan_present_ext_host COMMAND test_vulkan_present_ext_host)
    set_tests_properties(test_vulkan_present_ext_host PROPERTIES LABELS "linux-safe;cpu;vulkan")
    # Issue #1074: portable host checks for the Linux runtime parity paths:
    # POSIX shm_open/mmap ChildRunState round-trip and teardown, sched_getaffinity
    # and sched_setaffinity SoftCpuSet save/restore, and the SYS_futex_waitv
    # multi-wait helper with its ENOSYS fallback.
    add_executable(test_runtime_parity_host EXCLUDE_FROM_ALL
        tests/test_runtime_parity_host.cpp
        src/runtime/child_run_state.cpp
        src/core/thread_placement.cpp
        src/kernel/xruntime.cpp
        src/core/status.cpp
    )
    target_include_directories(test_runtime_parity_host PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
    )
    target_link_libraries(test_runtime_parity_host PRIVATE Threads::Threads rt)
    blackwall_enable_warnings(test_runtime_parity_host)
    add_test(NAME test_runtime_parity_host COMMAND test_runtime_parity_host)
    set_tests_properties(test_runtime_parity_host PROPERTIES LABELS "linux-safe;cpu")
endif()
blackwall_add_test(test_xgameruntime_abi tests/test_xgameruntime_abi.cpp)
blackwall_enable_warnings(test_xgameruntime_abi)
target_link_libraries(test_xgameruntime_abi PRIVATE xgameruntime)
if(WIN32)
    # Issue #745: the mount-path test runs a synthetic boot of the probe guest.
    add_dependencies(test_xgameruntime_abi default_boot_probe)
endif()
# #566: XGameSave crash-safe blob updates, quota enforcement and restart
# persistence over the shim's local-disk containers. Device-free.
blackwall_add_test(test_xgamesave_persistence tests/test_xgamesave_persistence.cpp)
target_link_libraries(test_xgamesave_persistence PRIVATE xgameruntime blackwall_core)
blackwall_enable_warnings(test_xgamesave_persistence)
# Issue #623: durable per-user save and PLS roots, one-time legacy migration
# and filesystem-backed space figures. Device-free.
blackwall_add_test(test_save_roots tests/test_save_roots.cpp)
target_link_libraries(test_save_roots PRIVATE xgameruntime)
blackwall_enable_warnings(test_save_roots)
# Issue #1151: the Win32 file IO journal of a redirected title write.
blackwall_add_test(test_save_journal tests/test_save_journal.cpp)
target_link_libraries(test_save_journal PRIVATE blackwall_core)
blackwall_enable_warnings(test_save_journal)
# The console reservation shape is Win32 page management; the Linux CI job
# exercises the mapping engine host build instead.
if(WIN32)
    blackwall_add_test(test_xmem_console_reservation tests/test_xmem_console_reservation.cpp)
    blackwall_enable_warnings(test_xmem_console_reservation)
    target_link_libraries(test_xmem_console_reservation PRIVATE xgameruntime)
    blackwall_add_test(test_xmem_allocator_window tests/test_xmem_allocator_window.cpp)
    target_link_libraries(test_xmem_allocator_window PRIVATE xgameruntime)
    blackwall_enable_warnings(test_xmem_allocator_window)
endif()
blackwall_add_test(test_xwinrt_activation tests/test_xwinrt_activation.cpp)
blackwall_enable_warnings(test_xwinrt_activation)
target_link_libraries(test_xwinrt_activation PRIVATE xgameruntime)
blackwall_add_test(test_xbl_offline tests/test_xbl_offline.cpp)
blackwall_enable_warnings(test_xbl_offline)
target_link_libraries(test_xbl_offline PRIVATE xgameruntime)
blackwall_add_test(test_query_api_impl tests/test_query_api_impl.cpp)
blackwall_enable_warnings(test_query_api_impl)
target_link_libraries(test_query_api_impl PRIVATE xgameruntime)
blackwall_add_test(test_xtaskqueue_xasync tests/test_xtaskqueue_xasync.cpp)
blackwall_enable_warnings(test_xtaskqueue_xasync)
target_link_libraries(test_xtaskqueue_xasync PRIVATE xgameruntime)
blackwall_add_test(test_d3d12_warp tests/test_d3d12_warp.cpp)
blackwall_enable_warnings(test_d3d12_warp)
if(WIN32)
    # Issue #1070: the regression half drives a synthetic shim device and
    # BlackwallShutdownD3D12Shim through the d3d12_xs shim.
    target_link_libraries(test_d3d12_warp PRIVATE d3d12_xs)
endif()
blackwall_add_test(test_d3d12_core_probe tests/test_d3d12_core_probe.cpp)
target_include_directories(test_d3d12_core_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
blackwall_enable_warnings(test_d3d12_core_probe)
blackwall_enable_warnings_for_source(src/gpu/d3d12_core_probe.cpp)
blackwall_add_test(test_preflight_doctor tests/test_preflight_doctor.cpp)
target_include_directories(test_preflight_doctor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
blackwall_enable_warnings(test_preflight_doctor)
blackwall_add_test(test_settings_catalog tests/test_settings_catalog.cpp)
blackwall_enable_warnings(test_settings_catalog)
add_dependencies(test_settings_catalog blackwall)
target_compile_definitions(test_settings_catalog PRIVATE BLACKWALL_CLI_PATH="$<TARGET_FILE:blackwall>")
set_tests_properties(test_settings_catalog PROPERTIES LABELS "win32;gpu")
blackwall_add_test(test_thread_placement tests/test_thread_placement.cpp)
blackwall_enable_warnings(test_thread_placement)
blackwall_add_test(test_guest_cpu_topology tests/test_guest_cpu_topology.cpp)
blackwall_enable_warnings(test_guest_cpu_topology)
blackwall_add_test(test_thread_priority tests/test_thread_priority.cpp)
blackwall_enable_warnings(test_thread_priority)
blackwall_add_test(test_ecoqos tests/test_ecoqos.cpp)
blackwall_enable_warnings(test_ecoqos)
blackwall_add_test(test_diagnostic_hud tests/test_diagnostic_hud.cpp)
blackwall_enable_warnings(test_diagnostic_hud)
blackwall_add_test(test_xg_layout tests/test_xg_layout.cpp)
blackwall_enable_warnings(test_xg_layout)
target_link_libraries(test_xg_layout PRIVATE xg_xs)
# Issue #1018: the LiftOptionsDigest metadata fold and report cleanup, the
# coherence descriptor/SRV/pool/drain/write-watch fixes, the rt_bvh tombstone
# reuse and the 3D xg_layout mip sizing/slice stride. Device-free CPU targets.
blackwall_add_test(test_lift_cache tests/test_lift_cache.cpp)
blackwall_enable_warnings(test_lift_cache)
set_tests_properties(test_lift_cache PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_coherence tests/test_coherence.cpp)
blackwall_enable_warnings(test_coherence)
set_tests_properties(test_coherence PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_rt_bvh tests/test_rt_bvh.cpp)
blackwall_enable_warnings(test_rt_bvh)
set_tests_properties(test_rt_bvh PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_bcpack_gpu tests/test_bcpack_gpu.cpp)
target_link_libraries(test_bcpack_gpu PRIVATE blackwall_core)
target_include_directories(test_bcpack_gpu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/io
)
blackwall_enable_warnings(test_bcpack_gpu)
# Issue #1002: the AVX2 16-lane rANS BCPack decoder and BMI2 BC7 packed-history
# reconstruction, pinned bit for bit against the scalar reference over BC1,
# BC3, BC4, BC5, BC6H and BC7 vectors. Device-free: audited to the cpu lane.
blackwall_add_test(test_bcpack tests/test_bcpack.cpp)
blackwall_enable_warnings(test_bcpack)
target_include_directories(test_bcpack PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/io
)
set_tests_properties(test_bcpack PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_d3d12_guest_texture tests/test_d3d12_guest_texture.cpp)
blackwall_enable_warnings(test_d3d12_guest_texture)
target_link_libraries(test_d3d12_guest_texture PRIVATE d3d12_xs)
set_tests_properties(test_d3d12_guest_texture PROPERTIES ENVIRONMENT "BLACKWALL_REAL_TITLE=1")
blackwall_add_test(test_d3d12_list_layout tests/test_d3d12_list_layout.cpp)
blackwall_enable_warnings(test_d3d12_list_layout)
target_link_libraries(test_d3d12_list_layout PRIVATE d3d12_xs)
set_tests_properties(test_d3d12_list_layout PROPERTIES ENVIRONMENT "BLACKWALL_REAL_TITLE=1")
blackwall_add_test(test_d3d12_present_window tests/test_d3d12_present_window.cpp)
blackwall_enable_warnings(test_d3d12_present_window)
target_link_libraries(test_d3d12_present_window PRIVATE d3d12_xs)
set_tests_properties(test_d3d12_present_window PROPERTIES ENVIRONMENT "BLACKWALL_REAL_TITLE=1")
blackwall_add_test(test_d3d12_frame_pacing tests/test_d3d12_frame_pacing.cpp)
blackwall_enable_warnings(test_d3d12_frame_pacing)
target_link_libraries(test_d3d12_frame_pacing PRIVATE d3d12_xs)
set_tests_properties(test_d3d12_frame_pacing PROPERTIES ENVIRONMENT "BLACKWALL_REAL_TITLE=1")
# F21: the present schedule itself, with the clock, the timer and the vblank wait
# injected, so the whole of it is checked with no device, no window and no sleep.
# The live half is `test_d3d12_present_pacing` below.
blackwall_add_test(test_present_pacing tests/test_present_pacing.cpp)
blackwall_enable_warnings(test_present_pacing)
blackwall_enable_warnings_for_source(src/gpu/present_pacing.cpp)
# Issue #586: the audio and video sync harness with injectable audio and frame
# clocks, its drift, underrun and overrun budgets, and the machine-readable
# evidence document the playability verifier's `audio` member accepts. No
# device, no audio hardware, no thread and no host clock behind it.
blackwall_add_test(test_audio_video_sync tests/test_audio_video_sync.cpp)
blackwall_enable_warnings(test_audio_video_sync)
set_tests_properties(test_audio_video_sync PROPERTIES LABELS "win32;cpu")
# F79: the host-side render-pass hooks a frame's post-render work runs through,
# with no device: the planes a frame binds, the planes each pass may touch, and
# the HUD plane that reaches only the composite.
blackwall_add_test(test_frame_gen_hooks tests/test_frame_gen_hooks.cpp)
blackwall_enable_warnings(test_frame_gen_hooks)
blackwall_enable_warnings_for_source(src/gpu/frame_gen_hooks.cpp)
# F21: the same schedule driven through PresentX and WaitFrameEventX on a real
# swap chain, and the telemetry the ABI hands out about it.
if(WIN32)
    blackwall_add_test(test_d3d12_present_pacing tests/test_d3d12_present_pacing.cpp)
    blackwall_enable_warnings(test_d3d12_present_pacing)
    target_link_libraries(test_d3d12_present_pacing PRIVATE d3d12_xs)
    set_tests_properties(test_d3d12_present_pacing PROPERTIES ENVIRONMENT "BLACKWALL_REAL_TITLE=1")
endif()
blackwall_add_test(test_d3d12_xs_abi tests/test_d3d12_xs_abi.cpp)
blackwall_enable_warnings(test_d3d12_xs_abi)
target_link_libraries(test_d3d12_xs_abi PRIVATE d3d12_xs XboxBvhBuilder)
# Issue #1198: the handle-path graphics state key over the complete
# fixed-function state.
blackwall_add_test(test_d3d12_pso_key tests/test_d3d12_pso_key.cpp)
blackwall_enable_warnings(test_d3d12_pso_key)
target_link_libraries(test_d3d12_pso_key PRIVATE d3d12_xs)
blackwall_add_test(test_d3d12_console_descriptor tests/test_d3d12_console_descriptor.cpp)
blackwall_enable_warnings(test_d3d12_console_descriptor)
target_link_libraries(test_d3d12_console_descriptor PRIVATE d3d12_xs)
blackwall_add_test(test_d3d12_bindless_root_sig tests/test_d3d12_bindless_root_sig.cpp)
blackwall_enable_warnings(test_d3d12_bindless_root_sig)
target_link_libraries(test_d3d12_bindless_root_sig PRIVATE d3d12_xs)
# D1: the per-submission sync of a buffer's shadow and the readback that follows
# it. The unit half plans the ranges one submission copies; the live half drives
# the guest COM path on WARP, so a dispatch reads what the CPU wrote through the
# shadow and the CPU reads the shader's output back.
blackwall_add_test(test_d3d12_shadow_draw_sync tests/test_d3d12_shadow_draw_sync.cpp)
blackwall_enable_warnings(test_d3d12_shadow_draw_sync)
target_link_libraries(test_d3d12_shadow_draw_sync PRIVATE d3d12_xs)
blackwall_add_test(test_d3d12_spill_arena tests/test_d3d12_spill_arena.cpp)
blackwall_enable_warnings(test_d3d12_spill_arena)
target_link_libraries(test_d3d12_spill_arena PRIVATE d3d12_xs)
# D2: placed and tiled texture coherence. The unit half resolves a dirty byte
# range to subresources, rows and 4 KB blocks and checks the detile/retile round
# trip; the live half detiles the console's texture memory into a host texture on
# WARP, samples it, reads it back retiled, and drives a reserved resource's tile
# mappings.
blackwall_add_test(test_d3d12_tiled_texture_sync tests/test_d3d12_tiled_texture_sync.cpp)
blackwall_enable_warnings(test_d3d12_tiled_texture_sync)
target_link_libraries(test_d3d12_tiled_texture_sync PRIVATE d3d12_xs)
# F10: asynchronous submission, the GPU-side dirty-page diff and the automatic
# UAV writeback. The first half runs a background submission queue and checks the
# jobs run in the order they were handed over and that a caller's ticket only
# completes once its job has; the second half plans the diff pass and runs it on a
# live device, so a buffer written through a compute dispatch reports exactly the
# pages that changed; the third half drives the writeback tracker's elision. The
# deferred command-list translation pool (issue #648) runs device-free in the
# same target: a synthetic list translated on the workers records the same
# commands in the same order as inline translation, a non-deferrable call is a
# barrier, a refused or failed call falls back inline and counts, and the switch
# off leaves the inline path unchanged.
blackwall_add_test(test_d3d12_async_submit tests/test_d3d12_async_submit.cpp)
blackwall_enable_warnings(test_d3d12_async_submit)
# F81: dependency-closed submission splitting, sliced GPU fence waits with
# early device-removed detection, and the idle driver-cache working-set
# trimmer. All three are planned device-free, so the tests drive the pure
# logic - the splitter's plan over synthetic per-list dependency summaries,
# the sliced wait's schedule over a fake fence, the trimmer's plan and pass
# over a synthetic view table - and the two live paths (the queue's group
# execution and the worker's MEM_RESET walk) are wired in the shim and the
# runtime on top of what these tests pin down.
blackwall_add_test(test_f81_submission_split tests/test_f81_submission_split.cpp)
blackwall_enable_warnings(test_f81_submission_split)
blackwall_add_test(test_f81_fence_wait tests/test_f81_fence_wait.cpp)
blackwall_enable_warnings(test_f81_fence_wait)
blackwall_add_test(test_f81_driver_cache_trim tests/test_f81_driver_cache_trim.cpp)
blackwall_enable_warnings(test_f81_driver_cache_trim)
# D3: the GPU compute clamping of indirect arguments. The unit half builds the
# plan of a pass from a command signature's own arguments and refuses every
# record shape a clamp would get wrong; the live half drives the clamping program
# - validated by dxil.dll - against a record set a compute shader wrote into a
# heap the CPU cannot map, on WARP and on the discrete adapter. The pass itself
# is a header the shim builds with the rest of its sources, and the test builds it
# too so it can drive the same dispatch, so `src/shims` is on its include path.
blackwall_add_test(test_d3d12_gpu_indirect_clamp tests/test_d3d12_gpu_indirect_clamp.cpp)
blackwall_enable_warnings(test_d3d12_gpu_indirect_clamp)
target_link_libraries(test_d3d12_gpu_indirect_clamp PRIVATE d3d12_xs)
target_include_directories(test_d3d12_gpu_indirect_clamp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shims
)
# C3: the lifted DXIL disk cache and the D3D12 pipeline library the PSO disk
# cache is built on. The first half mutates a real cache entry - payload, header,
# version, truncation and an appended byte - and requires each to be refused and
# healed, then tampers validly to show a warm read never reaches the translator.
# The second half drives a live library on WARP and on the discrete adapter: two
# pipelines stored, the library serialized to a file, a second device reloading it
# and executing both without a compile, and a corrupt, truncated and bare blob
# each leaving a working empty library.
blackwall_add_test(test_d3d12_pipeline_library tests/test_d3d12_pipeline_library.cpp)
blackwall_enable_warnings(test_d3d12_pipeline_library)
target_link_libraries(test_d3d12_pipeline_library PRIVATE d3d12_xs)
# i314: the VS-PS linkage repair. The rules are decided over synthetic DXBC
# containers without a device; the live half compiles an unlinked vertex and
# pixel stage, requires the host to refuse the pair and accept the repaired
# one, and drives the guest creation path, all on WARP.
blackwall_add_test(test_d3d12_xs_linkage tests/test_d3d12_xs_linkage.cpp)
blackwall_enable_warnings(test_d3d12_xs_linkage)
target_link_libraries(test_d3d12_xs_linkage PRIVATE d3d12_xs)
# i316: the pipeline-cache record shapes the boot's refused class carries - the
# NULL-export pixel stages, the input-signature blob's walk-end size word, the
# kind rows that name their binding by class, and the lead structure blobs the
# shim skips and counts. Part A decodes without a device; part B answers a
# record with a state on WARP.
blackwall_add_test(test_d3d12_xs_cache_decoder tests/test_d3d12_xs_cache_decoder.cpp)
blackwall_enable_warnings(test_d3d12_xs_cache_decoder)
target_link_libraries(test_d3d12_xs_cache_decoder PRIVATE d3d12_xs)
# i342: the descriptor coverage of the signature a cache-desc record's state is
# built under - what the lift's declared spans are, whether the signature binds
# them, and the coverage repair that answers the under-bind.
blackwall_add_test(test_pso_signature_coverage tests/test_pso_signature_coverage.cpp)
blackwall_enable_warnings(test_pso_signature_coverage)
target_link_libraries(test_pso_signature_coverage PRIVATE blackwall_core)
blackwall_add_test(test_title_bringup_tdr tests/test_title_bringup_tdr.cpp)
blackwall_enable_warnings(test_title_bringup_tdr)
target_link_libraries(test_title_bringup_tdr PRIVATE d3d12_xs)
# i378: the DXIL pass-through decision as a three-state switch
# (BLACKWALL_DXIL_PASSTHROUGH, auto/on/off) resolved from the active
# adapter's vendor class. The policy and the outcome classification are pure
# functions in dxil_validator.h, so the whole table runs without a device.
blackwall_add_test(test_i378_dxil_passthrough tests/test_i378_dxil_passthrough.cpp)
blackwall_enable_warnings(test_i378_dxil_passthrough)
# i530: the host device class (vendor, conservative RDNA 2 generation class,
# maximum wave lanes) resolved once at device creation, the translator
# defaults it gates (host wave emulation, pixel lane form, class tag) and the
# lift key that folds them. The facts resolvers and the derivation are pure
# functions, so the whole table runs without a device.
blackwall_add_test(test_i530_device_class_defaults tests/test_i530_device_class_defaults.cpp)
blackwall_enable_warnings(test_i530_device_class_defaults)
# i532: the warm pipeline manifest (build from Blackwall's own cache files, verify
# without deleting, ownership guard) and the cache classification of every runner
# switch, kept in sync with docs/ENV_SWITCHES.md. Device-free.
blackwall_add_test(test_i532_warm_manifest tests/test_i532_warm_manifest.cpp)
blackwall_enable_warnings(test_i532_warm_manifest)
# i564: unlowered RDNA2 forms surfaced on ShaderTranslationResult and the
# BLACKWALL_UNSUPPORTED_OPCODE_POLICY switch. Device-free; the dxil.dll
# validation half skips when the validator is absent, as the cpu rule allows.
blackwall_add_test(test_i564_unsupported_opcode_policy tests/test_i564_unsupported_opcode_policy.cpp)
blackwall_enable_warnings(test_i564_unsupported_opcode_policy)
# i644: the RDNA 2 driver hazard gates - the switch and its lift key fold, the
# compare-list separation plan at the shim's execute call, the pixel discard
# unification, the AMD-only repeated-count test fold and the wave-lane read
# mask rule. Device-free; the dxil.dll validation half skips when the validator
# is absent, as the cpu rule allows.
blackwall_add_test(test_i644_hazard_gates tests/test_i644_hazard_gates.cpp)
blackwall_enable_warnings(test_i644_hazard_gates)
# i584: the warm cache coverage report (schema blackwall.warm-cache-coverage/1),
# computed from a verified warm manifest: recorded/hit/miss/corrupt states, blob
# bytes and coverage pct, tolerating missing or corrupt blobs without aborting.
blackwall_add_test(test_warm_cache_coverage tests/test_warm_cache_coverage.cpp)
blackwall_enable_warnings(test_warm_cache_coverage)
set_tests_properties(test_warm_cache_coverage PROPERTIES LABELS "win32;cpu")
# i401: what a barrier is allowed to drain. The stage scope of a full drain, the
# scoping of a drain to the resources a list holds, the coalescing of adjacent
# transitions, and the tracking of a depth texture apart from its colour copy are
# all decisions over plain values, so the whole layer runs without a device.
blackwall_add_test(test_i401_barrier_scope tests/test_i401_barrier_scope.cpp)
blackwall_enable_warnings(test_i401_barrier_scope)
# i345: the GPU state shadow and the bounded fast-clear/compression resolve
# transition table. Both are decisions over plain values and keyed surfaces, so
# the whole layer runs without a device: dirty state groups, deduplicated state
# writes, every state and consumer pair of the table, per-surface tracking, and
# every clear/use sequence up to length five.
blackwall_add_test(test_i345_gpu_state_shadow tests/test_i345_gpu_state_shadow.cpp)
blackwall_enable_warnings(test_i345_gpu_state_shadow)
# i443: the render-path wiring of the state shadow and the resolve transition
# table, behind the off-by-default BLACKWALL_GPU_STATE_SHADOW switch. The
# decision layer needs no device and neither does its wiring: the switch table,
# the state-write and resolve decisions, the reset and invalidate path, the
# before/after host-call measurement of a representative sequence and the
# translated Vulkan frame all run without one.
blackwall_add_test(test_i443_state_shadow_wiring tests/test_i443_state_shadow_wiring.cpp)
blackwall_enable_warnings(test_i443_state_shadow_wiring)
# i402: direct root-signature binding promotion, the exact same-list pending
# write overlap check, and the bounded cross-list constant buffer pool. Every
# layer is a decision over plain values, so the whole set runs without a device.
blackwall_add_test(test_i402_root_binding tests/test_i402_root_binding.cpp)
blackwall_enable_warnings(test_i402_root_binding)
# Issue #406: the detile scratch arena pool (16 MiB arenas, VRAM-aware burst
# cap, wave batching and idle trimming), the 4-level VRAM pressure ladder with
# the idle spare heap release, the in-place update fallback retention, the
# stream pager's bounded LIFO warm pool and refusal yield, and the mip dedup
# shared/exclusive lookup with bounded compaction slices. All decisions over
# plain values, so the whole layer runs without a device.
blackwall_add_test(test_i406_texture_pressure tests/test_i406_texture_pressure.cpp)
blackwall_enable_warnings(test_i406_texture_pressure)
# Issue #451: the texture streaming / detile wiring of the #406 decision layer
# behind the off-by-default BLACKWALL_TEXTURE_STREAM_PRESSURE switch: the pooled
# 16 MiB detile arenas, the pressure ladder on the budget path, the in-place
# update guard, the stream pager and the locked mip dedup copy-out. Every
# decision is a plain value, so the target runs without a device.
blackwall_add_test(test_i451_texture_pressure_wiring tests/test_i451_texture_pressure_wiring.cpp)
blackwall_enable_warnings(test_i451_texture_pressure_wiring)
# Issue #524: heartbeat-bounded residency waits with device-removal checks and
# a named timeout, the heartbeat time-to-shed signal, idle caps per residency
# object and out-of-lock shedding, all behind BLACKWALL_RESIDENCY_HEARTBEAT.
blackwall_add_test(test_i524_residency_heartbeat tests/test_i524_residency_heartbeat.cpp)
blackwall_enable_warnings(test_i524_residency_heartbeat)
# Issue #580: the commit-headroom valve and long-session memory smoother - the
# pure trim policy, victim ordering, repeat trim stability, the counters and
# one-line trim log, and the texture wiring's staging-pool trim. Device-free.
blackwall_add_test(test_i580_commit_valve tests/test_i580_commit_valve.cpp)
blackwall_enable_warnings(test_i580_commit_valve)
set_tests_properties(test_i580_commit_valve PROPERTIES LABELS "win32;cpu")
# #752: the spare-heap trimmer value type and its periodic tick hook. Drives
# the four real device-free pools with a fake clock and fake usage reading, no
# device and no host API behind any of it, so it joins the cpu lane.
blackwall_add_test(test_i752_spare_heap_trim tests/test_i752_spare_heap_trim.cpp)
blackwall_enable_warnings(test_i752_spare_heap_trim)
set_tests_properties(test_i752_spare_heap_trim PROPERTIES LABELS "win32;cpu")
# Issue #927: the VRAM slab pool's spare-heap probe, its bounded Trim and the
# counted device-lifetime registration. Device-free, so it joins the cpu lane.
blackwall_add_test(test_spare_heap_trim tests/test_spare_heap_trim.cpp)
blackwall_enable_warnings(test_spare_heap_trim)
set_tests_properties(test_spare_heap_trim PROPERTIES LABELS "win32;cpu")
# Issue #751: the ray tracing unbuilt-structure policy, its build generation
# record, its switch, its counters, its one-time log line and the empty, valid
# root a dropped call answers. Value types and the shared record only, so no
# device and no host API: it joins the cpu lane.
blackwall_add_test(test_i751_rt_unbuilt_policy tests/test_i751_rt_unbuilt_policy.cpp)
blackwall_enable_warnings(test_i751_rt_unbuilt_policy)
set_tests_properties(test_i751_rt_unbuilt_policy PROPERTIES LABELS "win32;cpu")
# Issue #582: memory budget metrics, the generic VRAM-band budgets and the
# long-run growth check. Pure math and report serialization, device-free.
blackwall_add_test(test_memory_budget tests/test_memory_budget.cpp)
blackwall_enable_warnings(test_memory_budget)
set_tests_properties(test_memory_budget PROPERTIES LABELS "win32;cpu")
# Issue #754: the opt-in shared-memory spill guard consulted before a new
# committed block in the texture pool and a new slab in the VRAM slab pool,
# with the hold, refusal, release and stats-line paths. Device-free.
blackwall_add_test(test_i754_memory_shared_spill_guard tests/test_i754_memory_shared_spill_guard.cpp)
blackwall_enable_warnings(test_i754_memory_shared_spill_guard)
set_tests_properties(test_i754_memory_shared_spill_guard PROPERTIES LABELS "win32;cpu")
# Issue #1204: the low-RAM host class keyed on measured host physical RAM, its
# auto/on/off switch, the derived idle release window, trim arming and held
# pipeline state byte ceiling, and the pipeline book's counted refusals above
# the ceiling. Device-free, so it joins the cpu lane.
blackwall_add_test(test_low_ram_class tests/test_low_ram_class.cpp)
blackwall_enable_warnings(test_low_ram_class)
set_tests_properties(test_low_ram_class PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_d3d12x_translate tests/test_d3d12x_translate.cpp)
blackwall_enable_warnings(test_d3d12x_translate)
# F71: the retained pipeline descriptor store and the derived-state plan,
# proven without a device.
blackwall_add_test(test_d3d12x_pso_store tests/test_d3d12x_pso_store.cpp)
blackwall_enable_warnings(test_d3d12x_pso_store)
# F8: the console's extended device and command-list slots. The rules are decided
# in `src/gpu/d3d12x_translate.cpp` and checked without a device in the test
# above; this one drives the guest COM path with the switch on, so a derived
# pipeline state, a sample-mask override, a rectangle list and a bottom-of-pipe
# write and wait are all seen by a real host device.
blackwall_add_test(test_d3d12x_extended_slots tests/test_d3d12x_extended_slots.cpp)
blackwall_enable_warnings(test_d3d12x_extended_slots)
target_link_libraries(test_d3d12x_extended_slots PRIVATE d3d12_xs)
add_dependencies(test_d3d12x_extended_slots xgameruntime)
# Issue #635: the written slot map of the device and command-list proxy
# vtables, validated against the tables the shim built and the newly filled
# slots dispatched with no host object. Device-free, so it joins the cpu lane.
blackwall_add_test(test_d3d12x_vtable_slot_map tests/test_d3d12x_vtable_slot_map.cpp)
target_link_libraries(test_d3d12x_vtable_slot_map PRIVATE d3d12_xs)
blackwall_enable_warnings(test_d3d12x_vtable_slot_map)
set_tests_properties(test_d3d12x_vtable_slot_map PROPERTIES LABELS "win32;cpu")
# i378: the pooled graphics PSO path compiles each unique state once. The pool
# is armed and the N7 ceiling off, and the guarded-compile count must stay at
# one per unique state: a second compile means the path behind the pool built
# the state again and left the pooled one unreleased.
blackwall_add_test(test_d3d12_pso_pool_once tests/test_d3d12_pso_pool_once.cpp)
blackwall_enable_warnings(test_d3d12_pso_pool_once)
target_link_libraries(test_d3d12_pso_pool_once PRIVATE d3d12_xs)
# Issue #1016: a deferred graphics state is built from the shim's own copies of
# its geometry, hull, domain and cached-PSO payloads after the creation body's
# frame and the caller's stack storage are gone. Geometry and tessellation
# states, each with a real driver cached blob, defer with E_PENDING and adopt
# the worker's result on retry, with the debug layer silent.
blackwall_add_test(test_i1016_deferred_pso_payloads tests/test_i1016_deferred_pso_payloads.cpp)
blackwall_enable_warnings(test_i1016_deferred_pso_payloads)
target_link_libraries(test_i1016_deferred_pso_payloads PRIVATE d3d12_xs)
# The allocation-hook binding is read out of a mapped title image and bound
# through the xgameruntime shim, both of which this run builds first. The
# synthetic package the table is read out of is Windows-only, so the test is.
if(WIN32)
    blackwall_add_test(test_xmem_alloc_hooks tests/test_xmem_alloc_hooks.cpp)
    blackwall_enable_warnings(test_xmem_alloc_hooks)
    add_dependencies(test_xmem_alloc_hooks iat_probe rt_showcase xgameruntime)
endif()
# The N7 shader-heap ceiling and its test are warning-clean at the policy levels
# and are pinned to them here, as the N4 pair above is.
blackwall_add_test(test_shader_heap tests/test_shader_heap.cpp)
blackwall_enable_warnings(test_shader_heap)
# F57 (issue #204): the scoped shader-cache keys, the hot drawn-PSO record and
# the commit-headroom guard, each proven without a device.
blackwall_add_test(test_f57_scoped_cache_keys tests/test_f57_scoped_cache_keys.cpp)
blackwall_enable_warnings(test_f57_scoped_cache_keys)
blackwall_add_test(test_f57_drawn_pso_hotset tests/test_f57_drawn_pso_hotset.cpp)
blackwall_enable_warnings(test_f57_drawn_pso_hotset)
blackwall_add_test(test_f57_commit_headroom tests/test_f57_commit_headroom.cpp)
blackwall_enable_warnings(test_f57_commit_headroom)
# Issue #1219: the COM cache-record residency record - the created-state
# ceiling parser, creation and reuse counts, rollback and the cold-state sweep,
# each proven without a device.
blackwall_add_test(test_com_cache_record_residency tests/test_com_cache_record_residency.cpp)
blackwall_enable_warnings(test_com_cache_record_residency)
set_tests_properties(test_com_cache_record_residency PROPERTIES LABELS "win32;cpu")
# Issue #526: the low-4 GiB virtual cushion reserved before host D3D12 device
# creation. Device-free apart from the real host reservation check.
blackwall_add_test(test_low4g_cushion tests/test_low4g_cushion.cpp)
blackwall_enable_warnings(test_low4g_cushion)
blackwall_enable_warnings_for_source(src/runtime/low4g_cushion.cpp)
set_tests_properties(test_low4g_cushion PROPERTIES LABELS "win32;cpu")
# Issue #646: the console address space reservation table reserved at process
# entry on an in-process boot, proven over an injectable allocator.
blackwall_add_test(test_console_reservation_order tests/test_console_reservation_order.cpp)
blackwall_enable_warnings(test_console_reservation_order)
blackwall_enable_warnings_for_source(src/runtime/console_reservation.cpp)
set_tests_properties(test_console_reservation_order PROPERTIES LABELS "win32;cpu")
# Issue #621: the package drive letter collision, the reason classification, the
# letter picker, the named lines, the --require-drive refusal and its exit code,
# and a synthetic boot with the preferred letter occupied by a foreign volume.
blackwall_add_test(test_i621_package_drive tests/test_i621_package_drive.cpp)
blackwall_enable_warnings(test_i621_package_drive)
if(WIN32)
    add_dependencies(test_i621_package_drive default_boot_probe blackwall)
endif()
if(WIN32)
    # The same static core linked into a separate DLL and into the test
    # executable: reserve through the module, release through the runner copy,
    # and prove both sides see one process-wide cushion state.
    add_library(test_low4g_cushion_module SHARED tests/test_low4g_cushion_module.cpp)
    target_link_libraries(test_low4g_cushion_module PRIVATE blackwall_core)
    target_include_directories(test_low4g_cushion_module PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include)
    blackwall_enable_warnings(test_low4g_cushion_module)
    blackwall_add_test(test_low4g_cushion_split tests/test_low4g_cushion_split.cpp)
    target_link_libraries(test_low4g_cushion_split PRIVATE test_low4g_cushion_module)
    blackwall_enable_warnings(test_low4g_cushion_split)
    set_tests_properties(test_low4g_cushion_split PROPERTIES LABELS "win32;cpu")
endif()
blackwall_add_test(test_d3d12_descriptor_mirror tests/test_d3d12_descriptor_mirror.cpp)
blackwall_enable_warnings(test_d3d12_descriptor_mirror)
# Issue #531: the view-heap limit probe, the null-slot clamp of computed view
# indices and the limit field in the lift cache key.
blackwall_add_test(test_i531_view_heap_clamp tests/test_i531_view_heap_clamp.cpp)
blackwall_enable_warnings(test_i531_view_heap_clamp)
# Issue #585: translator-identity cache retirement, device ownership and the
# stale-entry sweep.
blackwall_add_test(test_i585_translator_cache_retirement tests/test_i585_translator_cache_retirement.cpp)
blackwall_enable_warnings(test_i585_translator_cache_retirement)
blackwall_add_test(test_d3d12_pipeline_worker_pool tests/test_d3d12_pipeline_worker_pool.cpp)
blackwall_enable_warnings(test_d3d12_pipeline_worker_pool)
# Issue #753: the faulted-pipeline store beside the warm manifest - the switch,
# the warm identity digest, the capped file with checksum and oldest eviction,
# refused torn and over-cap files, and the pool answering a faulted key bad
# without a compile on the next run instance.
blackwall_add_test(test_i753_pipeline_faulted_list tests/test_i753_pipeline_faulted_list.cpp)
blackwall_enable_warnings(test_i753_pipeline_faulted_list)
set_tests_properties(test_i753_pipeline_faulted_list PROPERTIES LABELS "win32;cpu")
# Issue #1173: the pooled compile fault boundary - a throwing or faulting
# compile callback answers its parked waiters with the bad status, is counted
# in the throw counter, marks its key bad at once and leaves the pool building
# the clean states. Device free, synthetic callbacks only.
blackwall_add_test(test_pipeline_pool tests/test_pipeline_pool.cpp)
blackwall_enable_warnings(test_pipeline_pool)
set_tests_properties(test_pipeline_pool PROPERTIES LABELS "win32;cpu")
# Issue #593: the per-frame compile wait budget and the free-memory gate for
# large compiles - the switch parsers, the pure memory gate, a budget expiry
# that defers a still-compiling state with the key's wait kept for the next
# frame, the deferral order, and the disabled default over a fake blocking sink.
blackwall_add_test(test_i593_pipeline_frame_gate tests/test_i593_pipeline_frame_gate.cpp)
blackwall_enable_warnings(test_i593_pipeline_frame_gate)
set_tests_properties(test_i593_pipeline_frame_gate PROPERTIES LABELS "win32;cpu")
# Issue #996: constant-specialized PSO twins with runtime assumption guards.
# The device-free half covers the assumption record, twin key, selection results
# and hit/fallback counters; the WARP half drives the guest COM dispatch path
# and checks twin selection, fallback on a changed root constant and the stats.
blackwall_add_test(test_pso_const_twins tests/test_pso_const_twins.cpp)
blackwall_enable_warnings(test_pso_const_twins)
set_tests_properties(test_pso_const_twins PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_pso_const_twins_warp tests/test_pso_const_twins_warp.cpp)
blackwall_enable_warnings(test_pso_const_twins_warp)
target_link_libraries(test_pso_const_twins_warp PRIVATE d3d12_xs)
set_tests_properties(test_pso_const_twins_warp PROPERTIES LABELS "win32;gpu")
# Issue #576: the recorded pipeline book is preloaded at device creation and the
# synthetic frame on WARP reuses the preloaded state with no duplicate lift and
# no second driver compile.
blackwall_add_test(test_pipeline_preload_warp tests/test_pipeline_preload_warp.cpp)
blackwall_enable_warnings(test_pipeline_preload_warp)
target_link_libraries(test_pipeline_preload_warp PRIVATE d3d12_xs)
# Issue #616: the bounded compile dispatcher - the switch, the named refusal, the
# slot handover and the late answer, over a fake blocking sink.
blackwall_add_test(test_i616_pipeline_compile_stall tests/test_i616_pipeline_compile_stall.cpp)
blackwall_enable_warnings(test_i616_pipeline_compile_stall)
set_tests_properties(test_i616_pipeline_compile_stall PROPERTIES LABELS "win32;cpu")
blackwall_enable_warnings_for_source(src/gpu/shader_heap.cpp)
blackwall_enable_warnings_for_source(src/gpu/descriptor_mirror.cpp)
blackwall_enable_warnings_for_source(src/gpu/pipeline_pool.cpp)
blackwall_enable_warnings_for_source(src/gpu/pipeline_stall.cpp)
blackwall_enable_warnings_for_source(src/gpu/pipeline_warmup.cpp)
blackwall_enable_warnings_for_source(src/gpu/warm_manifest.cpp)
blackwall_enable_warnings_for_source(src/gpu/commit_headroom.cpp)
blackwall_enable_warnings_for_source(src/gpu/drawn_pso_hotset.cpp)
blackwall_enable_warnings_for_source(src/gpu/pso_seh_guard.cpp)
blackwall_enable_warnings_for_source(src/gpu/pso_guard_policy.cpp)
blackwall_enable_warnings_for_source(src/gpu/device_class.cpp)
blackwall_enable_warnings_for_source(src/gpu/lift_cache.cpp)
# i345: the state shadow and resolve table are warning-clean on their own, so
# they opt into the strict flags even though blackwall_core as a whole does not.
blackwall_enable_warnings_for_source(src/gpu/gpu_state_shadow.cpp)
# i443: the wiring layer beside it is warning-clean on its own too.
blackwall_enable_warnings_for_source(src/gpu/state_shadow_wiring.cpp)
# i402: the root binding and constant buffer pool layer is warning-clean on its
# own, so it opts into the strict flags as well.
blackwall_enable_warnings_for_source(src/gpu/root_binding.cpp)
blackwall_add_test(test_rt_pipeline tests/test_rt_pipeline.cpp)
blackwall_enable_warnings(test_rt_pipeline)
target_link_libraries(test_rt_pipeline PRIVATE d3d12_xs)
# D4: the GPU-side geometry sanitization lives in a header the shim builds with
# the rest of the builder, and the test builds it too so it can drive the same
# dispatches against a live device. The shim's own source is compiled in as
# well, so the test can call `BwXboxBvhBuildSingle`, the entry that decides
# which form a geometry needs, instead of only the header's passes.
blackwall_add_test(test_dxr_gpu_sanitize tests/test_dxr_gpu_sanitize.cpp)
blackwall_enable_warnings(test_dxr_gpu_sanitize)
target_sources(test_dxr_gpu_sanitize PRIVATE src/shims/xbox_bvh_builder_shim.cpp)
target_include_directories(test_dxr_gpu_sanitize PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shims
)
# F67: the dedup cache and the scratch pool of the hardware DXR builder, as
# logic on its own and driven through the shim's own build entry against a
# live device (skipped where the device has no DXR, like D4's round trip).
blackwall_add_test(test_dxr_rt_cache tests/test_dxr_rt_cache.cpp)
blackwall_enable_warnings(test_dxr_rt_cache)
target_sources(test_dxr_rt_cache PRIVATE src/shims/xbox_bvh_builder_shim.cpp)
target_include_directories(test_dxr_rt_cache PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/shims
)
blackwall_add_test(test_vulkan_backend tests/test_vulkan_backend.cpp)
blackwall_enable_warnings(test_vulkan_backend)
target_link_libraries(test_vulkan_backend PRIVATE d3d12_xs)
set_tests_properties(test_vulkan_backend PROPERTIES LABELS "win32;gpu;vulkan")
# Issue #1003: the device-free synchronization2 feature/barrier/timeline rules.
blackwall_add_test(test_vulkan_sync2 tests/test_vulkan_sync2.cpp)
blackwall_enable_warnings(test_vulkan_sync2)
set_tests_properties(test_vulkan_sync2 PROPERTIES LABELS "win32;cpu;vulkan")
# Issue #1004: the device-free descriptor-buffer and push-descriptor rules.
blackwall_add_test(test_vulkan_descriptor_buffer tests/test_vulkan_descriptor_buffer.cpp)
blackwall_enable_warnings(test_vulkan_descriptor_buffer)
set_tests_properties(test_vulkan_descriptor_buffer PROPERTIES LABELS "win32;cpu;vulkan")
# Issue #1005: the device-free slab/ReBAR allocator, sparse virtual arena and
# trim decisions.
blackwall_add_test(test_vulkan_memory tests/test_vulkan_memory.cpp)
blackwall_enable_warnings(test_vulkan_memory)
set_tests_properties(test_vulkan_memory PROPERTIES LABELS "win32;cpu;vulkan")
# Issue #1006: the device-free HDR10 swapchain and present wait/timing rules.
blackwall_add_test(test_vulkan_present_ext tests/test_vulkan_present_ext.cpp)
blackwall_enable_warnings(test_vulkan_present_ext)
set_tests_properties(test_vulkan_present_ext PROPERTIES LABELS "win32;cpu;vulkan")
# F60, scope item 4: the extension quirk table. Pure table logic: no device,
# no loader, no Vulkan, so the same test runs wherever the library builds.
blackwall_add_test(test_vulkan_quirks tests/test_vulkan_quirks.cpp)
blackwall_enable_warnings(test_vulkan_quirks)
set_tests_properties(test_vulkan_quirks PROPERTIES LABELS "win32;cpu;vulkan")
# F60, scope item 3: the /dev/udmabuf guest-memory path. The plan and the
# budget are pure and run everywhere; the live memfd-plus-ioctl path compiles
# on Linux, where the CI job builds it.
blackwall_add_test(test_udmabuf tests/test_udmabuf.cpp)
blackwall_enable_warnings(test_udmabuf)
set_tests_properties(test_udmabuf PROPERTIES LABELS "win32;cpu;vulkan")
# F60, scope item 5: the descriptor-heap path's gate and heaps. Pure logic
# over the quirk table and the slot accounting: no device behind it.
blackwall_add_test(test_vulkan_descriptor_heap tests/test_vulkan_descriptor_heap.cpp)
blackwall_enable_warnings(test_vulkan_descriptor_heap)
set_tests_properties(test_vulkan_descriptor_heap PROPERTIES LABELS "win32;cpu;vulkan")
# The command bridge: the whole-list translation of a recorded frame (pure,
# always runs) and the same translated list on the host's own device (skipped
# when the host has no Vulkan).
blackwall_add_test(test_vulkan_bridge tests/test_vulkan_bridge.cpp)
blackwall_enable_warnings(test_vulkan_bridge)
set_tests_properties(test_vulkan_bridge PROPERTIES LABELS "win32;gpu;vulkan")
blackwall_add_test(test_mesh_shader_emulate tests/test_mesh_shader_emulate.cpp)
blackwall_enable_warnings(test_mesh_shader_emulate)
blackwall_add_test(test_frame_capture tests/test_frame_capture.cpp)
blackwall_enable_warnings(test_frame_capture)
# Issue #628: the live frame capture of the D3D12.X shim. The byte cap and the
# switch need no device; the live half drives two indexed triangles through the
# guest COM path on WARP and replays the capture against a reference frame.
blackwall_add_test(test_live_frame_capture tests/test_live_frame_capture.cpp)
blackwall_enable_warnings(test_live_frame_capture)
target_link_libraries(test_live_frame_capture PRIVATE d3d12_xs)
# Issue #625: the diagnostic HUD feed of the D3D12.X present path. The switch,
# cadence and coverage image cases need no device; the shim half presents three
# frames on a WARP synthetic device and reads the HUD state and stderr.
blackwall_add_test(test_diagnostic_hud_feed tests/test_diagnostic_hud_feed.cpp)
blackwall_enable_warnings(test_diagnostic_hud_feed)
target_link_libraries(test_diagnostic_hud_feed PRIVATE d3d12_xs)
# Issue #854: the synthetic golden frame corpus. Renders one clear and textured
# raster scene and one compute readback scene on the default software-raster
# (WARP) adapter, compares each against the committed manifest and PPM
# fixtures under tests/fixtures/golden, and reports the CTest skip line with
# exit code 77 on a host with no D3D12 adapter.
blackwall_add_test(test_golden_frame_corpus tests/test_golden_frame_corpus.cpp)
target_link_libraries(test_golden_frame_corpus PRIVATE d3d12_xs)
blackwall_enable_warnings(test_golden_frame_corpus)
blackwall_add_test(test_dstorage_xvd tests/test_dstorage_xvd.cpp)
blackwall_enable_warnings(test_dstorage_xvd)
target_link_libraries(test_dstorage_xvd PRIVATE dstorage)
# F37: the XVD container's own integrity surface, off the DirectStorage shim: a
# SHA-256 hash tree over the stored blocks checked block by block against the
# header's root hash, and the mutable logical-to-physical block table that
# ReadUserData / ReadUserDataStreamed remap through.
blackwall_add_test(test_xvd_container tests/test_xvd_container.cpp)
blackwall_enable_warnings(test_xvd_container)
blackwall_add_test(test_dstorage_streaming_pagefault tests/test_dstorage_streaming_pagefault.cpp)
blackwall_enable_warnings(test_dstorage_streaming_pagefault)
target_link_libraries(test_dstorage_streaming_pagefault PRIVATE dstorage)
# The byte-exact BCPack vectors: the test's clean-room rANS encoder codes the
# synthetic records against the format's own model tables, so the test builds
# against src/io.
blackwall_add_test(test_bcpack_rans_vectors tests/test_bcpack_rans_vectors.cpp)
blackwall_enable_warnings(test_bcpack_rans_vectors)
target_link_libraries(test_bcpack_rans_vectors PRIVATE dstorage)
target_include_directories(test_bcpack_rans_vectors PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/io
)
blackwall_add_test(test_xaudio2 tests/test_xaudio2.cpp)
blackwall_enable_warnings(test_xaudio2)
target_link_libraries(test_xaudio2 PRIVATE xaudio2_9)
blackwall_add_test(test_xaudio2_guest tests/test_xaudio2_guest.cpp)
blackwall_enable_warnings(test_xaudio2_guest)
target_link_libraries(test_xaudio2_guest PRIVATE xaudio2_9)
blackwall_add_test(test_xaudio2_effects tests/test_xaudio2_effects.cpp)
blackwall_enable_warnings(test_xaudio2_effects)
target_link_libraries(test_xaudio2_effects PRIVATE xaudio2_9)
# Issue #641: WAVE_FORMAT_EXTENSIBLE on the flat XAudio2 exports. The shim is
# device-free and deterministic, so the target is audited to the cpu lane.
blackwall_add_test(test_xaudio2_extensible tests/test_xaudio2_extensible.cpp)
blackwall_enable_warnings(test_xaudio2_extensible)
target_link_libraries(test_xaudio2_extensible PRIVATE xaudio2_9)
set_tests_properties(test_xaudio2_extensible PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_bink2_bitstream tests/test_bink2_bitstream.cpp)
blackwall_enable_warnings(test_bink2_bitstream)
target_link_libraries(test_bink2_bitstream PRIVATE Bink2Scarlett)
if(WIN32)
    # The routing check in this test maps the synthetic bink_imports title with
    # import routing on, so it needs the loader and the title's own import table.
    target_link_libraries(test_bink2_bitstream PRIVATE blackwall_core)
    add_dependencies(test_bink2_bitstream bink_imports)
endif()
blackwall_add_test(test_dstorage_guest tests/test_dstorage_guest.cpp)
blackwall_enable_warnings(test_dstorage_guest)
target_link_libraries(test_dstorage_guest PRIVATE xcrdapi blackwall_core)
blackwall_add_test(test_gameinput tests/test_gameinput.cpp)
blackwall_enable_warnings(test_gameinput)
target_link_libraries(test_gameinput PRIVATE GameInput)
blackwall_add_test(test_gameinput_hid tests/test_gameinput_hid.cpp)
blackwall_enable_warnings(test_gameinput_hid)
target_link_libraries(test_gameinput_hid PRIVATE GameInput)
blackwall_add_test(test_gameinput_haptics tests/test_gameinput_haptics.cpp)
blackwall_enable_warnings(test_gameinput_haptics)
target_link_libraries(test_gameinput_haptics PRIVATE GameInput)
# Issue #632: the reading getters, the raw HID report snapshot and the device
# vtable answers. Device-free: pure synthetic reports through the COM vtable.
blackwall_add_test(test_gameinput_readings tests/test_gameinput_readings.cpp)
target_link_libraries(test_gameinput_readings PRIVATE GameInput)
blackwall_enable_warnings(test_gameinput_readings)
set_tests_properties(test_gameinput_readings PROPERTIES LABELS "win32;cpu")
# Issue #620: the input evidence record, its GameInput shim counters and the
# `blackwall.input-evidence/1` document the playability verifier's
# `input_present` criterion reads.
blackwall_add_test(test_input_evidence tests/test_input_evidence.cpp)
target_link_libraries(test_input_evidence PRIVATE GameInput)
blackwall_enable_warnings(test_input_evidence)
set_tests_properties(test_input_evidence PROPERTIES LABELS "win32;cpu")
blackwall_add_test(test_xapu_opus tests/test_xapu_opus.cpp)
blackwall_enable_warnings(test_xapu_opus)
target_link_libraries(test_xapu_opus PRIVATE xapu)

# F61: the ABI struct layout contract suite, the rate-stretch controller and
# the diagnostic stdio tool, each pinned to the warning policy like the rest.
blackwall_add_test(test_abi_contracts tests/test_abi_contracts.cpp)
target_link_libraries(test_abi_contracts PRIVATE xaudio2_9)
blackwall_enable_warnings(test_abi_contracts)
blackwall_add_test(test_rate_stretcher tests/test_rate_stretcher.cpp)
blackwall_enable_warnings(test_rate_stretcher)
blackwall_add_test(test_diag_mcp tests/test_diag_mcp.cpp)
blackwall_enable_warnings(test_diag_mcp)
# Issue #425: the bounded memory and coherence hotspot profiler: dirty-page
# ranking, per-frame shadow copy volume and lock/syscall stall samples, with
# the two instrumented paths driven directly. No device and no boot behind it.
blackwall_add_test(test_memory_hotspots tests/test_memory_hotspots.cpp)
blackwall_enable_warnings(test_memory_hotspots)
# Issue #422: the diagnose report's aggregation and formatting, driven from
# recorded forensics blocks. No boot, no device and no guest: the log text the
# test feeds is the same text the tracer writes.
blackwall_add_test(test_diagnose_report tests/test_diagnose_report.cpp)
blackwall_enable_warnings(test_diagnose_report)
# Issue #424: the matrix command's configuration planning and result diffing,
# driven from recorded child output. No boot, no device and no guest: the log
# text the test feeds is the same text the runner and its shims write.
blackwall_add_test(test_matrix_report tests/test_matrix_report.cpp)
blackwall_enable_warnings(test_matrix_report)
# Issue #423: the stub and COM slot impact counter's aggregation, ranking and
# summary text, plus its crash-report hand-off. Pure logic, no boot and no
# device.
blackwall_add_test(test_impact_counter tests/test_impact_counter.cpp)
blackwall_enable_warnings(test_impact_counter)
# The range decoder and the spectral synthesis are compiled into the test as well
# as into the shim: the test drives the decoder's own classes (the encoder that
# pins the arithmetic down lives in the test), which a DLL does not export.
target_sources(test_xapu_opus PRIVATE src/shims/opus_celt.cpp src/shims/opus_celt_tables.cpp
                                     src/shims/opus_range.cpp)
blackwall_add_test(test_chad_convolve tests/test_chad_convolve.cpp)
blackwall_enable_warnings(test_chad_convolve)
target_link_libraries(test_chad_convolve PRIVATE chad)
blackwall_add_test(test_acphal_heap tests/test_acphal_heap.cpp)
blackwall_enable_warnings(test_acphal_heap)
target_link_libraries(test_acphal_heap PRIVATE AcpHal)

# Issue #408: the atomic persistence retry, the periodic memory telemetry
# format, the exclusive-fullscreen recovery classifier, and the AVX2 XMA2
# stages checked bit-for-bit against the scalar reference. The decoder is
# compiled into the test as well as the audio DLLs so the test can drive the
# dispatch override directly.
blackwall_add_test(test_i408_hardening tests/test_i408_hardening.cpp)
target_sources(test_i408_hardening PRIVATE src/shims/xma2_decoder.cpp src/shims/xma2_avx2.cpp)
blackwall_enable_warnings(test_i408_hardening)

blackwall_add_test(test_shader_pipeline tests/test_shader_pipeline.cpp)
blackwall_enable_warnings(test_shader_pipeline)
target_link_libraries(test_shader_pipeline PRIVATE d3d12_xs)
blackwall_add_test(test_rdna2_cfg tests/test_rdna2_cfg.cpp)
blackwall_enable_warnings(test_rdna2_cfg)
# Issue #1007: RDNA2 structured IR to SPIR-V 1.5 emitter tests. Device-free
# structural checks plus a live VulkanBackend compute dispatch and readback.
blackwall_add_test(test_rdna2_spirv tests/test_rdna2_spirv.cpp)
blackwall_enable_warnings(test_rdna2_spirv)
set_tests_properties(test_rdna2_spirv PROPERTIES LABELS "win32;gpu;vulkan")
blackwall_add_test(test_rdna2_cpu_smoke tests/test_rdna2_cpu_smoke.cpp)
blackwall_enable_warnings(test_rdna2_cpu_smoke)
blackwall_add_test(test_rdna2_waterfall tests/test_rdna2_waterfall.cpp)
blackwall_enable_warnings(test_rdna2_waterfall)
blackwall_add_test(test_rdna2_wave64_dpp tests/test_rdna2_wave64_dpp.cpp)
blackwall_enable_warnings(test_rdna2_wave64_dpp)
blackwall_add_test(test_rdna2_paired_wave64 tests/test_rdna2_paired_wave64.cpp)
blackwall_enable_warnings(test_rdna2_paired_wave64)
blackwall_add_test(test_rdna2_i64_tail tests/test_rdna2_i64_tail.cpp)
blackwall_enable_warnings(test_rdna2_i64_tail)
blackwall_add_test(test_i351_dxil_refusals tests/test_i351_dxil_refusals.cpp)
blackwall_enable_warnings(test_i351_dxil_refusals)
blackwall_add_test(test_i356_offline_validation tests/test_i356_offline_validation.cpp)
blackwall_enable_warnings(test_i356_offline_validation)
# #347: table-driven structural validators for DXIL bitcode/metadata tables and
# the DXBC plus pipeline-cache record blocks. Pure data walks: no device, no
# validator and no host API behind them.
blackwall_add_test(test_i347_structural_validators tests/test_i347_structural_validators.cpp)
blackwall_enable_warnings(test_i347_structural_validators)
blackwall_enable_warnings_for_source(src/gpu/structural_validators.cpp)
# #622: the structural validators run ahead of the driver pipeline compile on
# translated modules, DXBC containers entering the translator and the
# pipeline-cache record decoders, under BLACKWALL_STRUCTURAL_POLICY
# (diagnose by default, reject refuses with StatusCode::ShaderError). Pure data
# walks: no device and no dxil.dll required behind the checks.
blackwall_add_test(test_i622_structural_validators_policy tests/test_i622_structural_validators_policy.cpp)
blackwall_enable_warnings(test_i622_structural_validators_policy)
blackwall_add_test(test_i355_declared_by_use tests/test_i355_declared_by_use.cpp)
blackwall_enable_warnings(test_i355_declared_by_use)
# #403: early depth recovery, s_buffer_load coalescing, failed-translation
# state reset, memory-safe cache writes and explicit validator teardown.
blackwall_add_test(test_i403_lifter_hardening tests/test_i403_lifter_hardening.cpp)
blackwall_enable_warnings(test_i403_lifter_hardening)
blackwall_add_test(test_rdna2_alu_parity tests/test_rdna2_alu_parity.cpp)
blackwall_add_test(test_rdna2_f41_final tests/test_rdna2_f41_final.cpp)
blackwall_enable_warnings(test_rdna2_f41_final)
# F40 (#170): the group-shared forms F41 left at the fallback - the wrapping
# counter, the wave counters and the six device-scope GDS semaphores - beside a
# regression check for the 64-bit and `_src2` families.
blackwall_add_test(test_rdna2_lds_tail tests/test_rdna2_lds_tail.cpp)
blackwall_enable_warnings(test_rdna2_lds_tail)
# #344: the encoding-family coverage record. `tools/isa_coverage_manifest.txt`
# is the single source of truth for what the decoder models and what it
# deliberately does not; this test holds it against the compiled opcode tables
# and pins the SDWA, DPP, MIMG+NSA, `s_atc_probe*`, BVH and tail-dword rules.
blackwall_add_test(test_rdna2_isa_coverage tests/test_rdna2_isa_coverage.cpp)
blackwall_enable_warnings(test_rdna2_isa_coverage)

# F65 (#211): the Intel Arc compatibility - the Xe-HPG and Xe2 PCI-ID
# classifier, the LDS wave fences a lifted compute program emits when the
# adapter asks for them, and the descriptor-heap ceiling with the guarded
# optional shader features.
blackwall_add_test(test_f65_intel_arc tests/test_f65_intel_arc.cpp)
blackwall_enable_warnings(test_f65_intel_arc)
blackwall_enable_warnings(test_rdna2_alu_parity)
blackwall_add_test(test_rdna2_f64_softops tests/test_rdna2_f64_softops.cpp)
blackwall_enable_warnings(test_rdna2_f64_softops)
blackwall_add_test(test_rdna2_dxil_opt_mesh tests/test_rdna2_dxil_opt_mesh.cpp)
target_sources(test_rdna2_dxil_opt_mesh PRIVATE tests/rdna2_soft_oracle.cpp)
blackwall_enable_warnings(test_rdna2_dxil_opt_mesh)
blackwall_add_test(test_rdna2_as_mesh_flat tests/test_rdna2_as_mesh_flat.cpp)
blackwall_enable_warnings(test_rdna2_as_mesh_flat)
blackwall_add_test(test_rdna2_stages tests/test_rdna2_stages.cpp)
blackwall_enable_warnings(test_rdna2_stages)
blackwall_add_test(test_rdna2_bdd_wave tests/test_rdna2_bdd_wave.cpp)
blackwall_enable_warnings(test_rdna2_bdd_wave)
# Issue #1157: a pixel program whose bounded loop exits on a wave reduction
# emits a helper-lane-private reduction for the quad helper lanes outside the
# active mask, and reports its count in LiftReport and the loop report line.
blackwall_add_test(test_rdna2_helper_lane_loop tests/test_rdna2_helper_lane_loop.cpp)
blackwall_enable_warnings(test_rdna2_helper_lane_loop)
# F64: the host-GPU execution conformance runner. The lift half runs on any
# host; the live half dispatches each case on the discrete adapter and on WARP
# and compares the UAV the dispatch leaves against the CPU reference.
blackwall_add_test(test_rdna2_gpu_conformance tests/test_rdna2_gpu_conformance.cpp)
# Issue #573: the device-free half of the conformance runner also runs the two
# fixed cases on the software RDNA2 reference oracle, so the active-lane masks
# the saveexec predicate leaves are pinned without an adapter.
target_sources(test_rdna2_gpu_conformance PRIVATE tests/rdna2_soft_oracle.cpp)
blackwall_enable_warnings(test_rdna2_gpu_conformance)
# Issue #565: the WARP software adapter compiles a wave-free lifted compute
# container (CreateComputePipelineState, debug layer clean and dxil.dll
# validated) and refuses a module that declares 32-lane waves on a 4-lane
# adapter with the diagnosed message.
blackwall_add_test(test_warp_shader_compile tests/test_warp_shader_compile.cpp)
blackwall_enable_warnings(test_warp_shader_compile)
# Issue #857: device-free unit test for the conformance findings baseline,
# triage and the checked-in finding fixtures. Needs no adapter and no dxil.dll.
blackwall_add_test(test_conformance_triage tests/test_conformance_triage.cpp)
blackwall_enable_warnings(test_conformance_triage)
set_tests_properties(test_conformance_triage PROPERTIES LABELS "win32;cpu")
# Issue #592: device-free check of the six driver-miscompile DXIL shapes and
# their CPU references. dxil.dll validates each shape when the host has it.
blackwall_add_test(test_conformance_shapes tests/test_conformance_shapes.cpp)
blackwall_enable_warnings(test_conformance_shapes)
set_tests_properties(test_conformance_shapes PROPERTIES LABELS "win32;cpu")
# Issue #572: device-free test for the two atomics conformance reference rules
# and the single global UAV binding both lowered kernels carry. It pins the
# rules to hand-computed answers, lifts both programs, checks one binding each,
# and validates both containers when dxil.dll is present; it passes without
# dxil.dll and without any adapter.
blackwall_add_test(test_rdna2_atomics_ref tests/test_rdna2_atomics_ref.cpp)
blackwall_enable_warnings(test_rdna2_atomics_ref)
set_tests_properties(test_rdna2_atomics_ref PROPERTIES LABELS "win32;cpu")

# #346: the software RDNA2 compute reference oracle. The clean-room step
# executor lives in tests/rdna2_soft_oracle.cpp; this target checks its answers
# against hand-computed references and, when dxil.dll and an adapter are
# present, dispatches the lifted module of the same kernels (WARP first, then
# the hardware adapter) and compares the buffers.
blackwall_add_test(test_rdna2_ref_oracle tests/test_rdna2_ref_oracle.cpp)
target_sources(test_rdna2_ref_oracle PRIVATE tests/rdna2_soft_oracle.cpp)
blackwall_enable_warnings(test_rdna2_ref_oracle)
blackwall_add_test(test_shader_cpu_units tests/test_shader_cpu_units.cpp)
blackwall_enable_warnings(test_shader_cpu_units)
# Rule for the "cpu" label: a labelled target runs and passes with no GPU, no
# WARP device requirement and no dxil.dll, and is deterministic. A target that
# hard-requires dxil.dll stays unlabelled, even when it is otherwise CPU-only.
set_tests_properties(test_rdna2_cpu_smoke test_rdna2_isa_coverage test_rdna2_cfg test_pe_loader test_shader_cpu_units test_guest_cpu_topology test_x64_prologue_relocator PROPERTIES LABELS "win32;cpu")
# Issue #550: the deterministic pure-CPU shader, IR and validation targets.
# Each one was audited against its source: it creates no D3D12 device, asks no
# WARP and touches no host adapter. Where dxil.dll is consulted the test skips
# the validator-only checks when it is absent, as test_rdna2_cfg above does;
# targets that fail without dxil.dll, or that create a host device, stay
# unlabelled.
# Issue #566: the XGameSave persistence test touches only the filesystem, so it
# carries the cpu label as well.
set_tests_properties(test_xgamesave_persistence test_save_roots test_save_journal PROPERTIES LABELS "win32;cpu")
set_tests_properties(
    test_dxil_lifted_dump
    test_pso_signature_coverage
    test_i378_dxil_passthrough
    test_i530_device_class_defaults
    test_d3d12x_translate
    test_f57_scoped_cache_keys
    test_i531_view_heap_clamp
    test_i585_translator_cache_retirement
    test_playability_verifier
    test_i564_unsupported_opcode_policy
    test_i644_hazard_gates
    test_mesh_shader_emulate
    test_i356_offline_validation
    test_i347_structural_validators
    test_i622_structural_validators_policy
    test_rdna2_f64_softops
    test_rdna2_dxil_opt_mesh
    test_rdna2_as_mesh_flat
    test_rdna2_stages
    PROPERTIES LABELS "win32;cpu"
)

# F70 (#216): the mini-AAA synthetic torture harness. The kernel the harness
# and the validation matrix share is a header, so the two tests drive the
# same workload. The smoke pass runs on every host with an adapter; the full
# torture pass is behind BLACKWALL_F70_TORTURE=1.
blackwall_add_test(test_f70_torture_harness tests/test_f70_torture_harness.cpp)
blackwall_enable_warnings(test_f70_torture_harness)
# F70 (#216): the Debug Layer / GBV / DRED validation matrix. The same
# kernel of D3D12 work runs once per validation mode - plain, Debug Layer,
# Debug Layer plus GPU-Based Validation and Debug Layer with the DRED
# settings armed - and every run drains ID3D12InfoQueue, so a barrier
# hazard or an out-of-bounds descriptor access is a failed run and not a
# warning scrolled past. Links the shim to drive its own BLACKWALL_GBV
# switch. The debug-layer modes skip on a host without Graphics Tools.
blackwall_add_test(test_f70_validation_matrix tests/test_f70_validation_matrix.cpp)
blackwall_enable_warnings(test_f70_validation_matrix)
target_link_libraries(test_f70_validation_matrix PRIVATE d3d12_xs)
# Issue #634: the CTest skip contract. Every test that can skip returns exit
# code 77 from the shared tests/skip_report.h helper and prints one
# machine-readable skip line; CTest lists those targets as Skipped, not
# Passed, and the suite still exits 0.
set_tests_properties(
    test_bcpack_gpu
    test_f70_validation_matrix
    test_f70_torture_harness
    test_rdna2_gpu_conformance
    test_warp_shader_compile
    test_d3d12_pipeline_library
    test_d3d12_xs_linkage
    test_golden_frame_corpus
    test_vulkan_backend
    test_dxr_gpu_sanitize
    test_dstorage_guest
    test_rdna2_ref_oracle
    PROPERTIES SKIP_RETURN_CODE 77
)
if(WIN32)
    # test_f73_watchdog is registered only on Windows, so its skip return code
    # is set here instead of in the cross-platform block above.
    set_tests_properties(test_f73_watchdog PROPERTIES SKIP_RETURN_CODE 77)
endif()
# F70 (#216): the deterministic seeded fuzzer over the RDNA2 lifter and the
# codecs a DirectStorage or audio request decodes. Device-free: structured
# programs lifted and validated by dxil.dll with the re-lift required to be
# byte-identical, operand mutants that must refuse or validate, word soup
# that must survive the decoder, and malformed BCPack, GDeflate, XG layout,
# XMA2, Opus and Bink 2 input.

blackwall_add_test(test_f70_rdna2_fuzz tests/test_f70_rdna2_fuzz.cpp)
blackwall_enable_warnings(test_f70_rdna2_fuzz)
target_link_libraries(test_f70_rdna2_fuzz PRIVATE
    AcpHal
    xapu
    xaudio2_9
    Bink2Scarlett
)

blackwall_add_test(test_ffx_fsr_temporal tests/test_ffx_fsr_temporal.cpp)
blackwall_enable_warnings(test_ffx_fsr_temporal)
target_link_libraries(test_ffx_fsr_temporal PRIVATE
    amd_fidelityfx_loader_xbox
    amd_fidelityfx_upscaler_xbox
)

blackwall_add_test(test_middleware_net tests/test_middleware_net.cpp)
blackwall_enable_warnings(test_middleware_net)
target_link_libraries(test_middleware_net PRIVATE
    Bink2Scarlett
    amd_fidelityfx_loader_xbox
    amd_fidelityfx_upscaler_xbox
    libHttpClient_GDK
    XCurl
    xgameruntime
    $<$<PLATFORM_ID:Windows>:ws2_32>
)

blackwall_add_test(test_bench_frame_time tests/test_bench_frame_time.cpp)
blackwall_enable_warnings(test_bench_frame_time)
blackwall_add_test(test_bench_memory_cost tests/test_bench_memory_cost.cpp)
blackwall_enable_warnings(test_bench_memory_cost)
blackwall_add_test(test_bench_report tests/test_bench_report.cpp)
blackwall_enable_warnings(test_bench_report)
blackwall_add_test(test_bench_workload tests/test_bench_workload.cpp)
blackwall_enable_warnings(test_bench_workload)
blackwall_add_test(test_bench_extended tests/test_bench_extended.cpp)
add_dependencies(test_bench_extended blackwall_bench)
blackwall_enable_warnings(test_bench_extended)
blackwall_add_test(test_bench_targets tests/test_bench_targets.cpp)
blackwall_enable_warnings(test_bench_targets)
if(WIN32)
    # The present path under the D3D12 debug layer: it is D3D12, a DXGI swap chain
    # and a window, so it is Windows-only.
    blackwall_add_test(test_bench_present_swapchain tests/test_bench_present_swapchain.cpp)
    blackwall_enable_warnings(test_bench_present_swapchain)
endif()

blackwall_add_test(test_scarlett_arena_e2e tests/test_scarlett_arena_e2e.cpp)
blackwall_enable_warnings(test_scarlett_arena_e2e)
target_link_libraries(test_scarlett_arena_e2e PRIVATE dstorage)

# F21: the full-stack Gen9 bring-up harness. One test that runs the whole runner:
# the package it builds (an RDNA2 stage, DXBC stages, console texels and the
# frame's geometry, packed through BCPack into an XVD), the title booted in a
# process of its own and again as a child process, the same package on the Vulkan
# backend, and the console-layout texture leg. It drives the shims through their
# exported ABI, so it links the DLL targets the title itself imports.
blackwall_add_test(test_gen9_bringup_e2e tests/test_gen9_bringup_e2e.cpp)
blackwall_enable_warnings(test_gen9_bringup_e2e)
target_link_libraries(test_gen9_bringup_e2e PRIVATE
    d3d12_xs
    dstorage
    xmem
    xaudio2_9
    GameInput
    XboxBvhBuilder
    xgameruntime
)
add_dependencies(test_gen9_bringup_e2e gen9_bringup blackwall)

blackwall_add_test(test_tier12_parity tests/test_tier12_parity.cpp)
blackwall_enable_warnings(test_tier12_parity)
target_link_libraries(test_tier12_parity PRIVATE xgameruntime xg_xs xapu chad)
add_dependencies(test_tier12_parity xmem XboxBvhBuilder)
blackwall_add_test(test_tier3_runtime tests/test_tier3_runtime.cpp)
blackwall_enable_warnings(test_tier3_runtime)
target_link_libraries(test_tier3_runtime PRIVATE dstorage)
add_dependencies(test_scarlett_arena_e2e
    scarlett_arena
    xgameruntime
    d3d12_xs
    XboxBvhBuilder
    dstorage
    xaudio2_9
    GameInput
)

add_test(
    NAME test_boot_hello_scarlett
    COMMAND $<TARGET_FILE:blackwall> boot "${CMAKE_BINARY_DIR}/packages/hello_scarlett" --mode child --headless --warp --frames 2
)
set_tests_properties(test_boot_hello_scarlett PROPERTIES LABELS "win32;gpu")
# F9: the offline warm-up subcommand. The book is written here so the command has
# a shard to plan; no shader blob is recorded, which the command reports without
# failing.
file(WRITE "${CMAKE_BINARY_DIR}/warmup-book/pipeline-book.jsonl"
"{\"v\":1,\"key\":\"0000000000000001\",\"kind\":\"graphics\",\"vs\":\"0\",\"ps\":\"0\",\"rs\":\"0\",\"bytes\":64,\"rtv\":28,\"samples\":1,\"vs_blob\":\"\",\"ps_blob\":\"\"}
"
"{\"v\":1,\"key\":\"0000000000000002\",\"kind\":\"graphics\",\"vs\":\"0\",\"ps\":\"0\",\"rs\":\"0\",\"bytes\":64,\"rtv\":28,\"samples\":1,\"vs_blob\":\"\",\"ps_blob\":\"\"}
"
"{\"v\":1,\"key\":\"0000000000000003\",\"kind\":\"compute\",\"vs\":\"0\",\"ps\":\"0\",\"rs\":\"0\",\"bytes\":64,\"rtv\":0,\"samples\":1,\"vs_blob\":\"\",\"ps_blob\":\"\",\"cs\":\"0\",\"cs_blob\":\"\"}
"
)
add_test(
    NAME test_warm_pipeline_cache
    COMMAND $<TARGET_FILE:blackwall> warm-pipeline-cache "${CMAKE_BINARY_DIR}/warmup-book" --processes 2 --dry-run
)
set_tests_properties(test_warm_pipeline_cache PROPERTIES LABELS "win32;gpu")
add_test(
    NAME test_boot_rt_showcase
    COMMAND $<TARGET_FILE:blackwall> boot "${CMAKE_BINARY_DIR}/packages/rt_showcase" --mode child --headless --warp --frames 2 --rt-dump "${CMAKE_BINARY_DIR}/rt_showcase_frame.ppm"
)
set_tests_properties(test_boot_rt_showcase PROPERTIES LABELS "win32;gpu")
if(WIN32)
    # Issue #563: the default boot path with no mode flag. The probe guest
    # reads its TLS slot 0, imports a console-only symbol and presents.
    add_test(
        NAME test_boot_default_interactive
        COMMAND $<TARGET_FILE:blackwall> boot "${CMAKE_BINARY_DIR}/packages/default_boot_probe"
    )
    set_tests_properties(test_boot_default_interactive PROPERTIES LABELS "win32;gpu")
endif()
