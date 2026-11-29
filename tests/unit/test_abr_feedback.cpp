/**
 * @file tests/unit/test_abr_feedback.cpp
 * @brief Tests for ABR feedback parsing, the encoder link and the per-session runtime in src/abr.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// local includes
#include <src/abr/abr_feedback.h>
#include <src/abr/abr_link.h>
#include <src/abr/abr_session.h>
#include <src/network.h>

namespace stream {
  std::optional<std::pair<std::uint16_t, std::string_view>> parse_control_packet(const ENetPacket &packet);
  std::optional<std::pair<std::uint16_t, std::string_view>> split_encrypted_plaintext(const std::vector<std::uint8_t> &plaintext);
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
   * @brief Files in a directory whose names start with a prefix.
   *
   * @param dir Directory.
   * @param prefix File name prefix.
   * @return Matching paths.
   */
  std::vector<std::filesystem::path> files_with_prefix(const std::filesystem::path &dir, const std::string &prefix) {
    std::vector<std::filesystem::path> out;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator {dir, ec}) {
      if (entry.path().filename().string().starts_with(prefix)) {
        out.push_back(entry.path());
      }
    }
    return out;
  }

  /**
   * @brief Read a whole file into lines.
   *
   * @param file File.
   * @return Lines.
   */
  std::vector<std::string> read_lines(const std::filesystem::path &file) {
    std::ifstream in {file};
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
      lines.push_back(line);
    }
    return lines;
  }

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

TEST(AbrFeedbackTests, UnencryptedControlPacketYieldsTheFrameFecStatusPayload) {
  // An unencrypted ENet control message: little-endian type, then the payload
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

TEST(AbrFeedbackTests, DecryptedControlMessageYieldsTheFrameFecStatusPayload) {
  // An encrypted control message (SS_ENC_CONTROL_V2) decrypts to type, length, payload; the
  // handler gets the payload after both
  const auto payload = fec_status_payload(11, 2, 20, 4, 19, 3, 20);
  std::vector<std::uint8_t> plaintext {0x02, 0x55, static_cast<std::uint8_t>(payload.size()), 0x00};
  plaintext.insert(plaintext.end(), payload.begin(), payload.end());

  const auto message = stream::split_encrypted_plaintext(plaintext);
  ASSERT_TRUE(message);
  EXPECT_EQ(message->first, abr::frame_fec_status_type);
  const auto status = abr::parse_frame_fec_status(message->second);
  ASSERT_TRUE(status);
  EXPECT_EQ(status->frame_index, 11u);
  EXPECT_EQ(status->lost_packets(), 2u);

  // A truncated plaintext never reaches the handler; a short payload is rejected by the parser
  EXPECT_FALSE(stream::split_encrypted_plaintext({0x02, 0x55, 0x15}));
  plaintext.resize(4 + abr::frame_fec_status_size - 1);
  const auto short_message = stream::split_encrypted_plaintext(plaintext);
  ASSERT_TRUE(short_message);
  EXPECT_FALSE(abr::parse_frame_fec_status(short_message->second));
}

TEST(AbrFeedbackTests, CountersSaturateAndReportsAreCappedPerTick) {
  std::uint32_t counter = std::numeric_limits<std::uint32_t>::max() - 5;
  abr::add_saturating(counter, 3);
  EXPECT_EQ(counter, std::numeric_limits<std::uint32_t>::max() - 2);
  abr::add_saturating(counter, 10);
  EXPECT_EQ(counter, std::numeric_limits<std::uint32_t>::max());
  abr::add_saturating(counter, std::numeric_limits<std::uint32_t>::max());
  EXPECT_EQ(counter, std::numeric_limits<std::uint32_t>::max());

  // A flood of the largest possible reports: only the first max_fec_reports_per_tick count
  abr::frame_fec_status_t worst;
  worst.total_data_packets = 0xFFFF;
  worst.total_parity_packets = 0xFFFF;
  abr::feedback_accumulator_t acc;
  for (std::uint32_t i = 0; i < 3 * abr::max_fec_reports_per_tick; ++i) {
    acc.add_fec_status(worst);
  }
  abr::tick_input_t input;
  acc.drain_into(input);
  EXPECT_EQ(input.blocks_reported, abr::max_fec_reports_per_tick);
  EXPECT_EQ(input.blocks_unrecoverable, abr::max_fec_reports_per_tick);
  EXPECT_EQ(input.packets_lost, abr::max_fec_reports_per_tick * (2u * 0xFFFF));

  // The next tick counts again
  acc.add_fec_status(worst);
  acc.drain_into(input);
  EXPECT_EQ(input.blocks_reported, 1u);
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

TEST(AbrFeedbackTests, PacingHandlesAHugeClientBitrate) {
  // The wire ceiling is computed from the client's bitrate in 64 bits; it must not wrap
  const std::int64_t ceiling = static_cast<std::int64_t>(std::numeric_limits<int>::max()) * 355 / 100;
  const auto packets = abr::pacing_packets_per_ms(100, ceiling, 1292);
  EXPECT_EQ(packets, static_cast<std::size_t>(2 * static_cast<std::uint64_t>(ceiling) / (1292 * 8)));
  EXPECT_EQ(abr::pacing_packets_per_ms(100, -5, 1292), 100'000u / (1292 * 8));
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
  abr::apply_state_t state;
  int current = 15'000;
  int calls = 0;
  auto set = [&](int kbps) {
    ++calls;
    return kbps > 0;
  };

  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::none);
  link.target_kbps = 15'000;
  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::none);
  EXPECT_EQ(calls, 0);

  link.target_kbps = 12'000;
  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::applied);
  EXPECT_EQ(current, 12'000);
  EXPECT_EQ(link.applied_kbps.load(), 12'000);
  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::none);
  EXPECT_EQ(calls, 1);
}

TEST(AbrLinkTests, FirstFailureMarksUnsupportedAtTheInitialBitrate) {
  abr::encoder_link_t link;
  abr::apply_state_t state;
  int current = 15'000;
  int calls = 0;
  auto reject = [&](int) {
    ++calls;
    return false;
  };

  link.target_kbps = 10'000;
  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, reject), abr::apply_result_e::unsupported);
  EXPECT_TRUE(link.unsupported.load());
  EXPECT_EQ(current, 15'000);
  EXPECT_EQ(link.applied_kbps.load(), 15'000);

  link.target_kbps = 9'000;
  EXPECT_EQ(abr::apply_encoder_target(link, state, current, 15'000, reject), abr::apply_result_e::none);
  EXPECT_EQ(calls, 1);
}

TEST(AbrLinkTests, FailureAfterASuccessRetriesWithBackoffThenRestoresTheInitialBitrate) {
  abr::encoder_link_t link;
  abr::apply_state_t state;
  int current = 15'000;
  bool fail = false;
  std::vector<int> calls;
  auto set = [&](int kbps) {
    calls.push_back(kbps);
    return !fail || kbps == 15'000;  // the creation bitrate can still be restored
  };

  link.target_kbps = 8'000;
  ASSERT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::applied);
  ASSERT_EQ(current, 8'000);

  // From now on every change fails: retried after 15, 30, 60 frames, never latched early
  fail = true;
  link.target_kbps = 6'000;
  std::vector<int> attempts_at;
  abr::apply_result_e last = abr::apply_result_e::none;
  for (int frame = 0; frame < 200 && !link.unsupported.load(); ++frame) {
    const auto before = calls.size();
    last = abr::apply_encoder_target(link, state, current, 15'000, set);
    if (calls.size() != before) {
      attempts_at.push_back(frame);
    }
    if (!link.unsupported.load()) {
      EXPECT_EQ(current, 8'000) << "frame " << frame;
    }
  }
  ASSERT_EQ(attempts_at.size(), static_cast<std::size_t>(abr::apply_max_failures));
  EXPECT_EQ(attempts_at[1] - attempts_at[0], 16);
  EXPECT_EQ(attempts_at[2] - attempts_at[1], 31);
  EXPECT_EQ(attempts_at[3] - attempts_at[2], 61);

  // Then it gives up: back to the creation bitrate, confirmed by the encoder, and the link
  // reports where the encoder really is
  EXPECT_EQ(last, abr::apply_result_e::unsupported);
  EXPECT_EQ(calls.back(), 15'000);
  EXPECT_EQ(current, 15'000);
  EXPECT_EQ(link.applied_kbps.load(), 15'000);
}

TEST(AbrLinkTests, UnrestorableEncoderIsReportedAtItsLastAppliedBitrate) {
  abr::encoder_link_t link;
  abr::apply_state_t state;
  int current = 15'000;
  bool fail = false;
  auto set = [&](int) {
    return !fail;
  };

  link.target_kbps = 8'000;
  ASSERT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::applied);
  fail = true;
  link.target_kbps = 6'000;
  for (int frame = 0; frame < 200 && !link.unsupported.load(); ++frame) {
    abr::apply_encoder_target(link, state, current, 15'000, set);
  }
  ASSERT_TRUE(link.unsupported.load());
  EXPECT_EQ(current, 8'000);
  EXPECT_EQ(link.applied_kbps.load(), 8'000);
}

TEST(AbrLinkTests, ATransientFailureRecovers) {
  abr::encoder_link_t link;
  abr::apply_state_t state;
  int current = 15'000;
  int failures_left = 0;
  auto set = [&](int) {
    if (failures_left > 0) {
      --failures_left;
      return false;
    }
    return true;
  };

  link.target_kbps = 8'000;
  ASSERT_EQ(abr::apply_encoder_target(link, state, current, 15'000, set), abr::apply_result_e::applied);
  failures_left = 2;
  link.target_kbps = 6'000;
  int frames = 0;
  while (current != 6'000 && frames < 200) {
    abr::apply_encoder_target(link, state, current, 15'000, set);
    ++frames;
  }
  EXPECT_EQ(current, 6'000);
  EXPECT_FALSE(link.unsupported.load());
  EXPECT_EQ(link.applied_kbps.load(), 6'000);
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

TEST(AbrSessionTests, MakeParamsClampsAHugeClientBitrate) {
  const auto params = abr::make_params(std::numeric_limits<int>::max(), 2'000, 255, 0, 255);
  EXPECT_EQ(params.max_bitrate_kbps, abr::max_session_bitrate_kbps);
  EXPECT_EQ(abr::make_params(-5, 2'000, 20, -1, -1).max_bitrate_kbps, 1);

  // The controller works across the whole clamped range: no overflow in any reported value
  abr::controller_t controller {params, 0};
  abr::tick_input_t input;
  for (int i = 1; i <= 50; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 1'000'000;
    input.packets_lost = i > 30 ? 400'000 : 0;
    input.rtt_valid = true;
    input.rtt_sample_ms = i > 30 ? 300 : 20;
    input.srtt_ms = input.rtt_sample_ms;
    const auto d = controller.update(input);
    ASSERT_GE(d.bitrate_kbps, params.min_bitrate_kbps);
    ASSERT_LE(d.bitrate_kbps, params.max_bitrate_kbps);
    ASSERT_GT(d.wire_budget_kbps, 0);
    ASSERT_LE(d.wire_budget_kbps, static_cast<int>(controller.wire_max_kbps()) + 1);
  }
}

TEST(AbrSessionTests, MetricsFilePath) {
  EXPECT_EQ(abr::metrics_file_path("", 7, 1000), "");
  // A .csv path is a name pattern: every session still gets its own file
  EXPECT_EQ(std::filesystem::path {abr::metrics_file_path("/tmp/run.csv", 7, 1000)}, std::filesystem::path {"/tmp"} / "run_7_1000.csv");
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

    // An encoder that never applied a change is fixed at its initial bitrate, the ceiling
    state.link()->unsupported = true;
    now += abr::stream_state_t::tick_interval_ms;
    const auto decision = state.tick(now, true, srtt, 5);
    EXPECT_EQ(decision.bitrate_kbps, 14'988);
    EXPECT_LE(state.fec_percentage(), 20);
  }

  // The writer thread wrote every row after the header, to this session's own file
  const auto written = files_with_prefix(dir, "metrics_42_");
  ASSERT_EQ(written.size(), 1u);
  const auto lines = read_lines(written.front());
  ASSERT_FALSE(lines.empty());
  EXPECT_EQ(lines.front(), abr::metrics_csv_header());
  EXPECT_EQ(lines.size(), 63u);

  // A second session with the same path writes its own file, with its own header
  {
    abr::stream_state_t state {abr::make_params(14'988, 2'000, 20, -1, -1), file.string(), 43};
    state.tick(5'000, false, 0, 0);
  }
  const auto second = files_with_prefix(dir, "metrics_43_");
  ASSERT_EQ(second.size(), 1u);
  const auto second_lines = read_lines(second.front());
  ASSERT_EQ(second_lines.size(), 2u);
  EXPECT_EQ(second_lines.front(), abr::metrics_csv_header());
  EXPECT_EQ(read_lines(written.front()).size(), 63u);

  std::filesystem::remove_all(dir);
}

TEST(AbrSessionTests, FixedEncoderAfterAFailedChangeReportsTheAppliedBitrate) {
  abr::stream_state_t state {abr::make_params(14'988, 2'000, 20, 10, 40), "", 44};
  std::int64_t now = 1'000;
  state.tick(now, true, 30, 3);

  // The encoder applied 8 Mbps, then a later change kept failing and the link gave up there
  state.link()->applied_kbps = 8'000;
  state.link()->unsupported = true;
  now += abr::stream_state_t::tick_interval_ms;
  const auto decision = state.tick(now, true, 30, 3);
  EXPECT_EQ(decision.bitrate_kbps, 8'000);
  // FEC is sized from 8 Mbps: up to the wire ceiling (14 988 x 1.2), within abr_fec_max
  EXPECT_LE(decision.bitrate_kbps * (100 + decision.fec_percentage), 14'988 * 120);
  EXPECT_EQ(decision.wire_budget_kbps, 8'000 * 140 / 100);
}

TEST(AbrSessionTests, MetricsWriterRefusesANonRegularTarget) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_abr_writer_dir_test";  // NOSONAR(cpp:S5443): safe for tests
  std::filesystem::remove_all(dir);
  const auto target = dir / "taken.csv";
  std::filesystem::create_directories(target);  // a directory where the file would go
  {
    abr::metrics_writer_t writer {target.string()};
    int accepted = 0;
    for (int i = 0; i < 200; ++i) {
      accepted += writer.push("1,2,3") ? 1 : 0;
      std::this_thread::sleep_for(std::chrono::milliseconds {1});
    }
    EXPECT_LT(accepted, 200);
    EXPECT_GT(writer.dropped(), 0u);
  }
  EXPECT_TRUE(std::filesystem::is_directory(target));
  EXPECT_TRUE(std::filesystem::is_empty(target));
  std::filesystem::remove_all(dir);
}

TEST(AbrSessionTests, MetricsWriterStopsAtItsSizeCap) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_abr_writer_cap_test";  // NOSONAR(cpp:S5443): safe for tests
  std::filesystem::remove_all(dir);
  const auto file = dir / "capped.csv";
  const std::string row(99, 'x');  // 100 bytes with the newline
  std::uint64_t dropped = 0;
  {
    abr::metrics_writer_t writer {file.string(), 10'000, abr::metrics_csv_header().size() + 1 + 10 * 100};
    for (int i = 0; i < 50; ++i) {
      writer.push(row);
    }
    // Rows past the cap are dropped by the writer thread; the destructor drains the queue
    std::this_thread::sleep_for(std::chrono::milliseconds {50});
    dropped = writer.dropped();
  }
  EXPECT_EQ(read_lines(file).size(), 11u);
  EXPECT_LE(std::filesystem::file_size(file), abr::metrics_csv_header().size() + 1 + 10 * 100);
  EXPECT_GE(dropped, 1u);
  std::filesystem::remove_all(dir);
}

TEST(AbrSessionTests, MetricsWriterDropsAndCountsWhenTheQueueIsFull) {
  const auto dir = std::filesystem::temp_directory_path() / "sunshine_abr_writer_queue_test";  // NOSONAR(cpp:S5443): safe for tests
  std::filesystem::remove_all(dir);
  const auto file = dir / "queue.csv";
  std::uint64_t pushed = 0;
  std::uint64_t dropped = 0;
  {
    // A one-row queue: a burst faster than the writer drains must drop, never block
    abr::metrics_writer_t writer {file.string(), 1};
    for (int i = 0; i < 10'000; ++i) {
      pushed += writer.push(std::to_string(i)) ? 1 : 0;
    }
    dropped = writer.dropped();
  }
  EXPECT_EQ(pushed + dropped, 10'000u);
  EXPECT_GT(dropped, 0u);
  EXPECT_EQ(read_lines(file).size(), pushed + 1);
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
