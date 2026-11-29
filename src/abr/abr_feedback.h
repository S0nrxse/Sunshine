/**
 * @file src/abr/abr_feedback.h
 * @brief Declarations for parsing and aggregating client network feedback for ABR.
 *
 * Everything here is pure and dependency-free so it can be unit-tested without a
 * running stream.
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

// local includes
#include "abr_controller.h"

namespace abr {

  /**
   * @brief Control-stream packet type of `SS_FRAME_FEC_STATUS` (client to host).
   *
   * The same value is used host to client for "Set RGB LED"; the direction tells them apart.
   */
  constexpr std::uint16_t frame_fec_status_type = 0x5502;

  /**
   * @brief Size of the packed `SS_FRAME_FEC_STATUS` payload in bytes.
   */
  constexpr std::size_t frame_fec_status_size = 21;

  /**
   * @brief Decoded `SS_FRAME_FEC_STATUS` message (moonlight-common-c `Video.h`).
   *
   * One message describes one FEC block of one frame. The client sends it only for
   * blocks that needed FEC recovery or were dropped.
   */
  struct frame_fec_status_t {
    std::uint32_t frame_index = 0;  ///< Frame number.
    std::uint16_t highest_received_sequence_number = 0;  ///< Highest RTP sequence number received for the block.
    std::uint16_t next_contiguous_sequence_number = 0;  ///< Next expected in-order RTP sequence number.
    std::uint16_t missing_packets_before_highest_received = 0;  ///< Gaps below the highest received sequence number.
    std::uint16_t total_data_packets = 0;  ///< Data shards in the block.
    std::uint16_t total_parity_packets = 0;  ///< Parity shards in the block.
    std::uint16_t received_data_packets = 0;  ///< Data shards received.
    std::uint16_t received_parity_packets = 0;  ///< Parity shards received.
    std::uint8_t fec_percentage = 0;  ///< FEC percentage the block was sent with.
    std::uint8_t multi_fec_block_index = 0;  ///< Index of this block within the frame.
    std::uint8_t multi_fec_block_count = 0;  ///< Number of FEC blocks in the frame.

    /**
     * @brief Whether the block could not be reconstructed.
     *
     * @return `true` if fewer shards arrived than there are data shards.
     */
    bool unrecoverable() const;

    /**
     * @brief Estimate how many packets of the block were lost.
     *
     * A dropped block is reported once the next block starts arriving, so every
     * shard that did not arrive is counted. A recovered block is reported as soon as
     * recovery succeeds, while trailing parity may still be in flight, so only the
     * gaps below the highest received sequence number are counted.
     *
     * @return Lost packets.
     */
    std::uint32_t lost_packets() const;
  };

  /**
   * @brief Decode a big-endian `SS_FRAME_FEC_STATUS` payload.
   *
   * @param payload Control message payload (after the type and length header).
   * @return Decoded message, or `std::nullopt` if the payload is too short.
   */
  std::optional<frame_fec_status_t> parse_frame_fec_status(std::string_view payload);

  /**
   * @brief Add without wrapping past the 32-bit maximum.
   *
   * @param counter Counter to increase.
   * @param value Amount.
   */
  void add_saturating(std::uint32_t &counter, std::uint32_t value);

  /**
   * @brief Most FEC status reports counted per controller tick.
   *
   * The client reports only blocks that needed recovery or were dropped: at most a few FEC
   * blocks per frame, a few frames per 100 ms tick. Further reports in the same tick are
   * ignored, so a misbehaving client cannot inflate the counters.
   */
  constexpr std::uint32_t max_fec_reports_per_tick = 1024;

  /**
   * @brief Collects feedback between controller ticks.
   *
   * Counters saturate instead of wrapping.
   *
   * Used from a single thread (the control-stream thread).
   */
  class feedback_accumulator_t {
  public:
    /**
     * @brief Record an FEC status message.
     *
     * @param status Decoded message.
     */
    void add_fec_status(const frame_fec_status_t &status);

    /**
     * @brief Record a reference frame invalidation request.
     */
    void add_rfi_request();

    /**
     * @brief Record an IDR frame request.
     */
    void add_idr_request();

    /**
     * @brief Move the collected feedback into a tick input and reset.
     *
     * @param input Tick input whose feedback fields are filled in.
     */
    void drain_into(tick_input_t &input);

  private:
    std::uint32_t packets_lost_ = 0;  ///< Lost packets since the last drain.
    std::uint32_t blocks_reported_ = 0;  ///< Reported blocks since the last drain.
    std::uint32_t blocks_unrecoverable_ = 0;  ///< Unrecoverable blocks since the last drain.
    std::uint32_t rfi_requests_ = 0;  ///< RFI requests since the last drain.
    std::uint32_t idr_requests_ = 0;  ///< IDR requests since the last drain.
  };

  /**
   * @brief Recovers raw RTT samples from ENet's smoothed RTT and RTT variance.
   *
   * ENet keeps only a smoothed RTT and its variance. Each acknowledgement with raw sample
   * `s` does (`enet_protocol_handle_acknowledge()`, `d = |s - srtt|`):
   *
   * - `rttvar -= ceil(rttvar / 4)`, then `rttvar += ceil(d / 4)`
   * - `srtt` moves `ceil(d / 8)` towards `s`
   *
   * With one host ping per controller tick there is normally one acknowledgement between
   * reads. Then the change of both values pins `d` to a range at most 4 ms wide, and the
   * sample is recovered without ENet's smoothing lag (about 0.8 s at 10 samples per second).
   *
   * Several acknowledgements can land between two reads, for example when a queue drains
   * and the delayed acknowledgements arrive together. Reading their combined change as one
   * update scales it by 8 and overshoots, downwards to an impossible RTT or upwards to false
   * congestion. Such a tick is recognized because no single update explains both the RTT
   * and the variance change. The estimator then returns the smoothed RTT, which always lies
   * between the smallest and the largest raw sample ENet has seen, so it can never undercut
   * the path's minimum RTT. The next single-update tick gives an exact sample again.
   */
  class rtt_sample_estimator_t {
  public:
    /**
     * @brief Feed ENet's current smoothed RTT and variance and get the latest raw sample.
     *
     * @param srtt_ms ENet `roundTripTime`.
     * @param rttvar_ms ENet `roundTripTimeVariance`, read together with `srtt_ms`.
     * @return Recovered raw RTT sample when exactly one acknowledgement explains the change,
     *         otherwise the smoothed RTT (also when nothing changed). At least 1 ms.
     */
    std::uint32_t update(std::uint32_t srtt_ms, std::uint32_t rttvar_ms);

  private:
    std::optional<std::pair<std::uint32_t, std::uint32_t>> previous_;  ///< Smoothed RTT and variance at the previous call.
  };

  /**
   * @brief Packets the video sender may send per millisecond.
   *
   * With `pacing_mbps` of 0 this returns the upstream value (about 80% of 1 Gbps).
   * Otherwise the pacing rate is `pacing_mbps`, but never below twice the session's
   * wire ceiling so that an average frame always leaves within half a frame interval.
   *
   * @param pacing_mbps Configured `noah_pacing_mbps`.
   * @param wire_ceiling_kbps Session wire ceiling (video plus FEC).
   * @param blocksize Bytes per video packet on the wire.
   * @return Packets per millisecond, at least 1.
   */
  std::size_t pacing_packets_per_ms(int pacing_mbps, std::int64_t wire_ceiling_kbps, std::size_t blocksize);

}  // namespace abr
