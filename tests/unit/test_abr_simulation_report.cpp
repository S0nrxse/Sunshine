/**
 * @file tests/unit/test_abr_simulation_report.cpp
 * @brief Prints the ABR simulation table of noah/ABR.md (section 2, "Simulation results").
 *
 * Disabled by default: it asserts nothing and only reports. Run it with
 * `test_sunshine --gtest_also_run_disabled_tests --gtest_filter='DISABLED_AbrSimulationReport.*'`;
 * the table is written to `abr-simulation-report.txt` in the working directory.
 *
 * Every scenario runs for both FEC settings: fixed at the configured 20% (the default since
 * tuning round 2) and adaptive 10-40% (the earlier suggested values). Scenarios with randomness
 * run over 20 seeds and report the median and the worst seed.
 */

// test includes
#include "../tests_common.h"
#include "abr_test_simulator.h"

// standard includes
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

// local includes
#include <src/abr/abr_controller.h>

using abr_test::gilbert_elliott_t;
using abr_test::link_t;
using abr_test::owner_params;
using abr_test::simulator_t;

namespace {

  constexpr int ceiling_kbps = 14988;  ///< Encoder ceiling used by `owner_params()`.
  constexpr unsigned seeds = 20;  ///< Seeds per random scenario.

  /**
   * @brief Append a line to `abr-simulation-report.txt` in the working directory.
   *
   * The test listener only shows a test's stdout when the test fails, so the report goes to
   * a file, truncated by the first call in the process.
   *
   * @param format printf format.
   * @param ... Arguments.
   */
  void say(const char *format, ...) {
    static FILE *file = std::fopen("abr-simulation-report.txt", "w");  // NOSONAR(cpp:S5421): test report
    if (!file) {
      return;
    }
    va_list args;
    va_start(args, format);
    std::vfprintf(file, format, args);
    va_end(args);
    std::fflush(file);
  }

  /**
   * @brief Percentile with linear interpolation, as the bench's `analyze.pct()`.
   *
   * @param v Values.
   * @param p Percentile, 0-100.
   * @return Value, or NaN for an empty sample.
   */
  double pct(std::vector<double> v, double p) {
    if (v.empty()) {
      return std::nan("");
    }
    std::sort(v.begin(), v.end());
    const double k = static_cast<double>(v.size() - 1) * p / 100.0;
    const auto lo = static_cast<std::size_t>(std::floor(k));
    const auto hi = static_cast<std::size_t>(std::ceil(k));
    return v[lo] + (v[hi] - v[lo]) * (k - static_cast<double>(lo));
  }

  /**
   * @brief Controller parameters for one FEC setting.
   *
   * @param adaptive Adaptive FEC 10-40% instead of fixed 20%.
   * @return Parameters.
   */
  abr::params_t params_for(bool adaptive) {
    return adaptive ? owner_params(10, 40) : owner_params(20, 20);
  }

  /**
   * @brief Encoder bitrate changes in a window, and the most in any 2 s (the GOALS stability metric).
   */
  struct changes_t {
    double per_s;  ///< Changes per second.
    int max_in_2s;  ///< Most changes in any 2 s.
  };

  /**
   * @brief Count bitrate changes.
   *
   * @param sim Finished simulation.
   * @param from Window start.
   * @param to Window end.
   * @return Changes.
   */
  changes_t count_changes(const simulator_t &sim, std::int64_t from, std::int64_t to) {
    std::vector<std::int64_t> times;
    for (const auto &s : sim.history) {
      if (s.t >= from && s.t < to && s.decision.bitrate_changed) {
        times.push_back(s.t);
      }
    }
    int most = 0;
    for (std::size_t i = 0; i < times.size(); ++i) {
      int n = 0;
      for (std::size_t j = i; j < times.size() && times[j] < times[i] + 2000; ++j) {
        ++n;
      }
      most = std::max(most, n);
    }
    return {static_cast<double>(times.size()) * 1000.0 / static_cast<double>(to - from), most};
  }

  /**
   * @brief Samples of one metric over seeds.
   */
  struct series_t {
    std::vector<double> v;  ///< Values.

    /**
     * @brief Median.
     *
     * @return Value.
     */
    double median() const {
      return pct(v, 50);
    }

    /**
     * @brief Largest value.
     *
     * @return Value.
     */
    double max() const {
      return pct(v, 100);
    }

    /**
     * @brief Smallest value.
     *
     * @return Value.
     */
    double min() const {
      return pct(v, 0);
    }
  };

  /**
   * @brief Wi-Fi-like steady profile of the simulator (P2-like or P3-like).
   *
   * @param p3 P3-like instead of P2-like.
   * @return Link.
   */
  link_t wifi_link(bool p3) {
    link_t link;
    link.capacity_kbps = [p3](std::int64_t) {
      return p3 ? 30'000.0 : 40'000.0;
    };
    link.queue_ms = 100.0;
    auto ge = std::make_shared<gilbert_elliott_t>(p3 ? gilbert_elliott_t {0.03, 0.3, 0.35} : gilbert_elliott_t {0.02, 0.4, 0.2});
    link.random_loss = [ge](std::int64_t, std::mt19937 &rng) {
      return ge->next(rng);
    };
    if (p3) {
      link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
        std::uniform_real_distribution<double> u {0.0, 1.0};
        return u(rng) < 0.2 ? 50.0 + 60.0 * u(rng) : std::abs(std::normal_distribution<double> {0.0, 3.0}(rng));
      };
    } else {
      link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
        std::uniform_real_distribution<double> u {0.0, 1.0};
        return std::abs(std::normal_distribution<double> {0.0, 3.0}(rng)) + (u(rng) < 0.02 ? 12.0 : 0.0);
      };
    }
    return link;
  }

  /**
   * @brief GOALS P4 link: 60 -> 12 Mbps from 30 s until `end`, 150 ms queue, 2 ms jitter, 0.1% loss.
   *
   * @param end End of the drop.
   * @return Link.
   */
  link_t p4_link(std::int64_t end) {
    link_t link;
    link.capacity_kbps = [end](std::int64_t t) {
      return (t >= 30'000 && t < end) ? 12'000.0 : 60'000.0;
    };
    link.random_loss = [](std::int64_t, std::mt19937 &) {
      return 0.001;
    };
    link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
      return std::abs(std::normal_distribution<double> {0.0, 2.0}(rng));
    };
    return link;
  }

  /**
   * @brief Steady profile summary over seeds.
   *
   * @param name Row name.
   * @param adaptive FEC setting.
   * @param make Link factory.
   * @param from Window start.
   * @param to Run length and window end.
   */
  void steady_row(const char *name, bool adaptive, const std::function<link_t()> &make, std::int64_t from, std::int64_t to) {
    series_t rate, most, mins, means, fec, cuts;
    for (unsigned seed = 1; seed <= seeds; ++seed) {
      simulator_t sim {params_for(adaptive), make(), seed};
      sim.run(to);
      const auto c = count_changes(sim, from, to);
      rate.v.push_back(c.per_s);
      most.v.push_back(c.max_in_2s);
      double lo = ceiling_kbps;
      double sum = 0;
      double fsum = 0;
      int n = 0;
      int d = 0;
      for (const auto &s : sim.history) {
        if (s.t < from || s.t >= to) {
          continue;
        }
        lo = std::min<double>(lo, s.decision.bitrate_kbps);
        sum += s.decision.bitrate_kbps;
        fsum += s.decision.fec_percentage;
        d += s.decision.action == abr::action_e::decrease ? 1 : 0;
        ++n;
      }
      mins.v.push_back(lo);
      means.v.push_back(sum / n);
      fec.v.push_back(fsum / n);
      cuts.v.push_back(d);
    }
    say("| %s | %s | %.2f (%.2f) | %.0f (%.0f) | %.0f | %.0f (%.0f) | %.0f%% (%.0f%%) | %.1f |\n", name, adaptive ? "10-40" : "20", rate.median(), rate.max(), most.median(), most.max(), cuts.median(), mins.median(), mins.min(), 100.0 * means.median() / ceiling_kbps, 100.0 * means.min() / ceiling_kbps, fec.median());
  }

}  // namespace

TEST(DISABLED_AbrSimulationReport, SteadyProfiles) {
  say("## Steady profiles, 20 seeds: median (worst)\n\n");
  say("| Scenario | FEC | changes/s | max changes in 2 s | decreases | min bitrate kbps | mean bitrate | FEC mean %% |\n");
  say("| --- | --- | --- | --- | --- | --- | --- | --- |\n");
  for (const bool adaptive : {false, true}) {
    steady_row("P2-like, 10-90 s", adaptive, [] {
      return wifi_link(false);
    },
               10'000,
               90'000);
    steady_row("P3-like, 10-90 s", adaptive, [] {
      return wifi_link(true);
    },
               10'000,
               90'000);
    steady_row("P1-like (60 Mbps, 0.1% loss, 2 ms jitter), 10-90 s", adaptive, [] {
      link_t link;
      link.capacity_kbps = [](std::int64_t) {
        return 60'000.0;
      };
      link.random_loss = [](std::int64_t, std::mt19937 &) {
        return 0.001;
      };
      link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
        return std::abs(std::normal_distribution<double> {0.0, 2.0}(rng));
      };
      return link;
    },
               10'000,
               90'000);
    steady_row("Stable 12 Mbps bottleneck, 30-120 s", adaptive, [] {
      link_t link;
      link.capacity_kbps = [](std::int64_t) {
        return 12'000.0;
      };
      link.queue_ms = 100.0;
      return link;
    },
               30'000,
               120'000);
    steady_row("P5-like (10/40 Mbps every 10 s, 100 ms queue), 10-90 s", adaptive, [] {
      link_t link;
      link.capacity_kbps = [](std::int64_t t) {
        return (t / 10'000) % 2 ? 40'000.0 : 10'000.0;
      };
      link.queue_ms = 100.0;
      return link;
    },
               10'000,
               90'000);
  }
  say("\n");
}

TEST(DISABLED_AbrSimulationReport, P4) {
  say("## P4 (60 -> 12 Mbps for 20 s at 30 s, 150 ms queue), 20 seeds: median (worst)\n\n");
  say("Calibrated: Sunshine's RTT path (`enet_rtt`) and the measured encoder (`realistic_encoder()`). Ideal: exact RTT samples, output = target.\n\n");
  say("| Model | FEC | first cut ms | excess RTT p95 during the drop, bench method ms | per-packet excess RTT p95 ms | encoder >= 13.85 Mbps for 3 s, s after capacity returns | encoder >= 90%% of B_max, s | wire >= 90%% of W_max, s | lowest bitrate kbps |\n");
  say("| --- | --- | --- | --- | --- | --- | --- | --- | --- |\n");
  for (const bool calibrated : {true, false}) {
    for (const bool adaptive : {false, true}) {
      series_t cut, bench, packet, rec_p1, rec_bmax, rec_wire, lowest;
      for (unsigned seed = 1; seed <= seeds; ++seed) {
        simulator_t sim {params_for(adaptive), p4_link(50'000), seed};
        if (calibrated) {
          sim.enet_rtt = true;
          sim.encoder = abr_test::realistic_encoder();
        }
        sim.run(70'000);
        const auto first = sim.first_time(30'000, [](const auto &s) {
          return s.decision.action == abr::action_e::decrease;
        });
        cut.v.push_back(first < 0 ? std::nan("") : static_cast<double>(first - 30'000));
        // Bench: the client's ENet RTT sampled once per second, seconds 31-50, minus the 30 ms path
        std::vector<double> per_second;
        std::vector<double> per_packet;
        double low = ceiling_kbps;
        for (const auto &s : sim.history) {
          if (s.t > 30'000 && s.t <= 50'000 && s.t % 1000 == 0) {
            per_second.push_back(static_cast<double>(s.client_rtt_ms) - 30.0);
          }
          if (s.t > 30'000 && s.t <= 50'000) {
            per_packet.push_back(s.path_rtt_ms - 30.0);
            low = std::min<double>(low, s.decision.bitrate_kbps);
          }
        }
        bench.v.push_back(pct(per_second, 95));
        packet.v.push_back(pct(per_packet, 95));
        lowest.v.push_back(low);
        // The bench's recovery: delivered video >= 90% of base P1 video (13.85 Mbps) for 3 s in a row
        std::int64_t p1 = -1;
        for (const auto &s : sim.history) {
          if (s.t <= 50'000) {
            continue;
          }
          bool held = true;
          for (const auto &u : sim.history) {
            if (u.t >= s.t && u.t < s.t + 3000 && u.decision.bitrate_kbps < 13'850) {
              held = false;
              break;
            }
          }
          if (held) {
            p1 = s.t;
            break;
          }
        }
        rec_p1.v.push_back(p1 < 0 ? 1e9 : (p1 - 50'000) / 1000.0);
        const auto bmax = sim.first_time(50'000, [](const auto &s) {
          return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
        });
        rec_bmax.v.push_back(bmax < 0 ? 1e9 : (bmax - 50'000) / 1000.0);
        const auto wire = sim.first_time(50'000, [&](const auto &s) {
          return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
        });
        rec_wire.v.push_back(wire < 0 ? 1e9 : (wire - 50'000) / 1000.0);
      }
      say("| %s | %s | %.0f (%.0f) | %.1f (%.1f) | %.1f (%.1f) | %.1f (%.1f) | %.1f (%.1f) | %.1f (%.1f) | %.0f (%.0f) |\n", calibrated ? "calibrated" : "ideal", adaptive ? "10-40" : "20", cut.median(), cut.max(), bench.median(), bench.max(), packet.median(), packet.max(), rec_p1.median(), rec_p1.max(), rec_bmax.median(), rec_bmax.max(), rec_wire.median(), rec_wire.max(), lowest.median(), lowest.min());
    }
  }
  say("\n");

  // The ABR agent's earlier 65-run sweep: 5 seeds x 13 drop lengths
  say("## P4 sweep, 5 seeds x drops of 2-26 s: median (max)\n\n");
  say("| FEC | first cut ms | queue p95 during the drop ms | encoder >= 90%% of B_max, s | wire >= 90%% of W_max, s |\n");
  say("| --- | --- | --- | --- | --- |\n");
  for (const bool adaptive : {false, true}) {
    series_t cut, q95, rec, wire_rec;
    for (unsigned seed = 1; seed <= 5; ++seed) {
      for (int len_s = 2; len_s <= 26; len_s += 2) {
        const std::int64_t end = 30'000 + len_s * 1000;
        simulator_t sim {params_for(adaptive), p4_link(end), seed};
        sim.run(end + 20'000);
        const auto first = sim.first_time(30'000, [](const auto &s) {
          return s.decision.action == abr::action_e::decrease;
        });
        cut.v.push_back(first < 0 ? std::nan("") : static_cast<double>(first - 30'000));
        std::vector<double> q;
        for (const auto &s : sim.history) {
          if (s.t >= 30'000 && s.t < end) {
            q.push_back(s.queue_delay_ms);
          }
        }
        q95.v.push_back(pct(q, 95));
        const auto video = sim.first_time(end, [](const auto &s) {
          return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
        });
        rec.v.push_back(video < 0 ? 1e9 : (video - end) / 1000.0);
        const auto wire = sim.first_time(end, [&](const auto &s) {
          return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
        });
        wire_rec.v.push_back(wire < 0 ? 1e9 : (wire - end) / 1000.0);
      }
    }
    say("| %s | %.0f (%.0f) | %.0f (%.0f) | %.1f (%.1f) | %.1f (%.1f) |\n", adaptive ? "10-40" : "20", cut.median(), cut.max(), q95.median(), q95.max(), rec.median(), rec.max(), wire_rec.median(), wire_rec.max());
  }
  say("\n");
}

TEST(DISABLED_AbrSimulationReport, LossAndS4) {
  say("## Random loss, bursts and S4\n\n");
  for (const bool adaptive : {false, true}) {
    const char *fec = adaptive ? "10-40" : "20";
    {
      // 12% random loss from 10 s: FEC reaction and loss-only cuts
      link_t link;
      link.random_loss = [](std::int64_t t, std::mt19937 &) {
        return t > 10'000 ? 0.12 : 0.0;
      };
      simulator_t sim {params_for(adaptive), link, 5};
      sim.run(25'000);
      const auto up = sim.first_time(10'000, [](const auto &s) {
        return s.decision.fec_changed && s.decision.fec_percentage > 20;
      });
      int cuts = 0;
      for (const auto &s : sim.history) {
        cuts += s.decision.action == abr::action_e::decrease ? 1 : 0;
      }
      say("- FEC %s, 12%% random loss from 10 s: FEC up %s, %d cuts, bitrate at 25 s %d kbps (%.0f%%), FEC %d%%\n", fec, up < 0 ? "never (fixed)" : (std::to_string(up - 10'000) + " ms").c_str(), cuts, sim.history.back().decision.bitrate_kbps, 100.0 * sim.history.back().decision.bitrate_kbps / ceiling_kbps, sim.history.back().decision.fec_percentage);
    }
    {
      // S4 with Sunshine's RTT path (ENet acknowledgements and report lag), 5 seeds
      series_t video;
      for (unsigned seed = 1; seed <= 5; ++seed) {
        link_t link;
        link.capacity_kbps = [](std::int64_t t) {
          return (t >= 30'000 && t < 50'000) ? 2'000.0 : 60'000.0;
        };
        link.random_loss = [](std::int64_t, std::mt19937 &) {
          return 0.001;
        };
        link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
          return std::abs(std::normal_distribution<double> {0.0, 2.0}(rng));
        };
        simulator_t sim {params_for(adaptive), link, seed};
        sim.enet_rtt = true;
        sim.run(80'000);
        const auto v = sim.first_time(50'000, [](const auto &s) {
          return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
        });
        video.v.push_back(v < 0 ? 1e9 : (v - 50'000) / 1000.0);
      }
      say("- FEC %s, S4 with ENet acknowledgements, 5 seeds: video >= 90%% of B_max after %.1f s (max %.1f)\n", fec, video.median(), video.max());
    }
  }
  say("\n");
}
