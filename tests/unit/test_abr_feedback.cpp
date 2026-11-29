/**
 * @file tests/unit/test_abr_feedback.cpp
 * @brief Tests for ABR feedback parsing, the encoder link and the per-session runtime in src/abr.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// local includes
#include <src/abr/abr_feedback.h>
#include <src/abr/abr_link.h>
#include <src/abr/abr_session.h>
#include <src/network.h>

namespace stream {
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
}  // namespace stream

namespace {

  /**
   * @brief Build a big-endian `SS_FRAME_FEC_STATUS` payload as moonlight-common-c sends it.
   *
   * @param frame Frame index.
   * @param missing Missing packets before the highest received.
   * @param data Total data packets.
   * @param parity Total parity packets.
   * @param received_data Received data packets.
   * @param received_parity Received parity packets.
   * @param fec FEC percentage.
   * @return Payload bytes.
   */
  std::vector<std::uint8_t> fec_status_payload(std::uint32_t frame, std::uint16_t missing, std::uint16_t data, std::uint16_t parity, std::uint16_t received_data, std::uint16_t received_parity, std::uint8_t fec) {
    std::vector<std::uint8_t> out;
    auto be16 = [&](std::uint16_t v) {
      out.push_back(static_cast<std::uint8_t>(v >> 8));
      out.push_back(static_cast<std::uint8_t>(v));
    };
    out.push_back(static_cast<std::uint8_t>(frame >> 24));
    out.push_back(static_cast<std::uint8_t>(frame >> 16));
    out.push_back(static_cast<std::uint8_t>(frame >> 8));
    out.push_back(static_cast<std::uint8_t>(frame));
    be16(0x1234);  // highest received sequence number
    be16(0x1200);  // next contiguous sequence number
    be16(missing);
    be16(data);
    be16(parity);
    be16(received_data);
    be16(received_parity);
    out.push_back(fec);
    out.push_back(1);  // block index
    out.push_back(2);  // block count
    return out;
  }

  /**
   * @brief View bytes as a string_view.
   *
   * @param bytes Bytes.
   * @return View.
   */
  std::string_view view(const std::vector<std::uint8_t> &bytes) {
    return {reinterpret_cast<const char *>(bytes.data()), bytes.size()};
  }

  /**
   * @brief ENet's per-peer RTT state, updated exactly like `enet_protocol_handle_acknowledge()`.
   */
  struct enet_rtt_t {
    std::uint32_t srtt;  ///< `roundTripTime`.
    std::uint32_t rttvar;  ///< `roundTripTimeVariance`.

    /**
     * @brief Apply one acknowledgement.
     *
     * @param sample Raw RTT of the acknowledged packet.
     */
    void ack(std::uint32_t sample) {
      sample = std::max<std::uint32_t>(sample, 1);
      rttvar -= (rttvar + 3) / 4;
      const auto diff = sample >= srtt ? sample - srtt : srtt - sample;
      rttvar += (diff + 3) / 4;
      if (sample >= srtt) {
        srtt += (diff + 7) / 8;
      } else {
        srtt -= (diff + 7) / 8;
      }
    }

    /**
     * @brief Apply several acknowledgements that land between two controller ticks.
     *
     * @param samples Raw RTTs in arrival order.
     */
    void ack_all(const std::vector<std::uint32_t> &samples) {
      for (const auto sample : samples) {
        ack(sample);
      }
    }
  };

  /**
   * @brief An estimator that has seen one ENet state.
   *
   * @param enet ENet state.
   * @return Estimator primed with that state.
   */
  abr::rtt_sample_estimator_t primed(const enet_rtt_t &enet) {
    abr::rtt_sample_estimator_t estimator;
    estimator.update(enet.srtt, enet.rttvar);
    return estimator;
  }

}  // namespace

TEST(AbrFeedbackTests, ParsesBigEndianFrameFecStatus) {
  const auto payload = fec_status_payload(0x01020304, 3, 40, 8, 38, 7, 20);
  ASSERT_EQ(payload.size(), abr::frame_fec_status_size);

  const auto status = abr::parse_frame_fec_status(view(payload));
  ASSERT_TRUE(status);
  EXPECT_EQ(status->frame_index, 0x01020304u);
  EXPECT_EQ(status->highest_received_sequence_number, 0x1234);
  EXPECT_EQ(status->next_contiguous_sequence_number, 0x1200);
  EXPECT_EQ(status->missing_packets_before_highest_received, 3);
  EXPECT_EQ(status->total_data_packets, 40);
  EXPECT_EQ(status->total_parity_packets, 8);
  EXPECT_EQ(status->received_data_packets, 38);
  EXPECT_EQ(status->received_parity_packets, 7);
  EXPECT_EQ(status->fec_percentage, 20);
  EXPECT_EQ(status->multi_fec_block_index, 1);
  EXPECT_EQ(status->multi_fec_block_count, 2);
}

TEST(AbrFeedbackTests, RejectsShortFrameFecStatus) {
  const auto payload = fec_status_payload(1, 0, 10, 2, 10, 0, 20);
  EXPECT_FALSE(abr::parse_frame_fec_status(view(payload).substr(0, abr::frame_fec_status_size - 1)));
  EXPECT_FALSE(abr::parse_frame_fec_status({}));
}

TEST(AbrFeedbackTests, RecoveredBlockCountsOnlyGaps) {
  // 45 of 48 arrived (enough to recover); trailing parity may still be in flight
  const auto status = abr::parse_frame_fec_status(view(fec_status_payload(7, 3, 40, 8, 38, 7, 20)));
  ASSERT_TRUE(status);
  EXPECT_FALSE(status->unrecoverable());
  EXPECT_EQ(status->lost_packets(), 3u);
}

TEST(AbrFeedbackTests, UnrecoverableBlockCountsEveryMissingShard) {
  const auto status = abr::parse_frame_fec_status(view(fec_status_payload(7, 5, 40, 8, 30, 4, 20)));
  ASSERT_TRUE(status);
  EXPECT_TRUE(status->unrecoverable());
  EXPECT_EQ(status->lost_packets(), 14u);
}

TEST(AbrFeedbackTests, LostPacketsAreClampedToTheBlock) {
  abr::frame_fec_status_t status;
  status.total_data_packets = 4;
  status.total_parity_packets = 2;
  status.received_data_packets = 4;
  status.missing_packets_before_highest_received = 100;
  EXPECT_EQ(status.lost_packets(), 6u);
}

TEST(AbrFeedbackTests, ParsesRfiRequest) {
  // SS_RFI_REQUEST: first, reserved, last, reserved[3] (little-endian)
  std::array<std::uint8_t, 24> payload {};
  payload[0] = 0x10;
  payload[1] = 0x01;
  payload[8] = 0x20;
  payload[9] = 0x01;
  const auto range = abr::parse_rfi_request({reinterpret_cast<const char *>(payload.data()), payload.size()});
  ASSERT_TRUE(range);
  EXPECT_EQ(range->first, 0x110u);
  EXPECT_EQ(range->second, 0x120u);
  EXPECT_FALSE(abr::parse_rfi_request({reinterpret_cast<const char *>(payload.data()), 11}));
}

TEST(AbrFeedbackTests, AccumulatorAggregatesAndResets) {
  abr::feedback_accumulator_t accumulator;
  accumulator.add_fec_status(*abr::parse_frame_fec_status(view(fec_status_payload(1, 2, 40, 8, 39, 7, 20))));
  accumulator.add_fec_status(*abr::parse_frame_fec_status(view(fec_status_payload(2, 5, 40, 8, 30, 4, 20))));
  accumulator.add_rfi_request();
  accumulator.add_idr_request();
  accumulator.add_idr_request();

  abr::tick_input_t input;
  accumulator.drain_into(input);
  EXPECT_EQ(input.packets_lost, 2u + 14u);
  EXPECT_EQ(input.blocks_reported, 2u);
  EXPECT_EQ(input.blocks_unrecoverable, 1u);
  EXPECT_EQ(input.rfi_requests, 1u);
  EXPECT_EQ(input.idr_requests, 2u);

  abr::tick_input_t empty;
  accumulator.drain_into(empty);
  EXPECT_EQ(empty.packets_lost, 0u);
  EXPECT_EQ(empty.blocks_reported, 0u);
  EXPECT_EQ(empty.rfi_requests, 0u);
  EXPECT_EQ(empty.idr_requests, 0u);
}

TEST(AbrFeedbackTests, ControlPacketCarriesFrameFecStatus) {
  // An unencrypted ENet control message: little-endian type (NVCTL_ENET_PACKET_HEADER_V1), then the
  // payload. Encrypted messages reach the same handler with the payload after type and length.
  const auto payload = fec_status_payload(9, 1, 20, 4, 20, 3, 20);
  std::vector<std::uint8_t> wire {0x02, 0x55};
  wire.insert(wire.end(), payload.begin(), payload.end());
  net::packet_t packet {enet_packet_create(wire.data(), wire.size(), 0)};
  ASSERT_NE(packet, nullptr);

  const auto message = stream::parse_control_packet(*packet);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, abr::frame_fec_status_type);
  const auto status = abr::parse_frame_fec_status(message->second);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->frame_index, 9u);
  EXPECT_EQ(status->lost_packets(), 1u);
}

TEST(AbrFeedbackTests, RecoversRawRttFromEnetSmoothing) {
  enet_rtt_t enet {30, 5};
  auto estimator = primed(enet);
  // No acknowledgement since the last tick: the smoothed value
  EXPECT_EQ(estimator.update(enet.srtt, enet.rttvar), 30u);

  // One acknowledgement per tick: the raw sample, within the 4 ms ENet's rounding leaves
  for (const std::uint32_t sample : {110u, 30u, 31u, 12u, 200u, 45u, 1u, 60u, 60u, 29u}) {
    enet.ack(sample);
    const auto estimate = estimator.update(enet.srtt, enet.rttvar);
    EXPECT_NEAR(static_cast<double>(estimate), static_cast<double>(sample), 2.0) << "sample " << sample;
  }

  abr::rtt_sample_estimator_t zero;
  EXPECT_EQ(zero.update(0, 0), 1u);
}

TEST(AbrFeedbackTests, RecoversEverySingleAcknowledgement) {
  for (std::uint32_t srtt = 1; srtt <= 150; ++srtt) {
    for (std::uint32_t rttvar = 0; rttvar <= 60; rttvar += 3) {
      for (std::uint32_t sample = 1; sample <= 400; ++sample) {
        enet_rtt_t enet {srtt, rttvar};
        auto estimator = primed(enet);
        enet.ack(sample);
        const auto estimate = static_cast<std::int64_t>(estimator.update(enet.srtt, enet.rttvar));
        ASSERT_LE(std::abs(estimate - static_cast<std::int64_t>(sample)), 2) << "srtt " << srtt << " rttvar " << rttvar << " sample " << sample;
      }
    }
  }
}

TEST(AbrFeedbackTests, SeveralAcksWhileTheQueueDrainsNeverGiveAnImpossibleRtt) {
  // S4 smoke run, t = 50.3 s: srtt 130 -> 113 and rttvar 8 -> 36 in one tick. Read as one
  // update this was 130 + 8 * -17 + 4 = -2 ms, clamped to a "valid" 1 ms sample that became the
  // 30 s base RTT. No single acknowledgement moves both values like that.
  abr::rtt_sample_estimator_t s4;
  s4.update(130, 8);
  EXPECT_EQ(s4.update(113, 36), 113u);
  // The next tick had one acknowledgement again: 113 -> 102, 36 -> 48 is a ~30 ms sample
  EXPECT_NEAR(static_cast<double>(s4.update(102, 48)), 30.0, 2.0);

  // A drain releases the delayed acknowledgements together, newest (shortest) last
  enet_rtt_t enet {130, 8};
  auto estimator = primed(enet);
  enet.ack_all({118, 75, 32});
  const auto estimate = estimator.update(enet.srtt, enet.rttvar);
  EXPECT_EQ(estimate, enet.srtt);
  EXPECT_GE(estimate, 32u);
}

TEST(AbrFeedbackTests, SeveralAcksWhileTheRttRisesDoNotOvershoot) {
  // S4 smoke run, t = 30.3 s: srtt 27 -> 55 and rttvar 8 -> 50 in one tick. Read as one update
  // this was a 247 ms sample, beyond the queue the link had; the next single-ack ticks gave
  // 140-150 ms.
  abr::rtt_sample_estimator_t s4;
  s4.update(27, 8);
  EXPECT_EQ(s4.update(55, 50), 55u);

  // A stall on the return path releases three acknowledgements at once: 280, 180 and 80 ms.
  // Read as one update this would be 30 + 8 * 48 - 4 = 410 ms, more than any of them.
  enet_rtt_t enet {30, 2};
  auto estimator = primed(enet);
  enet.ack_all({280, 180, 80});
  const auto estimate = estimator.update(enet.srtt, enet.rttvar);
  EXPECT_EQ(estimate, enet.srtt);
  EXPECT_LE(estimate, 280u);
}

TEST(AbrFeedbackTests, RandomAckBurstsStayWithinTheSamplesEnetHasSeen) {
  std::mt19937 rng {7};
  std::uniform_int_distribution<int> acks_per_tick {0, 4};
  enet_rtt_t enet {40, 10};
  auto estimator = primed(enet);
  std::uint32_t seen_min = enet.srtt;
  std::uint32_t seen_max = enet.srtt;
  int single = 0;
  int fallbacks = 0;
  for (int tick = 0; tick < 100'000; ++tick) {
    // A queue that fills and drains: base 20 ms plus up to 150 ms
    std::uniform_int_distribution<std::uint32_t> rtt {20, 20 + static_cast<std::uint32_t>(tick % 300 < 150 ? tick % 150 : 150 - tick % 150)};
    std::vector<std::uint32_t> samples(static_cast<std::size_t>(acks_per_tick(rng)));
    for (auto &sample : samples) {
      sample = rtt(rng);
      seen_min = std::min(seen_min, sample);
      seen_max = std::max(seen_max, sample);
    }
    enet.ack_all(samples);
    const auto estimate = estimator.update(enet.srtt, enet.rttvar);
    ASSERT_GE(estimate, 1u);
    if (samples.size() == 1) {
      ++single;
      ASSERT_LE(std::abs(static_cast<int>(estimate) - static_cast<int>(samples[0])), 2) << "tick " << tick;
    } else if (estimate == enet.srtt) {
      ++fallbacks;
    }
    if (samples.empty() || estimate == enet.srtt) {
      // The smoothed RTT is a weighted average of raw samples, so it never leaves their range
      ASSERT_GE(estimate, seen_min) << "tick " << tick;
      ASSERT_LE(estimate, seen_max) << "tick " << tick;
    }
  }
  EXPECT_GT(single, 10'000);
  EXPECT_GT(fallbacks, 10'000);
}

TEST(AbrFeedbackTests, PacingMatchesUpstreamWhenDisabled) {
  for (std::size_t blocksize : {1024u + 16u, 1292u, 1500u}) {
    const std::size_t upstream = std::giga::num * 80 / 100 / 1000 / blocksize / 8;
    EXPECT_EQ(abr::pacing_packets_per_ms(0, 18'000, blocksize), upstream);
  }
}

TEST(AbrFeedbackTests, PacingUsesConfiguredRateWithFloor) {
  // 100 Mbps with 1292-byte packets
  EXPECT_EQ(abr::pacing_packets_per_ms(100, 18'000, 1292), 100'000u / (1292 * 8));
  // Never below twice the session's wire ceiling (2 x 60 Mbps here)
  EXPECT_EQ(abr::pacing_packets_per_ms(50, 60'000, 1292), 120'000u / (1292 * 8));
  // At least one packet per millisecond
  EXPECT_EQ(abr::pacing_packets_per_ms(1, 0, 1'000'000), 1u);
}

TEST(AbrLinkTests, AppliesOnlyNewTargets) {
  abr::encoder_link_t link;
  int current = 15'000;
  int calls = 0;
  auto set = [&](int kbps) {
    ++calls;
    return kbps > 0;
  };

  EXPECT_EQ(abr::apply_encoder_target(link, current, set), abr::apply_result_e::none);
  link.target_kbps = 15'000;
  EXPECT_EQ(abr::apply_encoder_target(link, current, set), abr::apply_result_e::none);
  EXPECT_EQ(calls, 0);

  link.target_kbps = 12'000;
  EXPECT_EQ(abr::apply_encoder_target(link, current, set), abr::apply_result_e::applied);
  EXPECT_EQ(current, 12'000);
  EXPECT_EQ(link.applied_kbps.load(), 12'000);
  EXPECT_EQ(abr::apply_encoder_target(link, current, set), abr::apply_result_e::none);
  EXPECT_EQ(calls, 1);
}

TEST(AbrLinkTests, MarksUnsupportedOnceAndStops) {
  abr::encoder_link_t link;
  int current = 15'000;
  int calls = 0;
  auto reject = [&](int) {
    ++calls;
    return false;
  };

  link.target_kbps = 10'000;
  EXPECT_EQ(abr::apply_encoder_target(link, current, reject), abr::apply_result_e::unsupported);
  EXPECT_TRUE(link.unsupported.load());
  EXPECT_EQ(current, 15'000);

  link.target_kbps = 9'000;
  EXPECT_EQ(abr::apply_encoder_target(link, current, reject), abr::apply_result_e::none);
  EXPECT_EQ(calls, 1);
}

TEST(AbrSessionTests, MakeParamsFallsBackToConfiguredFec) {
  const auto defaults = abr::make_params(14'988, 2'000, 20, -1, -1);
  EXPECT_EQ(defaults.max_bitrate_kbps, 14'988);
  EXPECT_EQ(defaults.min_bitrate_kbps, 2'000);
  EXPECT_EQ(defaults.fec_configured, 20);
  EXPECT_EQ(defaults.fec_min, 20);
  EXPECT_EQ(defaults.fec_max, 20);

  const auto adaptive = abr::make_params(14'988, 50'000, 20, 10, 40);
  EXPECT_EQ(adaptive.min_bitrate_kbps, 14'988);
  EXPECT_EQ(adaptive.fec_min, 10);
  EXPECT_EQ(adaptive.fec_max, 40);

  const auto inverted = abr::make_params(0, 0, 20, 30, 10);
  EXPECT_EQ(inverted.max_bitrate_kbps, 1);
  EXPECT_EQ(inverted.min_bitrate_kbps, 1);
  EXPECT_EQ(inverted.fec_max, 30);
}

TEST(AbrSessionTests, MetricsFilePath) {
  EXPECT_EQ(abr::metrics_file_path("", 7, 1000), "");
  EXPECT_EQ(abr::metrics_file_path("/tmp/run.csv", 7, 1000), "/tmp/run.csv");
  EXPECT_EQ(std::filesystem::path {abr::metrics_file_path("/tmp/abr", 7, 1000)}, std::filesystem::path {"/tmp/abr"} / "abr_7_1000.csv");
}

TEST(AbrSessionTests, TicksPublishFecAndBitrateAndWriteMetrics) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_abr_session_test";  // NOSONAR(cpp:S5443): safe for tests
  std::filesystem::remove_all(dir);
  const auto file = dir / "metrics.csv";

  {
    abr::stream_state_t state {abr::make_params(14'988, 2'000, 20, 10, 40), file.string(), 42};
    EXPECT_EQ(state.fec_percentage(), 20);

    std::int64_t now = 1'000'000;
    ASSERT_TRUE(state.tick_due(now));
    state.tick(now, true, 30, 3);
    EXPECT_FALSE(state.tick_due(now + 10));
    EXPECT_TRUE(state.tick_due(now + abr::stream_state_t::tick_interval_ms));

    // Clean warm-up, then heavy loss (FEC reacts), then a growing queue (bitrate reacts)
    std::uint32_t srtt = 30;
    for (int i = 1; i <= 60; ++i) {
      now += abr::stream_state_t::tick_interval_ms;
      state.on_frame_sent(160, 160 * 1292);
      if (i > 30) {
        EXPECT_TRUE(state.on_fec_status(view(fec_status_payload(i, 8, 40, 8, 32, 0, 20))));
        state.on_rfi_request();
        state.on_idr_request();
      }
      if (i > 45) {
        srtt += 8;
      }
      state.tick(now, true, srtt, 5);
    }
    EXPECT_FALSE(state.on_fec_status("short"));

    EXPECT_GT(state.fec_percentage(), 20);
    EXPECT_GT(state.link()->target_kbps.load(), 0);
    EXPECT_LT(state.link()->target_kbps.load(), 14'988);

    // An encoder that cannot change its bitrate puts the controller back to the ceiling
    state.link()->unsupported = true;
    now += abr::stream_state_t::tick_interval_ms;
    const auto decision = state.tick(now, true, srtt, 5);
    EXPECT_EQ(decision.bitrate_kbps, 14'988);
    EXPECT_LE(state.fec_percentage(), 20);
  }

  std::ifstream in {file};
  ASSERT_TRUE(in.is_open());
  std::string line;
  std::getline(in, line);
  EXPECT_EQ(line, abr::metrics_csv_header());
  int rows = 0;
  while (std::getline(in, line)) {
    ++rows;
  }
  EXPECT_EQ(rows, 62);
  in.close();

  // Appending to an existing file does not repeat the header
  {
    abr::stream_state_t state {abr::make_params(14'988, 2'000, 20, -1, -1), file.string(), 43};
    state.tick(5'000, false, 0, 0);
  }
  std::ifstream again {file};
  int headers = 0;
  while (std::getline(again, line)) {
    headers += line == abr::metrics_csv_header() ? 1 : 0;
  }
  EXPECT_EQ(headers, 1);
  again.close();

  std::filesystem::remove_all(dir);
}

TEST(AbrSessionTests, DirectoryMetricsPathCreatesPerSessionFile) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_abr_session_dir_test";  // NOSONAR(cpp:S5443): safe for tests
  std::filesystem::remove_all(dir);
  {
    abr::stream_state_t state {abr::make_params(10'000, 2'000, 20, -1, -1), dir.string(), 77};
    state.tick(1'000, true, 20, 2);
  }
  int files = 0;
  for (const auto &entry : std::filesystem::directory_iterator {dir}) {
    EXPECT_TRUE(entry.path().filename().string().starts_with("abr_77_"));
    EXPECT_EQ(entry.path().extension(), ".csv");
    ++files;
  }
  EXPECT_EQ(files, 1);
  std::filesystem::remove_all(dir);
}

TEST(AbrSessionTests, NoMetricsPathWritesNothing) {
  abr::stream_state_t state {abr::make_params(10'000, 2'000, 20, -1, -1), "", 1};
  const auto decision = state.tick(1'000, true, 20, 2);
  EXPECT_EQ(decision.bitrate_kbps, 10'000);
  EXPECT_EQ(state.fec_percentage(), 20);
}
