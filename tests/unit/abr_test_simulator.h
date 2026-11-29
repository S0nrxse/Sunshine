/**
 * @file tests/unit/abr_test_simulator.h
 * @brief Deterministic network simulator that drives the ABR controller in unit tests.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <random>
#include <utility>
#include <vector>

// local includes
#include <src/abr/abr_controller.h>
#include <src/abr/abr_feedback.h>

namespace abr_test {

  /**
   * @brief One simulated network path, evaluated every tick.
   */
  struct link_t {
    std::function<double(std::int64_t)> capacity_kbps = [](std::int64_t) {
      return 1e9;
    };  ///< Bottleneck capacity at a time.
    double base_rtt_ms = 30.0;  ///< Propagation RTT.
    double queue_ms = 150.0;  ///< Bottleneck queue depth in milliseconds of capacity.
    std::function<double(std::int64_t, std::mt19937 &)> random_loss = [](std::int64_t, std::mt19937 &) {
      return 0.0;
    };  ///< Random (non-congestive) loss probability for a tick.
    std::function<double(std::int64_t, std::mt19937 &)> extra_delay_ms = [](std::int64_t, std::mt19937 &) {
      return 0.0;
    };  ///< Extra delay (jitter or Wi-Fi spikes) for a tick.
  };

  /**
   * @brief How the encoder's output follows the controller (all off: output is exactly the target).
   *
   * Calibrated on the A/B's P4 runs (`noah/bench/results/ab-20261129.md`, session
   * `20261129-031636-measured`, `abr` arm), see `realistic_encoder()`.
   */
  struct encoder_model_t {
    double overhead = 1.0;  ///< Wire bits per encoder bit times (1 + FEC): RTP and FEC headers, audio.
    int lag_ticks = 0;  ///< Ticks before a new encoder bitrate shows in the output.
    double recovery_overshoot = 0.0;  ///< Extra output while lost frames are being recovered (RFI frames are larger).
    std::int64_t recovery_ms = 0;  ///< How long after an unrecoverable loss the overshoot lasts.
  };

  /**
   * @brief The encoder as measured on the gaming PC.
   *
   * In the A/B's P4 runs (FEC 10%):
   * - before the drop, 14 988 kbps of video put 17.2-17.7 Mbps on the wire against 16.5 expected
   *   (overhead 1.06);
   * - after a cut, packets per tick fell one tick later;
   * - while the queue overflowed, the client sent 6-7 RFI requests per tick for 0.8 s, and the
   *   encoder put out 156-182 packets per tick (16-19 Mbps) against a 15.3 Mbps target, about +20%.
   *
   * With `enet_rtt` on and this model, the `noah/main` controller (FEC 10-40%) gives, over 20 seeds:
   * - P4 excess RTT p95 (bench method) 89 ms [44-91], measured 65 / 99 / 109 ms;
   * - encoder back to 90% after 4.7 s [2.4-4.7], measured 2.1-5.5 s.
   * It cuts later (+0.5 s against +0.08-0.17 s) and deeper (lowest 4 499 against 5 722-6 810 kbps).
   *
   * @return Model.
   */
  inline encoder_model_t realistic_encoder() {
    return encoder_model_t {1.06, 1, 0.2, 500};
  }

  /**
   * @brief State of the simulation after one tick.
   */
  struct step_t {
    std::int64_t t;  ///< Tick time.
    abr::tick_input_t input;  ///< Input given to the controller.
    abr::decision_t decision;  ///< Controller decision.
    double queue_delay_ms;  ///< True queueing delay at the bottleneck.
    std::uint32_t lost;  ///< Packets lost on this tick (reported on the next one).
    int acks = 0;  ///< ENet acknowledgements processed on this tick (`enet_rtt` mode only).
    std::uint32_t client_rtt_ms = 0;  ///< The client's ENet smoothed RTT after this tick: what the bench records once per second.
    double path_rtt_ms = 0.0;  ///< RTT a packet sent on this tick sees (propagation, queue, extra delay).
  };

  /**
   * @brief Closed-loop simulation: the controller's output sets the send rate.
   */
  class simulator_t {
  public:
    static constexpr std::int64_t tick_ms = 100;  ///< Tick length.
    static constexpr double packet_bits = 1292.0 * 8.0;  ///< Wire bits per video packet.

    /**
     * @brief Create a simulation.
     *
     * @param params Controller parameters.
     * @param link Network path.
     * @param seed Random seed.
     */
    simulator_t(const abr::params_t &params, link_t link, unsigned seed = 1):
        controller {params, 0},
        link_ {std::move(link)},
        rng_ {seed} {
    }

    /**
     * @brief Run for a duration.
     *
     * @param duration_ms Milliseconds to simulate.
     */
    void run(std::int64_t duration_ms) {
      const auto end = now_ + duration_ms;
      while (now_ < end) {
        step();
      }
    }

    /**
     * @brief Simulate one tick.
     *
     * @return The tick's state.
     */
    const step_t &step() {
      now_ += tick_ms;

      // The encoder applies a new bitrate `lag_ticks` later, and overshoots while recovering lost frames
      encoder_targets_.push_back(controller.bitrate_kbps());
      while (encoder_targets_.size() > static_cast<std::size_t>(std::max(0, encoder.lag_ticks)) + 1) {
        encoder_targets_.pop_front();
      }
      double wire_kbps = encoder_targets_.front() * (100.0 + controller.fec_percentage()) / 100.0 * encoder.overhead;
      if (last_unrecoverable_ >= 0 && now_ - last_unrecoverable_ <= encoder.recovery_ms) {
        wire_kbps *= 1.0 + encoder.recovery_overshoot;
      }
      const double capacity = std::max(1.0, link_.capacity_kbps(now_));
      const double bits_in = wire_kbps * tick_ms;
      const double queue_limit = capacity * link_.queue_ms;

      const double queue_bits_before = queue_bits_;
      queue_bits_ += bits_in - capacity * tick_ms;
      double overflow = 0.0;
      if (queue_bits_ > queue_limit) {
        overflow = queue_bits_ - queue_limit;
        queue_bits_ = queue_limit;
      }
      queue_bits_ = std::max(0.0, queue_bits_);

      const auto packets = static_cast<std::uint32_t>(std::lround(bits_in / packet_bits));
      const double p = std::clamp(link_.random_loss(now_, rng_), 0.0, 1.0);
      std::binomial_distribution<std::uint32_t> random_loss {packets, p};
      const auto overflow_packets = static_cast<std::uint32_t>(std::lround(overflow / packet_bits));
      const auto lost = std::min(packets, random_loss(rng_) + overflow_packets);
      // More loss in a tick than FEC covers: frames are lost and the client asks for recovery
      if (packets && static_cast<double>(lost) / packets > controller.fec_percentage() / (100.0 + controller.fec_percentage())) {
        last_unrecoverable_ = now_;
      }

      const double queue_delay = queue_bits_ / capacity;
      const double rtt = link_.base_rtt_ms + queue_delay + link_.extra_delay_ms(now_, rng_);
      if (srtt_ < 0) {
        srtt_ = rtt;
        rttvar_ = rtt / 2;
      } else {
        // ENet smoothing: gain 1/8 for the RTT and 1/4 for the variance
        rttvar_ += (std::abs(rtt - srtt_) - rttvar_) / 4.0;
        srtt_ += (rtt - srtt_) / 8.0;
      }

      int acks = 0;
      if (enet_rtt) {
        acks = enet_tick(queue_bits_before + bits_in - overflow - queue_bits_, capacity);
      }

      abr::tick_input_t input;
      input.now_ms = now_;
      input.packets_sent = packets;
      input.bytes_sent = static_cast<std::uint64_t>(packets) * 1292;
      input.packets_lost = pending_lost_;
      input.blocks_reported = pending_lost_ ? 1 : 0;
      input.blocks_unrecoverable = 0;
      input.rtt_valid = true;
      input.rtt_sample_ms = static_cast<std::uint32_t>(std::lround(std::max(1.0, rtt)));
      input.srtt_ms = static_cast<std::uint32_t>(std::lround(srtt_));
      input.rttvar_ms = static_cast<std::uint32_t>(std::lround(rttvar_));
      if (enet_rtt) {
        // What Sunshine does: ENet's smoothed values through the raw-sample estimator
        input.rtt_valid = enet_srtt_ > 0;
        input.srtt_ms = enet_srtt_;
        input.rttvar_ms = enet_rttvar_;
        input.rtt_sample_ms = input.rtt_valid ? estimator_.update(enet_srtt_, enet_rttvar_) : 0;

        // The client notices a loss when the following packets arrive (after the queue they
        // wait in and the path), then batches its FEC status reports for up to 100 ms
        if (lost) {
          const double batch = std::uniform_real_distribution<double> {0.0, 100.0}(rng_);
          reports_.emplace_back(static_cast<double>(now_) + queue_delay + link_.base_rtt_ms + batch, lost);
        }
        std::uint32_t due = 0;
        for (auto it = reports_.begin(); it != reports_.end();) {
          if (it->first <= static_cast<double>(now_)) {
            due += it->second;
            it = reports_.erase(it);
          } else {
            ++it;
          }
        }
        input.packets_lost = due;
        input.blocks_reported = due ? 1 : 0;
      }
      pending_lost_ = lost;

      // The client pings every 100 ms; the acknowledgement comes back through the bottleneck
      // queue, and ENet smooths it (integer arithmetic, gain 1/8)
      const auto client_sample = static_cast<std::uint32_t>(std::lround(std::max(1.0, rtt)));
      if (client_srtt_ == 0) {
        client_srtt_ = client_sample;
        client_rttvar_ = (client_sample + 1) / 2;
      } else {
        client_rttvar_ -= (client_rttvar_ + 3) / 4;
        const auto diff = client_sample >= client_srtt_ ? client_sample - client_srtt_ : client_srtt_ - client_sample;
        client_rttvar_ += (diff + 3) / 4;
        client_srtt_ = client_sample >= client_srtt_ ? client_srtt_ + (diff + 7) / 8 : client_srtt_ - (diff + 7) / 8;
      }

      history.push_back(step_t {now_, input, controller.update(input), queue_delay, lost, acks, client_srtt_, rtt});
      return history.back();
    }

    /**
     * @brief Count bitrate changes in a time range.
     *
     * @param from Start time (inclusive).
     * @param to End time (exclusive).
     * @return Number of bitrate changes.
     */
    int bitrate_changes(std::int64_t from, std::int64_t to) const {
      return static_cast<int>(std::count_if(history.begin(), history.end(), [&](const step_t &s) {
        return s.t >= from && s.t < to && s.decision.bitrate_changed;
      }));
    }

    /**
     * @brief First tick time in a range where a predicate holds.
     *
     * @param from Start time.
     * @param pred Predicate.
     * @return Time, or -1 if never.
     */
    std::int64_t first_time(std::int64_t from, const std::function<bool(const step_t &)> &pred) const {
      for (const auto &s : history) {
        if (s.t >= from && pred(s)) {
          return s.t;
        }
      }
      return -1;
    }

    abr::controller_t controller;  ///< Controller under test.
    std::vector<step_t> history;  ///< Every simulated tick.

    /**
     * @brief Model the host's RTT as Sunshine sees it instead of giving the controller exact samples.
     *
     * The host sends one ENet ping per tick. Pings wait in the bottleneck queue behind the video
     * (FIFO), and their acknowledgements update ENet's integer smoothed RTT and variance when they
     * arrive. A draining queue releases several acknowledgements within one tick, as on a real
     * link. The controller gets `abr::rtt_sample_estimator_t`'s output, like `stream_state_t`.
     * Loss reports are delayed as the client's are: queueing delay plus path RTT plus up to
     * one 100 ms report batch.
     */
    bool enet_rtt = false;

    encoder_model_t encoder;  ///< Encoder behavior (default: output exactly the target).

  private:
    /**
     * @brief Host ping waiting in the bottleneck queue.
     */
    struct queued_ping_t {
      double sent;  ///< Send time.
      double position;  ///< Cumulative served bits at which it leaves the queue.
    };

    /**
     * @brief Acknowledgement on its way back to the host.
     */
    struct ack_t {
      double arrival;  ///< Arrival time at the host.
      double sent;  ///< Send time of the ping.
    };

    /**
     * @brief Apply one acknowledgement exactly as ENet does (`enet_protocol_handle_acknowledge()`).
     *
     * @param rtt Raw RTT sample.
     */
    void enet_acknowledge(std::uint32_t rtt) {
      rtt = std::max<std::uint32_t>(rtt, 1);
      if (enet_srtt_ == 0) {
        enet_srtt_ = rtt;
        enet_rttvar_ = (rtt + 1) / 2;
        return;
      }
      enet_rttvar_ -= (enet_rttvar_ + 3) / 4;
      if (rtt >= enet_srtt_) {
        const auto diff = rtt - enet_srtt_;
        enet_rttvar_ += (diff + 3) / 4;
        enet_srtt_ += (diff + 7) / 8;
      } else {
        const auto diff = enet_srtt_ - rtt;
        enet_rttvar_ += (diff + 3) / 4;
        enet_srtt_ -= (diff + 7) / 8;
      }
    }

    /**
     * @brief Move host pings through the queue, deliver due acknowledgements and send the next ping.
     *
     * @param served_bits Bits the bottleneck served during this tick.
     * @param capacity Bottleneck capacity during this tick (kbps, i.e. bits per ms).
     * @return Acknowledgements processed on this tick.
     */
    int enet_tick(double served_bits, double capacity) {
      const double tick_start = static_cast<double>(now_ - tick_ms);
      const double served_start = served_bits_;
      served_bits_ += std::max(0.0, served_bits);

      while (!pings_.empty() && pings_.front().position <= served_bits_ + 1e-6) {
        const auto ping = pings_.front();
        pings_.pop_front();
        const double left = std::max(ping.sent, tick_start + std::max(0.0, ping.position - served_start) / capacity);
        acks_.push_back(ack_t {left + link_.base_rtt_ms + link_.extra_delay_ms(static_cast<std::int64_t>(ping.sent), rng_), ping.sent});
      }

      std::sort(acks_.begin(), acks_.end(), [](const ack_t &a, const ack_t &b) {
        return a.arrival < b.arrival;
      });
      int processed = 0;
      while (!acks_.empty() && acks_.front().arrival <= static_cast<double>(now_)) {
        enet_acknowledge(static_cast<std::uint32_t>(std::lround(acks_.front().arrival - acks_.front().sent)));
        acks_.erase(acks_.begin());
        ++processed;
      }

      pings_.push_back(queued_ping_t {static_cast<double>(now_), served_bits_ + queue_bits_});
      return processed;
    }

    link_t link_;  ///< Network path.
    std::mt19937 rng_;  ///< Random source.
    std::int64_t now_ = 0;  ///< Current time.
    double queue_bits_ = 0.0;  ///< Bottleneck queue occupancy.
    double srtt_ = -1.0;  ///< Smoothed RTT.
    double rttvar_ = 0.0;  ///< RTT variance.
    std::uint32_t pending_lost_ = 0;  ///< Losses waiting to be reported.
    std::uint32_t client_srtt_ = 0;  ///< Client-side ENet `roundTripTime`.
    std::deque<int> encoder_targets_;  ///< Recent encoder bitrate targets, for `encoder.lag_ticks`.
    std::int64_t last_unrecoverable_ = -1;  ///< Last tick with more loss than FEC covers.
    std::uint32_t client_rttvar_ = 0;  ///< Client-side ENet `roundTripTimeVariance`.
    std::vector<std::pair<double, std::uint32_t>> reports_;  ///< Loss reports in flight and when they arrive (`enet_rtt` mode).
    double served_bits_ = 0.0;  ///< Cumulative bits served by the bottleneck (`enet_rtt` mode).
    std::deque<queued_ping_t> pings_;  ///< Host pings in the bottleneck queue (`enet_rtt` mode).
    std::vector<ack_t> acks_;  ///< Acknowledgements in flight (`enet_rtt` mode).
    std::uint32_t enet_srtt_ = 0;  ///< ENet `roundTripTime` (`enet_rtt` mode, 0 before the first ack).
    std::uint32_t enet_rttvar_ = 0;  ///< ENet `roundTripTimeVariance` (`enet_rtt` mode).
    abr::rtt_sample_estimator_t estimator_;  ///< Raw-sample recovery as in `stream_state_t` (`enet_rtt` mode).
  };

  /**
   * @brief Gilbert-Elliott burst loss process evaluated per tick.
   */
  struct gilbert_elliott_t {
    double p_good_to_bad;  ///< Transition probability per tick from good to bad.
    double p_bad_to_good;  ///< Transition probability per tick from bad to good.
    double loss_bad;  ///< Loss probability in the bad state.
    double loss_good = 0.0;  ///< Loss probability in the good state.
    bool bad = false;  ///< Current state.

    /**
     * @brief Loss probability for the next tick.
     *
     * @param rng Random source.
     * @return Loss probability.
     */
    double next(std::mt19937 &rng) {
      std::uniform_real_distribution<double> u {0.0, 1.0};
      bad = bad ? u(rng) >= p_bad_to_good : u(rng) < p_good_to_bad;
      return bad ? loss_bad : loss_good;
    }
  };

  /**
   * @brief Session parameters matching the owner's 20 Mbps HEVC setup.
   *
   * Upstream turns a 20 Mbps request with 20% FEC and stereo audio into a 14988 kbps encoder bitrate.
   *
   * @param fec_min Lowest adaptive FEC.
   * @param fec_max Highest adaptive FEC.
   * @return Parameters.
   */
  inline abr::params_t owner_params(int fec_min = 10, int fec_max = 40) {
    abr::params_t params;
    params.max_bitrate_kbps = 14988;
    params.min_bitrate_kbps = 2000;
    params.fec_configured = 20;
    params.fec_min = fec_min;
    params.fec_max = fec_max;
    return params;
  }

}  // namespace abr_test
