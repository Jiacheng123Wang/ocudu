# SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.


set(SOURCES
            du_low_config_cli11_schema.cpp
            du_low_config_translator.cpp
            du_low_config_validator.cpp
            du_low_config_yaml_writer.cpp
            du_low_hal_factory.cpp
            du_low_phy_pipeline.cpp
            o_du_low_unit_factory.cpp)

add_library(ocudu_o_du_low_unit_helpers STATIC ${SOURCES})
target_include_directories(ocudu_o_du_low_unit_helpers PRIVATE ${CMAKE_SOURCE_DIR})
# Availability of the Metal offload backends is routed here, at the CMake level, so the uplink PHY pipeline resolver
# (see du_low_phy_pipeline.h) can select the effective per-module backend without any platform macro (0/1 compile-time
# constants, folded by the compiler).
# THE DEFAULT IS THE MODEL THAT DELIVERS THE MOST BITS, and it is one set of weights for all four modulations.
# 2026-11-29: the default moved from the E4 bundle (depth3_e4_real_1023, 26 185 parameters, default since 2026-10-23)
# to depth3_ceb36_e120d_1128 (496 345 parameters, 36 blocks, SE and an entry-skip dense projection). What it buys is
# measured on the workflow's 5 000-unit ruler: 11 983 424 delivered bits against the classical chain's 11 565 432
# (+3.61%, McNemar 143:0), which is the best of the ~40 arms measured so far -- 0.18 points above the 36-block/80-epoch
# bundle and 0.23 points above the same architecture without SE.
#
# IT IS ALSO THE FIRST DEFAULT THAT IS DEPLOYABLE ONLY BECAUSE OF ITS BUCKETS. The bundle carries eight compiled graphs:
# the full 612-subcarrier one costs 2.9-3.3 ms per reception on this ANE (6 slots at 30 kHz), while the seven narrow ones
# cost 0.4-3.0 ms and the runtime picks the smallest that covers the allocation plus four PRB of context. On air, 94% of
# a five-minute leg's 32 874 receptions landed on the 108/180 buckets (p50 831 us equalisation+demapping, 0 RLF, 0 HARQ
# give-up); a reception that needs the full band is the expensive case, not the common one. A build that ships the bundle
# WITHOUT the `buckets/` directory therefore still loads and still decodes -- it just runs everything at full band.
#
# The bundle declares two heads (llr, post_eq_noise), not the four of the 2026-10 c32h family: RSRP/EPRE/SINR come from the shared measurement layer,
# which is why it declares an SNR range but no `depth3_sinr_cal`. The previous default remains in the tree as
# depth3_e4_real_1023 and is one `--pusch_receiver_model` away.
#
# The default is the VERSIONED artefact, not a working copy: it used to point into doc_chinese/.../work_tmp, which is
# git-ignored, so a fresh clone had no default model and an `ai` request that named none failed where the tree already
# contained a perfectly good bundle. Both bundles live under lib/phy/upper/ai_signal_processors/depth3/: the depth-3
# receiver IS the estimator, the equaliser and the demapper in one unit, so its artefacts do not belong under the channel
# estimator's metal directory (moved 2026-10-19).
#
# THIS IS A CACHE VARIABLE, so an existing build directory keeps the path it resolved the first time. `cmake -U
# OCUDU_DEPTH3_DEFAULT_MODEL -S . -B build` (or a fresh build directory) is what picks this up; the build prints the
# model it binds at startup, and a build whose file does not exist refuses every "ai" request that does not name one,
# with the path in the message.
set(OCUDU_DEPTH3_DEFAULT_MODEL
    "${CMAKE_SOURCE_DIR}/lib/phy/upper/ai_signal_processors/depth3/ai_assets/depth3_ceb36_e120d_1128/CeB36_e120d.mlmodelc"
    CACHE FILEPATH "Model the PUSCH ai receiver binds when --pusch_receiver_model is not given")

target_compile_definitions(ocudu_o_du_low_unit_helpers PRIVATE
        OCUDU_METAL_DFT_AVAILABLE=$<BOOL:${ENABLE_METAL_DFT}>
        OCUDU_METAL_CHEST_AVAILABLE=$<BOOL:${ENABLE_METAL_CHEST}>
        OCUDU_METAL_EQUALIZER_AVAILABLE=$<BOOL:${ENABLE_METAL_EQUALIZER}>
        OCUDU_METAL_DEMODULATION_AVAILABLE=$<BOOL:${ENABLE_METAL_DEMODULATION}>
        OCUDU_METAL_LDPC_AVAILABLE=$<BOOL:${ENABLE_METAL_LDPC}>
        # The AI depth-3 receiver itself is an object inside the PUSCH processor library, which is built
        # unconditionally; what it needs in order to COMPUTE is the Metal receive stack (its estimator is the Metal
        # one) and a Core ML model at run time. The Metal estimator is therefore the honest capability test: without
        # it the arm could only forward to the classical chain, and the resolver would be right to substitute it.
        OCUDU_DEPTH3_AI_AVAILABLE=$<BOOL:${ENABLE_METAL_CHEST}>
        # The model an "ai" run binds when --pusch_receiver_model is not given. Overridable so a deployment can point
        # the default at its own model without touching the command line; a build whose file does not exist refuses
        # every "ai" request that does not name one, with the path in the message.
        OCUDU_DEPTH3_DEFAULT_MODEL="${OCUDU_DEPTH3_DEFAULT_MODEL}")

set(DU_LOW_UNIT_HELPERS_LIBRARIES ocudu_upper_phy ocudu_cpu_affinities_helper ocudu_o_du_low ocudu_app_helpers)

# Hardware acceleration for both PUSCH and PDSCH is enabled by default when using DPDK.
if (DPDK_FOUND)
   set_source_files_properties(
           du_low_config_cli11_schema.cpp
           du_low_hal_factory.cpp
           PROPERTIES COMPILE_DEFINITIONS "DPDK_FOUND; HWACC_PDSCH_ENABLED; HWACC_PUSCH_ENABLED")
   list(APPEND DU_LOW_UNIT_HELPERS_LIBRARIES ocudu_hal_pusch
        ocudu_hal_pdsch
        ocudu_hal_bbdev)
endif (DPDK_FOUND)

target_link_libraries(ocudu_o_du_low_unit_helpers PUBLIC ${DU_LOW_UNIT_HELPERS_LIBRARIES})
