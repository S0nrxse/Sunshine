/**
 * @file src/abr/abr_feedback.cpp
 * @brief Definitions for parsing and aggregating client network feedback for ABR.
 */
// standard includes
#include <algorithm>

// local includes
#include "abr_feedback.h"

namespace abr {

  namespace {
    /**
     * @brief Read a big-endian 16-bit value.
     *
     * @param p Pointer to two bytes.
     * @return Decoded value.
     */
    std::uint16_t read_be16(const unsigned char *p) {
      return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
    }

    /**
     * @brief Read a big-endian 32-bit value.
     *
     * @param p Pointer to four bytes.
     * @return Decoded value.
     */
    std::uint32_t read_be32(const unsigned char *p) {
      return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
             (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
    }

    /**
     * @brief Read a little-endian 32-bit value.
     *
     * @param p Pointer to four bytes.
     * @return Decoded value.
     */
    std::uint32_t read_le32(const unsigned char *p) {
      return (static_cast<std::uint32_t>(p[3]) << 24) | (static_cast<std::uint32_t>(p[2]) << 16) |
             (static_cast<std::uint32_t>(p[1]) << 8) | static_cast<std::uint32_t>(p[0]);
    }
  }  // namespace

  bool frame_fec_status_t::unrecoverable() const {
    return static_cast<std::uint32_t>(received_data_packets) + received_parity_packets < total_data_packets;
  }

  std::uint32_t frame_fec_status_t::lost_packets() const {
    const std::uint32_t total = static_cast<std::uint32_t>(total_data_packets) + total_parity_packets;
    const std::uint32_t received = static_cast<std::uint32_t>(received_data_packets) + received_parity_packets;
    if (unrecoverable()) {
      return total > received ? total - received : 0;
    }
    return std::min<std::uint32_t>(missing_packets_before_highest_received, total);
  }

  std::optional<frame_fec_status_t> parse_frame_fec_status(std::string_view payload) {
    if (payload.size() < frame_fec_status_size) {
      return std::nullopt;
    }

    const auto *p = reinterpret_cast<const unsigned char *>(payload.data());
    frame_fec_status_t status;
    status.frame_index = read_be32(p);
    status.highest_received_sequence_number = read_be16(p + 4);
    status.next_contiguous_sequence_number = read_be16(p + 6);
    status.missing_packets_before_highest_received = read_be16(p + 8);
    status.total_data_packets = read_be16(p + 10);
    status.total_parity_packets = read_be16(p + 12);
    status.received_data_packets = read_be16(p + 14);
    status.received_parity_packets = read_be16(p + 16);
    status.fec_percentage = p[18];
    status.multi_fec_block_index = p[19];
    status.multi_fec_block_count = p[20];
    return status;
  }

  std::optional<std::pair<std::uint32_t, std::uint32_t>> parse_rfi_request(std::string_view payload) {
    if (payload.size() < 12) {
      return std::nullopt;
    }

    const auto *p = reinterpret_cast<const unsigned char *>(payload.data());
    return std::make_pair(read_le32(p), read_le32(p + 8));
  }

  void feedback_accumulator_t::add_fec_status(const frame_fec_status_t &status) {
    packets_lost_ += status.lost_packets();
    ++blocks_reported_;
    if (status.unrecoverable()) {
      ++blocks_unrecoverable_;
    }
  }

  void feedback_accumulator_t::add_rfi_request() {
    ++rfi_requests_;
  }

  void feedback_accumulator_t::add_idr_request() {
    ++idr_requests_;
  }

  void feedback_accumulator_t::drain_into(tick_input_t &input) {
    input.packets_lost = packets_lost_;
    input.blocks_reported = blocks_reported_;
    input.blocks_unrecoverable = blocks_unrecoverable_;
    input.rfi_requests = rfi_requests_;
    input.idr_requests = idr_requests_;
    *this = {};
  }

  std::uint32_t rtt_sample_estimator_t::update(std::uint32_t srtt_ms, std::uint32_t rttvar_ms) {
    const auto smoothed = std::clamp<std::uint32_t>(srtt_ms, 1, 60'000);
    const auto previous = previous_;
    previous_ = std::make_pair(srtt_ms, rttvar_ms);
    if (!previous || *previous == *previous_) {
      // First reading, or no acknowledgement since the last one
      return smoothed;
    }

    // Find d = |sample - previous srtt| such that one ENet update gives both new values:
    // ceil(d / 8) == |srtt change| and ceil(d / 4) == rttvar - (rttvar_prev - ceil(rttvar_prev / 4))
    const auto srtt_prev = static_cast<std::int64_t>(previous->first);
    const auto rttvar_prev = static_cast<std::int64_t>(previous->second);
    const auto change = static_cast<std::int64_t>(srtt_ms) - srtt_prev;
    const auto steps = change < 0 ? -change : change;
    const auto quarters = static_cast<std::int64_t>(rttvar_ms) - (rttvar_prev - (rttvar_prev + 3) / 4);

    auto lo = std::max<std::int64_t>({0, 8 * steps - 7, 4 * quarters - 3});
    auto hi = std::min<std::int64_t>(8 * steps, 4 * quarters);
    if (change < 0) {
      // ENet never records a sample below 1 ms
      hi = std::min<std::int64_t>(hi, srtt_prev - 1);
    }
    if (lo > hi) {
      // Several acknowledgements (or none that ENet's arithmetic allows): the combined change
      // cannot be scaled back into one sample, so fall back to the smoothed value
      return smoothed;
    }

    const auto d = (lo + hi) / 2;
    const auto sample = change < 0 ? srtt_prev - d : srtt_prev + d;
    return static_cast<std::uint32_t>(std::clamp<std::int64_t>(sample, 1, 60'000));
  }

  std::size_t pacing_packets_per_ms(int pacing_mbps, int wire_ceiling_kbps, std::size_t blocksize) {
    const std::uint64_t bits_per_packet = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(blocksize) * 8);

    std::uint64_t bits_per_ms;
    if (pacing_mbps <= 0) {
      // Upstream: around 80% of 1 Gbps
      bits_per_ms = 1'000'000'000ull * 80 / 100 / 1000;
    } else {
      bits_per_ms = std::max<std::uint64_t>(static_cast<std::uint64_t>(pacing_mbps) * 1000, 2ull * std::max(wire_ceiling_kbps, 0));
    }

    return static_cast<std::size_t>(std::max<std::uint64_t>(1, bits_per_ms / bits_per_packet));
  }

}  // namespace abr
