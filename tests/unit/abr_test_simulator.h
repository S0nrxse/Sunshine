/**
 * @file tests/unit/abr_test_simulator.h
 * @brief Deterministic network simulator that drives the ABR controller in unit tests.
 */
#pragma once

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <random>
#include <vector>

// local includes
#include <src/abr/abr_controller.h>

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
   * @brief State of the simulation after one tick.
   */
  struct step_t {
    std::int64_t t;  ///< Tick time.
    abr::tick_input_t input;  ///< Input given to the controller.
    abr::decision_t decision;  ///< Controller decision.
    double queue_delay_ms;  ///< True queueing delay at the bottleneck.
    std::uint32_t lost;  ///< Packets lost on this tick (reported on the next one).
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

      const double wire_kbps = controller.bitrate_kbps() * (100.0 + controller.fec_percentage()) / 100.0;
      const double capacity = std::max(1.0, link_.capacity_kbps(now_));
      const double bits_in = wire_kbps * tick_ms;
      const double queue_limit = capacity * link_.queue_ms;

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
      pending_lost_ = lost;

      history.push_back(step_t {now_, input, controller.update(input), queue_delay, lost});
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

  private:
    link_t link_;  ///< Network path.
    std::mt19937 rng_;  ///< Random source.
    std::int64_t now_ = 0;  ///< Current time.
    double queue_bits_ = 0.0;  ///< Bottleneck queue occupancy.
    double srtt_ = -1.0;  ///< Smoothed RTT.
    double rttvar_ = 0.0;  ///< RTT variance.
    std::uint32_t pending_lost_ = 0;  ///< Losses waiting to be reported.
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
