# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.

# Build wiring for the Metal GPU channel equalizer (GPU-PHY S1b).

include(ocudu_metal)

# ---- Shader library: ONE for the whole lane (metal_kernel_fusion M3) ----
#
# This engine used to build `ocudu_equalizer.metallib` from its own two sources; it now loads
# `ocudu_lane.metallib`, which carries the estimator's, the equalizer's (including the fused
# equalizer + demapper of M1) and the demapper's kernels. The target is defined in lib/phy/metal,
# which the build enters first, and it publishes OCUDU_LANE_METALLIB_PATH - the absolute path the
# engine has baked in, exactly like the three paths it replaces. One file to keep in sync, one load,
# and no way for a kernel to be missing from the library an engine happens to load.
include(ocudu_metal)

# ---- Static library: engine driver (ARC) + adapters + factory ----
enable_language(OBJCXX)
add_library(ocudu_channel_processors_metal STATIC
    ocudu_equalizer_metal_engine.mm   # engine driver (ARC)
    channel_equalizer_metal.cpp       # channel_equalizer adapter
    channel_equalizer_metal_factory.cpp)
set_source_files_properties(ocudu_equalizer_metal_engine.mm PROPERTIES LANGUAGE OBJCXX COMPILE_OPTIONS "-fobjc-arc")
set_property(TARGET ocudu_channel_processors_metal PROPERTY OBJCXX_STANDARD 17)
target_compile_options(ocudu_channel_processors_metal PRIVATE -Wno-deprecated-declarations)
target_include_directories(ocudu_channel_processors_metal PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(ocudu_channel_processors_metal PRIVATE
    OCUDU_LANE_METALLIB_PATH="${OCUDU_LANE_METALLIB_PATH}")
add_dependencies(ocudu_channel_processors_metal ocudu_metallib_lane)
target_link_libraries(ocudu_channel_processors_metal
    PUBLIC ocudulog ocudu_macos_compat ocudu_support ocudu_metal_queue
    PRIVATE "-framework Metal" "-framework Foundation")

# ---- Dispatch-pattern probe (S2 design input, not part of the test suite) ----
add_executable(metal_dispatch_probe test/metal_dispatch_probe.cpp)
target_include_directories(metal_dispatch_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../equalization)
target_link_libraries(metal_dispatch_probe PRIVATE ocudu_channel_processors_metal ocudu_channel_equalizer ocudu_support)

# ---- Deferred-chain cost probe (A-2 route 1 design input, not part of the test suite) ----
add_executable(metal_chain_probe test/metal_chain_probe.cpp)
target_include_directories(metal_chain_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../equalization)
target_link_libraries(metal_chain_probe PRIVATE
    ocudu_channel_processors_metal ocudu_channel_modulation_metal ocudu_channel_equalizer ocudu_support)

# ---- Controlled A/B of the two equalizer encodings on a layout the probe owns (not in the suite) ----
add_executable(eq_batch_kernel_probe test/eq_batch_kernel_probe.cpp)
target_include_directories(eq_batch_kernel_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../equalization)
target_link_libraries(eq_batch_kernel_probe PRIVATE
    ocudu_channel_processors_metal ocudu_channel_equalizer ocudu_support)

# ---- Minimal reproducer of the deferred-group stage hand-off (probe, not part of the suite) ----
add_executable(eq_handoff_probe test/eq_handoff_probe.cpp)
target_include_directories(eq_handoff_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../equalization)
target_link_libraries(eq_handoff_probe PRIVATE
    ocudu_channel_processors_metal ocudu_channel_modulation_metal ocudu_channel_equalizer ocudu_support)

# ---- Unit-level validation: A/B vs the CPU generic equalizer ----

# ---- ctest registration --------------------------------------------------------------------------
# Apple-only directory (ENABLE_METAL_EQUALIZER), so this cannot affect a Linux build. The binary has
# its own main and returns non-zero on failure: the positional add_test form, not gtest_discover_tests.
# "phy" for the directory keeps "ctest -L phy" meaning the PHY suite on this platform too.
set_directory_properties(PROPERTIES LABELS "phy")

add_test(channel_equalizer_metal_unit_test channel_equalizer_metal_unit_test)
# The BATCHED encoding path is a different code path inside the same binary (per-symbol vs the
# multi-symbol group), and it is where a real defect lived: a staged run kept the caller's estimate
# offsets while its estimates had been packed, so every symbol after the first read the first one's
# estimates (11 of 12 symbols wrong with the knob on, 0 with it off). Registering the mode means
# "make test" covers it, not just the hand-run gate.
add_test(channel_equalizer_metal_unit_test_defer_encode channel_equalizer_metal_unit_test)
set_tests_properties(channel_equalizer_metal_unit_test_defer_encode PROPERTIES
    ENVIRONMENT "OCUDU_EQ_DEFER_ENCODE=1")

# Apple-only test binaries live under lib/, and lib/ is EXCLUDE_FROM_ALL by upstream's design ("do not build by
# default"), so `cmake --build build` never produced them and `--target test` reported them as "Not Run" -- a
# registered test with no binary (found on macOS 2026-10-20). Each one registers itself here, and the aggregate
# target in the top-level CMakeLists pulls them into ALL on Apple builds only, so Ubuntu is untouched.
set_property(GLOBAL APPEND PROPERTY OCUDU_METAL_TEST_TARGETS channel_equalizer_metal_unit_test)
add_executable(channel_equalizer_metal_unit_test test/channel_equalizer_metal_unit_test.cpp)
target_include_directories(channel_equalizer_metal_unit_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../equalization)
# The Metal demapper is the reference the FUSED route is compared against: the fused dispatch has to
# produce exactly what equalize()+demod_soft() produce, which is the route it replaces on the lane.
target_link_libraries(channel_equalizer_metal_unit_test PRIVATE
    ocudu_channel_processors_metal ocudu_channel_modulation_metal ocudu_channel_equalizer
    ocudu_channel_modulation ocudu_support)

# ---- Offline replay of a recorded PUSCH reception (A/B/C of one test vector) ----
add_executable(ul_chain_replay test/ul_chain_replay.cpp)
# THIS TARGET HAS THE METAL BACK ENDS, the portable one in channel_processors/CMakeLists.txt does not. The macro is set
# here rather than inferred from OCUDU_METAL_EQUALIZER, which is an interface definition of ocudu_channel_processors and
# does not reach a target that links the processor library instead (that mistake silently disabled --metal).
target_compile_definitions(ul_chain_replay PRIVATE OCUDU_REPLAY_METAL=1)
target_include_directories(ul_chain_replay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pusch)
target_link_libraries(ul_chain_replay PRIVATE
    ocudu_pusch_processor ocudu_pusch_demodulator
    ocudu_channel_processors_metal ocudu_channel_modulation_metal
    ocudu_channel_equalizer ocudu_channel_modulation ocudu_channel_coding
    ocudu_uci_decoder ocudu_upper_phy_support ocudu_dft ocudu_transform_precoding
    ocudu_dmrs_pusch ocudu_sequence_generators ocudu_channel_estimator
    ocudu_lower_phy_modulation
    ocudu_lower_phy_modulation
    ocudu_phy_support ocudu_support ocudu_macos_compat)

# AddressSanitizer twin of the replay tool: it pinpoints a wild write in the receiver with a real
# stack, which the plain build cannot show (the crash corrupts it).
add_executable(ul_chain_replay_asan test/ul_chain_replay.cpp)
target_include_directories(ul_chain_replay_asan PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../pusch)
target_compile_options(ul_chain_replay_asan PRIVATE -fsanitize=address -fno-omit-frame-pointer -g)
target_link_options(ul_chain_replay_asan PRIVATE -fsanitize=address)
target_link_libraries(ul_chain_replay_asan PRIVATE
    ocudu_pusch_processor ocudu_pusch_demodulator
    ocudu_channel_processors_metal ocudu_channel_modulation_metal
    ocudu_channel_equalizer ocudu_channel_modulation ocudu_channel_coding
    ocudu_uci_decoder ocudu_upper_phy_support ocudu_dft ocudu_transform_precoding
    ocudu_dmrs_pusch ocudu_sequence_generators ocudu_channel_estimator
    ocudu_lower_phy_modulation
    ocudu_lower_phy_modulation
    ocudu_phy_support ocudu_support ocudu_macos_compat)
