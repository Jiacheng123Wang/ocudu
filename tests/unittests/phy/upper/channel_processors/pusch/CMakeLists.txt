# SPDX-FileCopyrightText: Copyright (C) 2021-2026 Software Radio Systems Limited
# SPDX-FileCopyrightText: Copyright (C) 2026 OCUDU contributors
# SPDX-License-Identifier: BSD-3-Clause-Open-MPI
# Portions of this file may implement 3GPP specifications, which may be subject to additional licensing requirements.


set_directory_properties(PROPERTIES LABELS "phy")

add_executable(pusch_processor_validator_test pusch_processor_validator_test.cpp)
target_link_libraries(pusch_processor_validator_test
        ocudu_channel_equalizer
        ocudu_channel_processors
        ocudu_phy_support
        ocudulog
        ocudu_upper_phy_support
        ocudu_transform_precoding
        GTest::gtest
        GTest::gtest_main)
add_test(pusch_processor_validator_test pusch_processor_validator_test)

add_executable(pusch_processor_unittest pusch_processor_unittest.cpp)
target_include_directories(pusch_processor_unittest PRIVATE ${CMAKE_SOURCE_DIR}/tests/test_doubles/utils ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch)
target_link_libraries(pusch_processor_unittest ocudu_channel_processors ocudulog GTest::gtest GTest::gtest_main)
add_test(pusch_processor_unittest pusch_processor_unittest)

add_executable(pusch_decoder_unittest pusch_decoder_unittest.cpp)
target_include_directories(pusch_decoder_unittest PRIVATE
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch
        ${CMAKE_SOURCE_DIR}/tests/unittests/phy/upper)
target_link_libraries(pusch_decoder_unittest ocudu_pusch_processor ocudu_channel_coding ocudulog GTest::gtest GTest::gtest_main)
add_test(pusch_decoder_unittest pusch_decoder_unittest)

add_executable(pusch_demodulator_deferred_chain_test pusch_demodulator_deferred_chain_test.cpp)
target_include_directories(pusch_demodulator_deferred_chain_test PRIVATE
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/metal
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_modulation/metal)
target_link_libraries(pusch_demodulator_deferred_chain_test
        ocudu_channel_equalizer
        ocudu_channel_modulation
        ocudu_channel_processors
        ocudu_phy_support
        ocudu_sequence_generators
        ocudu_transform_precoding
        ocuduvec
        ocudulog
        GTest::gtest
        GTest::gtest_main)
# The Metal back ends and their tests only exist in an Apple Silicon build; without them the test
# keeps running against the CPU back ends (see the OCUDU_HAS_METAL_PUSCH_CHAIN guards in the file).
if(ENABLE_METAL_EQUALIZER AND ENABLE_METAL_DEMODULATION)
    target_link_libraries(pusch_demodulator_deferred_chain_test
            ocudu_channel_processors_metal
            ocudu_channel_modulation_metal)
endif()
add_test(pusch_demodulator_deferred_chain_test pusch_demodulator_deferred_chain_test)
# The contract arm needs a process whose device-estimate counter is still zero (the verdict it has to move
# is `device > 0`), so it gets its own ctest entry - its own process. The case SKIPS itself, with that
# reason, when it is run inside the unfiltered binary (design document 5.9.112).
add_test(pusch_demodulator_ce_contract_arm pusch_demodulator_deferred_chain_test
         --gtest_filter=*the_device_estimate_contract_arms*)

# The shared slow measurements, against a flat channel whose answer is known in closed form: this is what
# settles the unit bookkeeping and the residual's correction factor (design section 19.246).
add_executable(depth3_slow_measurements_test depth3_slow_measurements_test.cpp
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch/pusch_ul_slow_measurements.cpp)
target_include_directories(depth3_slow_measurements_test PRIVATE ${CMAKE_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch)
target_link_libraries(depth3_slow_measurements_test PRIVATE ocudu_support GTest::gtest GTest::gtest_main)
add_test(depth3_slow_measurements_test depth3_slow_measurements_test)

# The arm's own CFO estimator: a known rotation must come back out, and a plane that cannot carry one must
# say so instead of inventing a number (design section 19.239).
# The measurement source is compiled into the test rather than linked through the processor library: the
# library carries the whole receiver, and a test of one arithmetic function should not have to satisfy it.
# The test compiles the __fp16 measurement source directly, so it is only built with the depth-3 core.
if(ENABLE_DEPTH3_AI)
    add_executable(depth3_cfo_test depth3_cfo_test.cpp
            ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch/pusch_depth3_measurements.cpp
            ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch/pusch_ul_slow_measurements.cpp)
    target_include_directories(depth3_cfo_test PRIVATE ${CMAKE_SOURCE_DIR}
            ${CMAKE_SOURCE_DIR}/lib/phy/upper/channel_processors/pusch)
    target_link_libraries(depth3_cfo_test PRIVATE ocudu_phy_support ocudu_support GTest::gtest GTest::gtest_main)
    add_test(depth3_cfo_test depth3_cfo_test)
endif()

add_executable(depth3_model_map_test depth3_model_map_test.cpp)
target_include_directories(depth3_model_map_test PRIVATE ${CMAKE_SOURCE_DIR})
target_link_libraries(depth3_model_map_test GTest::gtest GTest::gtest_main)
add_test(depth3_model_map_test depth3_model_map_test)
