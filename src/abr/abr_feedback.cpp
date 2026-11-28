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

  std::uint32_t rtt_sample_estimator_t::update(std::uint32_t srtt_ms) {
    if (!previous_) {
      previous_ = srtt_ms;
      return std::max<std::uint32_t>(srtt_ms, 1);
    }

    // ENet moves the smoothed RTT by ceil(diff / 8), so a change of d means |diff| is in
    // [8|d| - 7, 8|d|]; use the middle of that range
    const auto previous = static_cast<std::int64_t>(*previous_);
    const auto change = static_cast<std::int64_t>(srtt_ms) - previous;
    const auto sample = previous + 8 * change - (change > 0 ? 4 : change < 0 ? -4 :
                                                                               0);
    previous_ = srtt_ms;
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
