/**
 * @file tests/unit/test_abr_simulation_report.cpp
 * @brief Prints the ABR simulation table of noah/ABR.md (section 2, "Simulation results").
 *
 * Disabled by default: it asserts nothing and only reports. Run it with
 * `test_sunshine --gtest_also_run_disabled_tests --gtest_filter='DISABLED_AbrSimulationReport.*'`;
 * the table is written to `abr-simulation-report.txt` in the working directory.
 */

// test includes
#include "../tests_common.h"
#include "abr_test_simulator.h"

// standard includes
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <random>
#include <vector>

// local includes
#include <src/abr/abr_controller.h>

using abr_test::gilbert_elliott_t;
using abr_test::link_t;
using abr_test::owner_params;
using abr_test::simulator_t;

namespace {

  constexpr int ceiling_kbps = 14988;  ///< Encoder ceiling used by `owner_params()`.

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
   * @brief Summary of one steady-state run.
   */
  struct steady_t {
    double changes_per_s;  ///< Encoder bitrate changes per second in the window.
    int min_bitrate;  ///< Lowest encoder bitrate in the window.
    double mean_bitrate;  ///< Mean encoder bitrate in the window.
    double mean_fec;  ///< Mean FEC percentage in the window.
    int fec_changes;  ///< FEC changes in the window.
    int final_fec;  ///< FEC percentage at the end.
  };

  /**
   * @brief Summarize a run between two times.
   *
   * @param sim Finished simulation.
   * @param from Window start.
   * @param to Window end.
   * @return Summary.
   */
  steady_t summarize(const simulator_t &sim, std::int64_t from, std::int64_t to) {
    steady_t out {0.0, ceiling_kbps, 0.0, 0.0, 0, 0};
    int n = 0;
    for (const auto &step : sim.history) {
      if (step.t < from || step.t >= to) {
        continue;
      }
      out.min_bitrate = std::min(out.min_bitrate, step.decision.bitrate_kbps);
      out.mean_bitrate += step.decision.bitrate_kbps;
      out.mean_fec += step.decision.fec_percentage;
      out.fec_changes += step.decision.fec_changed ? 1 : 0;
      ++n;
    }
    out.mean_bitrate /= std::max(n, 1);
    out.mean_fec /= std::max(n, 1);
    out.changes_per_s = sim.bitrate_changes(from, to) * 1000.0 / static_cast<double>(to - from);
    out.final_fec = sim.history.back().decision.fec_percentage;
    return out;
  }

  /**
   * @brief Print one steady-state row.
   *
   * @param name Scenario name.
   * @param s Summary.
   */
  void print_steady(const char *name, const steady_t &s) {
    say("%-28s changes/s %.2f  min %5d kbps (%3.0f%%)  mean %5.0f kbps  FEC mean %4.1f%%  final %2d%%  FEC changes %d\n", name, s.changes_per_s, s.min_bitrate, 100.0 * s.min_bitrate / ceiling_kbps, s.mean_bitrate, s.mean_fec, s.final_fec, s.fec_changes);
  }

  /**
   * @brief Percentile of a sample (nearest rank).
   *
   * @param v Values (sorted in place).
   * @param p Fraction.
   * @return Value.
   */
  double percentile(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0.0 : v[std::min(v.size() - 1, static_cast<std::size_t>(p * static_cast<double>(v.size())))];
  }

}  // namespace

TEST(DISABLED_AbrSimulationReport, SteadyProfiles) {
  {
    // P2-like (SteadyBurstLossDoesNotOscillate)
    link_t link;
    link.capacity_kbps = [](std::int64_t) {
      return 40'000.0;
    };
    link.queue_ms = 100.0;
    auto ge = std::make_shared<gilbert_elliott_t>(gilbert_elliott_t {0.02, 0.4, 0.2});
    link.random_loss = [ge](std::int64_t, std::mt19937 &rng) {
      return ge->next(rng);
    };
    link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
      std::uniform_real_distribution<double> u {0.0, 1.0};
      return std::abs(std::normal_distribution<double> {0.0, 3.0}(rng)) + (u(rng) < 0.02 ? 12.0 : 0.0);
    };
    simulator_t sim {owner_params(), link, 7};
    sim.run(90'000);
    print_steady("P2-like (10-90 s)", summarize(sim, 10'000, 90'000));
  }
  {
    // P3-like (WifiDelaySpikesDoNotCollapseBitrate)
    link_t link;
    link.capacity_kbps = [](std::int64_t) {
      return 30'000.0;
    };
    link.queue_ms = 100.0;
    auto ge = std::make_shared<gilbert_elliott_t>(gilbert_elliott_t {0.03, 0.3, 0.35});
    link.random_loss = [ge](std::int64_t, std::mt19937 &rng) {
      return ge->next(rng);
    };
    link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
      std::uniform_real_distribution<double> u {0.0, 1.0};
      return u(rng) < 0.2 ? 50.0 + 60.0 * u(rng) : std::abs(std::normal_distribution<double> {0.0, 3.0}(rng));
    };
    simulator_t sim {owner_params(), link, 11};
    sim.run(90'000);
    print_steady("P3-like (10-90 s)", summarize(sim, 10'000, 90'000));
  }
  {
    // Fixed 12 Mbps bottleneck (StableBottleneckSettlesWithoutFastOscillation)
    link_t link;
    link.capacity_kbps = [](std::int64_t) {
      return 12'000.0;
    };
    link.queue_ms = 100.0;
    simulator_t sim {owner_params(), link, 5};
    sim.run(120'000);
    print_steady("Stable 12 Mbps (30-120 s)", summarize(sim, 30'000, 120'000));
  }
}

TEST(DISABLED_AbrSimulationReport, SteadyProfilesOverSeeds) {
  // The single-seed rows above swing with one chance event (two delay spikes in a row);
  // the distribution over seeds is what a change must not worsen
  for (const bool p3 : {false, true}) {
    std::vector<double> mins;
    std::vector<double> means;
    std::vector<double> rates;
    std::vector<double> fecs;
    for (unsigned seed = 1; seed <= 20; ++seed) {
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
      simulator_t sim {owner_params(), link, seed};
      sim.run(90'000);
      const auto s = summarize(sim, 10'000, 90'000);
      mins.push_back(s.min_bitrate);
      means.push_back(s.mean_bitrate);
      rates.push_back(s.changes_per_s);
      fecs.push_back(s.mean_fec);
    }
    say("%s x20 seeds: changes/s median %.2f max %.2f; min bitrate median %.0f worst %.0f kbps; mean bitrate median %.0f kbps; FEC mean median %.1f%%\n",
        p3 ? "P3-like" : "P2-like", percentile(rates, 0.5), percentile(rates, 1.0), percentile(mins, 0.5), percentile(mins, 0.0),
        percentile(means, 0.5), percentile(fecs, 0.5));
  }
}

TEST(DISABLED_AbrSimulationReport, FecReaction) {
  for (const double loss : {0.03, 0.12}) {
    link_t link;
    link.random_loss = [loss](std::int64_t t, std::mt19937 &) {
      return t > 10'000 ? loss : 0.0;
    };
    simulator_t sim {owner_params(), link, 5};
    sim.run(25'000);
    const auto up = sim.first_time(10'000, [](const auto &s) {
      return s.decision.fec_percentage > 10;
    });
    say("Random loss %2.0f%% from 10 s: FEC up after %lld ms, FEC at 25 s %d%%\n", loss * 100, static_cast<long long>(up - 10'000), sim.history.back().decision.fec_percentage);
  }
  {
    // A single 200 ms burst of 20% loss: how long FEC stays raised
    link_t link;
    link.random_loss = [](std::int64_t t, std::mt19937 &) {
      return (t > 10'000 && t <= 10'200) ? 0.2 : 0.0;
    };
    simulator_t sim {owner_params(), link, 5};
    sim.run(60'000);
    const auto up = sim.first_time(10'000, [](const auto &s) {
      return s.decision.fec_percentage > 10;
    });
    const auto back = sim.first_time(10'300, [](const auto &s) {
      return s.decision.fec_percentage == 10;
    });
    int peak = 0;
    for (const auto &s : sim.history) {
      peak = std::max(peak, s.decision.fec_percentage);
    }
    say("200 ms burst of 20%% loss: FEC up after %lld ms to %d%%, back at 10%% %.1f s after the burst\n", static_cast<long long>(up - 10'000), peak, (back - 10'200) / 1000.0);
  }
}

TEST(DISABLED_AbrSimulationReport, CapacityDrops) {
  // P4: 60 -> 12 Mbps at t = 30 s, 150 ms queue, 5 seeds x 13 drop lengths
  std::vector<double> first_cut;
  std::vector<double> queue_p95;
  std::vector<double> video_recovery;
  std::vector<double> wire_recovery;
  int never = 0;
  int fec_raised = 0;
  for (unsigned seed = 1; seed <= 5; ++seed) {
    for (int len_s = 2; len_s <= 26; len_s += 2) {
      const std::int64_t end = 30'000 + len_s * 1000;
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
      simulator_t sim {owner_params(), link, seed};
      sim.run(end + 20'000);

      const auto cut = sim.first_time(30'000, [](const auto &s) {
        return s.decision.action == abr::action_e::decrease;
      });
      first_cut.push_back(cut < 0 ? -1.0 : static_cast<double>(cut - 30'000));
      std::vector<double> q;
      for (const auto &s : sim.history) {
        if (s.t >= 30'000 && s.t < end) {
          q.push_back(s.queue_delay_ms);
        }
        fec_raised += (s.t >= 30'000 && s.decision.fec_changed && s.decision.fec_percentage > 10) ? 1 : 0;
      }
      queue_p95.push_back(percentile(q, 0.95));
      const auto video = sim.first_time(end, [](const auto &s) {
        return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
      });
      const auto wire = sim.first_time(end, [&](const auto &s) {
        return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
      });
      if (video < 0) {
        ++never;
      } else {
        video_recovery.push_back(static_cast<double>(video - end));
      }
      wire_recovery.push_back(wire < 0 ? 1e9 : static_cast<double>(wire - end));
    }
  }
  say(
    "P4 x%zu: first cut median %.0f ms max %.0f; queue p95 median %.0f ms max %.0f; "
    "video >= 90%% median %.1f s max %.1f s (never %d); wire >= 90%% median %.1f s max %.1f s; FEC raises after the drop %d\n",
    first_cut.size(),
    percentile(first_cut, 0.5),
    percentile(first_cut, 1.0),
    percentile(queue_p95, 0.5),
    percentile(queue_p95, 1.0),
    percentile(video_recovery, 0.5) / 1000.0,
    percentile(video_recovery, 1.0) / 1000.0,
    never,
    percentile(wire_recovery, 0.5) / 1000.0,
    percentile(wire_recovery, 1.0) / 1000.0,
    fec_raised
  );
}

TEST(DISABLED_AbrSimulationReport, S4WithEnetAcks) {
  // The S4 smoke profile with Sunshine's RTT path (QueueDrainWithBunchedAcksKeepsBaseRttAndRecovers)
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
    simulator_t sim {owner_params(), link, seed};
    sim.enet_rtt = true;
    sim.run(80'000);
    const auto video = sim.first_time(50'000, [](const auto &s) {
      return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
    });
    const auto wire = sim.first_time(50'000, [&](const auto &s) {
      return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
    });
    int peak_fec = 0;
    for (const auto &s : sim.history) {
      if (s.t >= 30'000) {
        peak_fec = std::max(peak_fec, s.decision.fec_percentage);
      }
    }
    say("S4 (ENet acks) seed %u: video >= 90%% after %.1f s, wire >= 90%% after %.1f s, peak FEC after 30 s %d%%\n", seed, video < 0 ? -1.0 : (video - 50'000) / 1000.0, wire < 0 ? -1.0 : (wire - 50'000) / 1000.0, peak_fec);
  }
}
