# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Build wiring for the Metal channel estimators. The design records are the Chinese documents the
# port kept as it went: doc_chinese/metal_ce/Metal_MMSE_Channel_Estimator_PLAN.md (this estimator)
# and doc_chinese/ai_ce/ (the AI/HELENA estimator); doc_chinese/phy_pipeline_gpu/ is the lane.
#
# The library is only built when ENABLE_METAL_CHEST is ON (default ON for Apple Silicon,
# OFF elsewhere - Linux keeps the upstream byte-for-byte). The MSL shaders are compiled
# into the LANE's library (ocudu_lane.metallib, lib/phy/metal) as part of the build by
# ocudu_add_metallib (cmake/modules/ocudu_metal.cmake): `xcrun metal` -> `xcrun metallib`,
# generated IN PLACE at the source-tree location the engine loads (the absolute path baked
# in as OCUDU_LANE_METALLIB_PATH at configure time points there, so the runtime code only
# names one library - metal_kernel_fusion M3). CMake tracks the shader sources (DEPENDS) and their user-header includes
# (DEPFILE via `metal -MMD`), so editing a .metal file recompiles the .metallib
# incrementally - no manual xcrun steps and no re-run of cmake needed. Only the
# .air/.air.d intermediates live in the build directory; the generated .metallib is
# git-ignored (*.metallib, see .gitignore). The AI estimator loads the compiled Core ML
# bundle (ai_assets/helena_pusch_ml.mlmodelc) whose absolute source-tree path is baked
# in as OCUDU_HELENA_MODEL_PATH.

enable_language(OBJCXX)

include(ocudu_metal)

# ---- Shader library: the LANE's, shared with the equalizer and the demapper (metal_kernel_fusion M3) ----
#
# This engine used to build `ocudu_mmse.metallib` from its own twelve sources; it now loads
# `ocudu_lane.metallib`, which carries the estimator's, the equalizer's (including the fused
# equalizer + demapper of M1) and the demapper's kernels. The target is defined in lib/phy/metal,
# which the build enters first - see the note there, which also carries the per-source IEEE-math
# contract that used to be documented here (the three strict sources are still strict: the merged
# target names them in IEEE_MATH_SOURCES).
#
# The rationale below is kept in this file because it is about THESE kernels, and it is the reason
# the merged target takes a per-source flag at all:
#
# The correlation kernels are the one place with a BIT-EXACTNESS contract against a host float
# expression (build_correlation_matrices()): K0-d is only a drop-in for the host staging if A and
# R_hp come out identical, and a 1-ulp difference is amplified by cond_2(A) ~ 2e4 into ~1% of W
# and h (measured 0.4-0.9% on a 256QAM capture, which the LLR byte comparison sees). Metal's
# default fast math is free to contract `1 + x * x` into an fma and to reassociate the products,
# and that is exactly the 1 ulp - so ocudu_mmse_corr.metal is compiled with strict IEEE semantics.
# ocudu_mmse_pilots_power.metal (K0-a) is strict for the same reason (its sigma2_rel = out[0] /
# out[1] is the diagonal loading of A: under fast math the divide was differently rounded from the
# host's in 28.4% of 2^20 pairs, 298151 differences, which flipped LLR decisions on 27 of 27
# captures; with -fno-fast-math the same sweep is 0 of 2^20), and ocudu_mmse_apply_lse.metal (K2
# over the LSE) is strict because its `lse * inv_beta` product must be ROUNDED where the pilot
# scatter rounded it (fast math reassociated it into round(round(w * inv_beta) * lse), and 13 of 27
# captures moved 40 bytes of _ce.txt). The flag is per FILE, which is why those three are files of
# their own and why ocudu_add_metallib takes IEEE_MATH_SOURCES rather than a target-wide option.

# ---- Compiled Core ML model (AI channel estimator; see the training memo) ----
set(HELENA_MODELC ${CMAKE_CURRENT_SOURCE_DIR}/ai_assets/helena_pusch_ml.mlmodelc)
set(HELENA_MODELC_52 ${CMAKE_CURRENT_SOURCE_DIR}/ai_assets/helena_pusch52_ml.mlmodelc)
set(HELENA_MODELC_106 ${CMAKE_CURRENT_SOURCE_DIR}/ai_assets/helena_pusch106_ml.mlmodelc)

# ---- Static library: MMSE engine + AI (Core ML) engine + adapters ----
add_library(ocudu_channel_estimator_metal STATIC
    channel_statistics_estimator.h
    port_channel_estimator_metal_mmse_impl.cpp
    port_channel_estimator_helena_impl.cpp
    ocudu_metal_mmse_engine.mm
    ocudu_coreml_nn_engine.mm)
set_source_files_properties(ocudu_metal_mmse_engine.mm ocudu_coreml_nn_engine.mm
    PROPERTIES LANGUAGE OBJCXX COMPILE_OPTIONS "-fobjc-arc")
set_property(TARGET ocudu_channel_estimator_metal PROPERTY OBJCXX_STANDARD 17)
target_compile_options(ocudu_channel_estimator_metal PRIVATE -Wno-deprecated-declarations)
target_include_directories(ocudu_channel_estimator_metal PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/..)   # port_channel_estimator_average_impl.h
target_compile_definitions(ocudu_channel_estimator_metal PUBLIC
    OCUDU_METAL_CHEST
    OCUDU_LANE_METALLIB_PATH="${OCUDU_LANE_METALLIB_PATH}"
    # The batch 5b time-alignment port encodes the DFT kernel into the estimator's own command
    # buffer, so the estimator loads that metallib too (see load_ta_pipelines()).
    OCUDU_DFT_METALLIB_PATH="${CMAKE_CURRENT_SOURCE_DIR}/../../../../generic_functions/metal/ocudu_dft.metallib"
    OCUDU_HELENA_MODEL_PATH="${HELENA_MODELC}"
    OCUDU_HELENA_MODEL_PATH_52="${HELENA_MODELC_52}"
    OCUDU_HELENA_MODEL_PATH_106="${HELENA_MODELC_106}")
add_dependencies(ocudu_channel_estimator_metal ocudu_metallib_lane ocudu_metallib_dft)
target_link_libraries(ocudu_channel_estimator_metal PUBLIC ocuduvec ocudu_phy_support ocudulog ocudu_metal_queue)
target_link_libraries(ocudu_channel_estimator_metal PRIVATE "-framework Metal" "-framework Foundation" "-framework CoreML")

# ---- Unit-level validation (inversion golden + GPU/CPU seam + NMSE vs the cpu estimator) ----

# ---- ctest registration --------------------------------------------------------------------------
# Apple-only directory (ENABLE_METAL_CHEST), so this cannot affect a Linux build. The binary has its
# own main and returns non-zero on failure: the positional add_test form, not gtest_discover_tests.
# "phy" for the directory keeps "ctest -L phy" meaning the PHY suite on this platform too.
set_directory_properties(PROPERTIES LABELS "phy")

add_test(port_channel_estimator_metal_mmse_unit_test port_channel_estimator_metal_mmse_unit_test)
# The fused time-alignment chain (batch 5d: placement + IDFT + profile + peak in ONE dispatch) and the
# per-size IDFT profile checks are gated behind OCUDU_CE_TA_CHAIN, because they are the deepest GPU
# tests in this binary and were originally run one kernel at a time while K7 was being made safe. The
# default run covers the rest (including the exhaustive (cp, scs) epoch sweep, which is unconditional);
# this second entry is what the hand gate used to be, so "make test" now covers it too.
add_test(port_channel_estimator_metal_mmse_unit_test_ta_chain port_channel_estimator_metal_mmse_unit_test)
set_tests_properties(port_channel_estimator_metal_mmse_unit_test_ta_chain PROPERTIES
    ENVIRONMENT "OCUDU_CE_TA_CHAIN=1"
    # 77 is the binary's "everything that ran passed, some case was not exercisable on this device" code. Without
    # this property the runner would call that a failure, and a machine whose DFT pipeline simply has no
    # 2048-point kernel would look like a machine with a broken estimator.
    SKIP_RETURN_CODE 77)

# Apple-only test binaries live under lib/, and lib/ is EXCLUDE_FROM_ALL by upstream's design ("do not build by
# default"), so `cmake --build build` never produced them and `--target test` reported them as "Not Run" -- a
# registered test with no binary (found on macOS 2026-10-20). Each one registers itself here, and the aggregate
# target in the top-level CMakeLists pulls them into ALL on Apple builds only, so Ubuntu is untouched.
set_property(GLOBAL APPEND PROPERTY OCUDU_METAL_TEST_TARGETS port_channel_estimator_metal_mmse_unit_test)
add_executable(port_channel_estimator_metal_mmse_unit_test test/port_channel_estimator_metal_mmse_unit_test.cpp)
target_link_libraries(port_channel_estimator_metal_mmse_unit_test PRIVATE ocudu_channel_estimator_metal ocudu_channel_estimator ocudu_phy_support ocuduvec ocudu_dft)

# ---- G2 head-to-head: metal_mmse / cpu / HELENA vs the AI-CE synthetic test set (.npy) ----
add_executable(helena_head2head_bench test/helena_head2head_bench.cpp)
target_link_libraries(helena_head2head_bench PRIVATE ocudu_channel_estimator_metal ocudu_channel_estimator ocudu_phy_support ocuduvec ocudu_dft)

# ---- Standalone check of the inversion variants against a CPU reference (not in the suite) ----
add_executable(k1_check test/k1_check.cpp)
target_include_directories(k1_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(k1_check PRIVATE ocudu_channel_estimator_metal ocudu_support)

# ---- Depth-3 engine check: binds a compiled model, proves each head was written, times the pass --
add_executable(depth3_engine_check test/depth3_engine_check.cpp)
target_include_directories(depth3_engine_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(depth3_engine_check PRIVATE ocudu_channel_estimator_metal ocudu_support)

# ---- Depth-3 shared-engine concurrency check: cache lookup identity + concurrent callers --
# The cache's engine-loading implementation is compiled into ocudu_pusch_processor only when depth-3 AI is enabled;
# without it the check would exercise an inert cache, so it lives behind the same option.
if(ENABLE_DEPTH3_AI)
    add_executable(depth3_engine_concurrency_check test/depth3_engine_concurrency_check.cpp)
    target_compile_definitions(depth3_engine_concurrency_check PRIVATE OCUDU_HAVE_DEPTH3_ENGINE=1)
    target_include_directories(depth3_engine_concurrency_check PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch)
    target_link_libraries(depth3_engine_concurrency_check PRIVATE ocudu_pusch_processor ocudu_channel_estimator_metal ocudu_support)
    # Pull the check into the Apple ALL target (lib/ is EXCLUDE_FROM_ALL) and, when the shipped default bundle is
    # present, register it with CTest so the shared-engine concurrency contract is not a manual-only check.
    set_property(GLOBAL APPEND PROPERTY OCUDU_METAL_TEST_TARGETS depth3_engine_concurrency_check)
    if(OCUDU_DEPTH3_DEFAULT_MODEL AND EXISTS "${OCUDU_DEPTH3_DEFAULT_MODEL}")
        add_test(NAME depth3_engine_concurrency_check
                 COMMAND depth3_engine_concurrency_check ${OCUDU_DEPTH3_DEFAULT_MODEL} 2 2)
        set_tests_properties(depth3_engine_concurrency_check PROPERTIES LABELS "phy;ai_signal_processors" RUN_SERIAL TRUE)
    endif()
endif()

# ---- Depth-4 engine check: binds the decode model, proves outputs were written, compares bits --
add_executable(depth4_engine_check test/depth4_engine_check.cpp)
target_include_directories(depth4_engine_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(depth4_engine_check PRIVATE ocudu_channel_estimator_metal ocudu_support)

# ---- Core ML bundle latency: one number per bundle, on the engine's own measurement point ----
# Two shipped networks are compared with it (AI CE HELENA against the depth-3 receiver), so the comparison shares
# the engine, the machine and the measurement: `coreml_latency_probe --model <bundle>`.
add_executable(coreml_latency_probe test/coreml_latency_probe.cpp coreml_compute_plan.mm)
target_include_directories(coreml_latency_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(coreml_latency_probe PRIVATE ocudu_channel_estimator_metal ocudu_support "-framework CoreML"
        "-framework Foundation")

# ---- where Core ML actually put the graph: per-operation device usage, for a compiled bundle or a package ----
add_executable(compute_plan_tool test/compute_plan_tool.cpp coreml_compute_plan.mm)
target_include_directories(compute_plan_tool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(compute_plan_tool PRIVATE "-framework CoreML" "-framework Foundation")
