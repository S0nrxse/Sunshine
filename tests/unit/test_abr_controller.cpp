/**
 * @file tests/unit/test_abr_controller.cpp
 * @brief Tests for the Sunshine-NOAH adaptive bitrate and FEC controller (src/abr/abr_controller.*).
 */

// test includes
#include "../tests_common.h"
#include "abr_test_simulator.h"

// standard includes
#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <utility>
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
   * @brief Whether every tick kept the encoder bitrate and its FEC within the wire budget and the bounds.
   *
   * @param sim Finished simulation.
   * @return Assertion result.
   */
  testing::AssertionResult budget_and_bounds_held(const simulator_t &sim) {
    const auto &params = sim.controller.params();
    for (const auto &step : sim.history) {
      const auto &d = step.decision;
      if (d.bitrate_kbps > params.max_bitrate_kbps || d.bitrate_kbps < params.min_bitrate_kbps) {
        return testing::AssertionFailure() << "bitrate " << d.bitrate_kbps << " out of bounds at t=" << step.t;
      }
      if (d.fec_percentage < params.fec_min || d.fec_percentage > params.fec_max) {
        return testing::AssertionFailure() << "fec " << d.fec_percentage << " out of bounds at t=" << step.t;
      }
      // Also at the bitrate floor: there FEC must shrink to fit, not overshoot the budget
      const double wire = d.bitrate_kbps * (100.0 + d.fec_percentage) / 100.0;
      if (wire > d.wire_budget_kbps + 1.0) {
        return testing::AssertionFailure() << "video plus FEC " << wire << " exceeds budget " << d.wire_budget_kbps << " at t=" << step.t;
      }
      if (wire > sim.controller.wire_max_kbps() + 1.0) {
        return testing::AssertionFailure() << "video plus FEC " << wire << " exceeds the wire ceiling at t=" << step.t;
      }
    }
    return testing::AssertionSuccess();
  }

  /**
   * @brief Gilbert-Elliott random loss for a link (P2-like: about 1% on average, in bursts).
   *
   * @param link Link to modify.
   * @param ge Loss process.
   */
  void add_burst_loss(link_t &link, gilbert_elliott_t ge) {
    auto state = std::make_shared<gilbert_elliott_t>(ge);
    link.random_loss = [state](std::int64_t, std::mt19937 &rng) {
      return state->next(rng);
    };
  }

  /**
   * @brief Feeds a controller hand-made ticks (no simulator), 100 ms apart.
   */
  struct feeder_t {
    abr::controller_t controller {owner_params(), 0};  ///< Controller under test.
    std::int64_t now = 0;  ///< Time of the last tick.

    /**
     * @brief Run one tick.
     *
     * @param rtt Raw RTT sample (also used as srtt unless given).
     * @param lost Packets reported lost on this tick (of 160 sent).
     * @param srtt Smoothed RTT, or 0 to use `rtt`.
     * @return Decision.
     */
    abr::decision_t tick(std::uint32_t rtt, std::uint32_t lost = 0, std::uint32_t srtt = 0) {
      now += 100;
      abr::tick_input_t input;
      input.now_ms = now;
      input.packets_sent = 160;
      input.bytes_sent = 160 * 1292;
      input.packets_lost = lost;
      input.blocks_reported = lost ? 1 : 0;
      input.rtt_valid = true;
      input.rtt_sample_ms = rtt;
      input.srtt_ms = srtt ? srtt : rtt;
      input.rttvar_ms = 2;
      return controller.update(input);
    }

    /**
     * @brief Run clean ticks at a 30 ms RTT until a time.
     *
     * @param until End time.
     * @return Last decision.
     */
    abr::decision_t clean_until(std::int64_t until) {
      abr::decision_t d;
      while (now < until) {
        d = tick(30);
      }
      return d;
    }
  };

  /**
   * @brief Link with time-dependent random loss and no bottleneck.
   *
   * @param loss Loss probability at a time.
   * @return Link.
   */
  link_t loss_link(std::function<double(std::int64_t)> loss) {
    link_t link;
    link.random_loss = [loss = std::move(loss)](std::int64_t t, std::mt19937 &) {
      return loss(t);
    };
    return link;
  }

  /**
   * @brief Times at which FEC went down, and to what.
   *
   * @param sim Finished simulation.
   * @param from Start time.
   * @return Pairs of time and new FEC percentage.
   */
  std::vector<std::pair<std::int64_t, int>> fec_decreases(const simulator_t &sim, std::int64_t from) {
    std::vector<std::pair<std::int64_t, int>> out;
    int previous = -1;
    for (const auto &step : sim.history) {
      if (step.t >= from && previous >= 0 && step.decision.fec_percentage < previous) {
        out.emplace_back(step.t, step.decision.fec_percentage);
      }
      previous = step.decision.fec_percentage;
    }
    return out;
  }

  /**
   * @brief P3-like link of the simulator: spikes in 20% of ticks, ~3% bursty loss, 30 Mbps cap.
   *
   * @return Link.
   */
  link_t p3_link() {
    link_t link;
    link.capacity_kbps = [](std::int64_t) {
      return 30'000.0;
    };
    link.queue_ms = 100.0;
    add_burst_loss(link, gilbert_elliott_t {0.03, 0.3, 0.35});
    link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
      std::uniform_real_distribution<double> u {0.0, 1.0};
      return u(rng) < 0.2 ? 50.0 + 60.0 * u(rng) : std::abs(std::normal_distribution<double> {0.0, 3.0}(rng));
    };
    return link;
  }

  /**
   * @brief P2-like link of the simulator: ~1% bursty loss, jitter, 40 Mbps cap.
   *
   * @return Link.
   */
  link_t p2_link() {
    link_t link;
    link.capacity_kbps = [](std::int64_t) {
      return 40'000.0;
    };
    link.queue_ms = 100.0;
    add_burst_loss(link, gilbert_elliott_t {0.02, 0.4, 0.2});
    link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
      std::uniform_real_distribution<double> u {0.0, 1.0};
      return std::abs(std::normal_distribution<double> {0.0, 3.0}(rng)) + (u(rng) < 0.02 ? 12.0 : 0.0);
    };
    return link;
  }

  /**
   * @brief GOALS P4 link: 60 -> 12 Mbps from 30 to 50 s, 150 ms queue, 2 ms jitter, 0.1% loss.
   *
   * @return Link.
   */
  link_t p4_link() {
    link_t link;
    link.capacity_kbps = [](std::int64_t t) {
      return (t >= 30'000 && t < 50'000) ? 12'000.0 : 60'000.0;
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
   * @brief The bench's P4 "excess RTT p95 during the drop": the client's ENet RTT sampled once
   * per second (seconds 31-50) minus the 30 ms path, linear-interpolation percentile.
   *
   * @param sim Finished P4 simulation.
   * @return Milliseconds.
   */
  double bench_drop_rtt_p95(const simulator_t &sim) {
    std::vector<double> v;
    for (const auto &s : sim.history) {
      if (s.t > 30'000 && s.t <= 50'000 && s.t % 1000 == 0) {
        v.push_back(static_cast<double>(s.client_rtt_ms) - 30.0);
      }
    }
    std::sort(v.begin(), v.end());
    const double k = static_cast<double>(v.size() - 1) * 0.95;
    const auto lo = static_cast<std::size_t>(std::floor(k));
    const auto hi = static_cast<std::size_t>(std::ceil(k));
    return v[lo] + (v[hi] - v[lo]) * (k - static_cast<double>(lo));
  }

  /**
   * @brief The bench's P4 recovery: first time after capacity returns from which the encoder
   * bitrate stays at >= 13.85 Mbps (90% of base P1 video) for 3 s.
   *
   * @param sim Finished P4 simulation.
   * @return Seconds after 50 s, or 99 if never.
   */
  double p4_recovery_s(const simulator_t &sim) {
    for (std::size_t i = 0; i < sim.history.size(); ++i) {
      if (sim.history[i].t <= 50'000) {
        continue;
      }
      bool held = true;
      for (std::size_t j = i; j < sim.history.size() && sim.history[j].t < sim.history[i].t + 3000; ++j) {
        held = held && sim.history[j].decision.bitrate_kbps >= 13'850;
      }
      if (held) {
        return static_cast<double>(sim.history[i].t - 50'000) / 1000.0;
      }
    }
    return 99.0;
  }

  /**
   * @brief Most encoder bitrate changes in any 2 s from a time on (the GOALS stability metric).
   *
   * @param sim Finished simulation.
   * @param from Start time.
   * @return Changes.
   */
  int max_changes_in_2s(const simulator_t &sim, std::int64_t from) {
    std::vector<std::int64_t> times;
    for (const auto &s : sim.history) {
      if (s.t >= from && s.decision.bitrate_changed) {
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
    return most;
  }

  /**
   * @brief Median of a sample.
   *
   * @param v Values.
   * @return Median.
   */
  double median(std::vector<double> v) {
    std::sort(v.begin(), v.end());
    return v.size() % 2 ? v[v.size() / 2] : (v[v.size() / 2 - 1] + v[v.size() / 2]) / 2.0;
  }

}  // namespace

TEST(AbrControllerTests, ShortDelaySpikesAreNotCongestion) {
  feeder_t f;
  ASSERT_EQ(f.clean_until(12'000).bitrate_kbps, ceiling_kbps);
  // A Wi-Fi delay spike that the 200 ms minimum lets through: four samples at +80 ms (a
  // 100-200 ms spike plus the FIFO carry-over of the real P3), on an idle path: no cut
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < 4; ++i) {
      const auto d = f.tick(110);
      EXPECT_NE(d.action, abr::action_e::decrease) << "t=" << f.now;
    }
    for (int i = 0; i < 4; ++i) {
      EXPECT_NE(f.tick(30).action, abr::action_e::decrease) << "t=" << f.now;
    }
  }
}

TEST(AbrControllerTests, AStandingGrowingQueueIsCongestion) {
  feeder_t f;
  ASSERT_EQ(f.clean_until(12'000).bitrate_kbps, ceiling_kbps);
  // The queue grows by 10 ms per tick to 80 ms: below the heavy threshold, but standing
  std::int64_t cut = -1;
  for (int i = 1; i <= 20 && cut < 0; ++i) {
    const auto d = f.tick(30 + std::min(80, 10 * i));
    if (d.action == abr::action_e::decrease) {
      cut = f.now;
      EXPECT_NE(d.signals.reasons & abr::reason_delay, 0u);
      EXPECT_EQ(d.signals.reasons & abr::reason_delay_heavy, 0u);
    }
  }
  ASSERT_GE(cut, 0);
  // Every sample of the 500 ms window must be at 30 ms: from the 3rd tick on, so the 7th
  EXPECT_LE(cut - 12'000, 800);
}

TEST(AbrControllerTests, HeavyQueueingStillCutsAtOnce) {
  feeder_t f;
  ASSERT_EQ(f.clean_until(12'000).bitrate_kbps, ceiling_kbps);
  f.tick(180);
  const auto d = f.tick(180);  // the 200 ms minimum is now 150 ms of queue
  EXPECT_EQ(d.action, abr::action_e::decrease);
  EXPECT_NE(d.signals.reasons & abr::reason_delay_heavy, 0u);
}

TEST(AbrControllerTests, P3SpikesKeepTheBitrateOver20Seeds) {
  // With fixed FEC (the default), P3-like delay spikes must not halve the video
  std::vector<double> means;
  std::vector<double> cuts;
  for (unsigned seed = 1; seed <= 20; ++seed) {
    simulator_t sim {owner_params(20, 20), p3_link(), seed};
    sim.run(90'000);
    double sum = 0;
    int n = 0;
    int d = 0;
    for (const auto &step : sim.history) {
      if (step.t >= 10'000) {
        sum += step.decision.bitrate_kbps;
        d += step.decision.action == abr::action_e::decrease ? 1 : 0;
        ++n;
      }
    }
    means.push_back(sum / n / ceiling_kbps);
    cuts.push_back(d);
    EXPECT_TRUE(budget_and_bounds_held(sim));
  }
  EXPECT_GE(median(means), 0.84);
  EXPECT_GE(*std::min_element(means.begin(), means.end()), 0.6);
  EXPECT_LE(median(cuts), 9.0);
}

TEST(AbrControllerTests, FirstHeavyCutLandsBelowCapacityInOneStep) {
  for (const bool calibrated : {false, true}) {
    for (unsigned seed = 1; seed <= 5; ++seed) {
      simulator_t sim {owner_params(20, 20), p4_link(), seed};
      if (calibrated) {
        sim.enet_rtt = true;
        sim.encoder = abr_test::realistic_encoder();
      }
      sim.run(35'000);
      const auto it = std::find_if(sim.history.begin(), sim.history.end(), [](const auto &s) {
        return s.t >= 30'000 && s.decision.action == abr::action_e::decrease;
      });
      ASSERT_NE(it, sim.history.end());
      EXPECT_NE(it->decision.signals.reasons & abr::reason_delay_heavy, 0u);
      // On the wire the budget carries the measured overhead (1.06 in the calibrated model)
      const double overhead = calibrated ? sim.encoder.overhead : 1.0;
      EXPECT_LT(it->decision.wire_budget_kbps * overhead, 12'000.0) << "seed " << seed << (calibrated ? " calibrated" : " ideal");
    }
  }
}

TEST(AbrControllerTests, P4DropRttMeetsTheGoalWithTheBenchMethod) {
  // GOALS P4: p95 excess RTT during the drop <= 50% of a fixed-bitrate sender (148 ms -> 74 ms).
  // Calibrated model (Sunshine's RTT path and the measured encoder), the bench's measurement.
  std::vector<double> p95;
  for (unsigned seed = 1; seed <= 10; ++seed) {
    simulator_t sim {owner_params(20, 20), p4_link(), seed};
    sim.enet_rtt = true;
    sim.encoder = abr_test::realistic_encoder();
    sim.run(70'000);
    p95.push_back(bench_drop_rtt_p95(sim));
  }
  EXPECT_LT(median(p95), 50.0);
  EXPECT_LT(*std::max_element(p95.begin(), p95.end()), 74.0);
}

TEST(AbrControllerTests, P4RecoveryStaysWithin5sOver20Seeds) {
  for (const bool calibrated : {false, true}) {
    for (unsigned seed = 1; seed <= 20; ++seed) {
      simulator_t sim {owner_params(20, 20), p4_link(), seed};
      if (calibrated) {
        sim.enet_rtt = true;
        sim.encoder = abr_test::realistic_encoder();
      }
      sim.run(70'000);
      EXPECT_LE(p4_recovery_s(sim), 5.0) << "seed " << seed << (calibrated ? " calibrated" : " ideal");
    }
  }
}

TEST(AbrControllerTests, SteadyP2ChangesAtMostOncePer2s) {
  for (unsigned seed = 1; seed <= 20; ++seed) {
    simulator_t sim {owner_params(20, 20), p2_link(), seed};
    sim.run(90'000);
    EXPECT_LE(max_changes_in_2s(sim, 10'000), 1) << "seed " << seed;
  }
}

TEST(AbrControllerTests, LossOnlyCutIsUndoneInOneStep) {
  // Fixed FEC (at its cap): heavy loss without queueing cuts gently, once per 2 s at most
  abr::controller_t controller {owner_params(20, 20), 0};
  abr::tick_input_t input;
  std::vector<std::pair<std::int64_t, int>> changes;
  for (int i = 1; i <= 120; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 160;
    input.bytes_sent = 160 * 1292;
    // Two loss bursts 0.6 s apart from 6 s, then clean
    input.packets_lost = ((i >= 60 && i < 66) || (i >= 72 && i < 78)) ? 30 : 0;
    input.blocks_reported = input.packets_lost ? 1 : 0;
    input.rtt_valid = true;
    input.rtt_sample_ms = 30;
    input.srtt_ms = 30;
    const auto d = controller.update(input);
    if (d.bitrate_changed) {
      changes.emplace_back(input.now_ms, d.bitrate_kbps);
    }
  }
  // One cut for both bursts, then one step back to the ceiling >= 2 s later
  ASSERT_EQ(changes.size(), 2u);
  EXPECT_LT(changes[0].second, ceiling_kbps);
  EXPECT_EQ(changes[1].second, ceiling_kbps);
  EXPECT_GE(changes[1].first - changes[0].first, 2000);
}

TEST(AbrControllerTests, LossReportedAfterTheQueueDrainsIsCongestionLoss) {
  feeder_t f;
  // The starting FEC (20%) settles at the minimum on a clean link
  ASSERT_EQ(f.clean_until(12'000).fec_percentage, 10);

  // 0.5 s of congestion: 150 ms of queue, a third of the packets lost (short enough that the
  // budget stays above the floor, where FEC could not rise at all)
  for (int i = 0; i < 5; ++i) {
    f.tick(180, 50);
  }
  // The queue drains in one tick, but loss reports keep arriving: one report batch plus one
  // RTT, here srtt 120 ms -> hangover 120 + 100 + 100 = 320 ms after the last queueing tick
  for (int i = 0; i < 3; ++i) {
    const auto d = f.tick(30, 50, 120);
    EXPECT_EQ(d.fec_percentage, 10) << "t=" << f.now;
    EXPECT_LT(d.signals.loss_envelope, 0.001) << "t=" << f.now;
  }
  // The windowed loss ratio still holds the congestion loss, and must not size FEC either
  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(f.tick(30, 0, 120).fec_percentage, 10) << "t=" << f.now;
  }

  // Loss well after the hangover is random loss again: FEC reacts within one tick
  // (40 of the window's 800 packets)
  const auto d = f.tick(30, 40, 30);
  ASSERT_GT(d.bitrate_kbps, 2'000);
  EXPECT_GT(d.fec_percentage, 10);
  EXPECT_NEAR(d.signals.loss_envelope, 0.05, 0.001);
}

TEST(AbrControllerTests, LossReportedAsTheQueueBuildsIsCongestionLoss) {
  feeder_t f;
  ASSERT_EQ(f.clean_until(12'000).fec_percentage, 10);

  // The first tick with a full queue: the raw sample shows it, the 200 ms minimum does not yet
  const auto onset = f.tick(180, 50);
  EXPECT_LT(onset.signals.queue_delay_ms, 15.0);
  EXPECT_EQ(onset.fec_percentage, 10);
  EXPECT_LT(onset.signals.loss_envelope, 0.001);
  const auto next = f.tick(180, 50);
  EXPECT_GE(next.signals.queue_delay_ms, 15.0);
  EXPECT_EQ(next.fec_percentage, 10);
}

TEST(AbrControllerTests, FecReleasesSoonAfterALossBurst) {
  // One 200 ms burst of 20% random loss
  simulator_t sim {owner_params(), loss_link([](std::int64_t t) {
                     return (t > 12'000 && t <= 12'200) ? 0.2 : 0.0;
                   }),
                   5};
  sim.run(30'000);

  const auto up = sim.first_time(12'000, [](const auto &s) {
    return s.decision.fec_percentage > 10;
  });
  ASSERT_GE(up, 0);
  EXPECT_LE(up - 12'000, 400);

  // Clean for the 3 s minimum, then one quantum per loss window plus hangover
  // (500 + 30 + 100 + 100 ms), never back up
  const auto downs = fec_decreases(sim, 12'000);
  ASSERT_FALSE(downs.empty());
  EXPECT_GE(downs.front().first - 12'300, 3'000);
  EXPECT_LE(downs.front().first - 12'300, 3'900);
  for (std::size_t i = 0; i < downs.size(); ++i) {
    const int before = i == 0 ? sim.history[downs[i].first / simulator_t::tick_ms - 2].decision.fec_percentage : downs[i - 1].second;
    EXPECT_EQ(before - downs[i].second, 5) << "step " << i;
    if (i > 0) {
      EXPECT_GE(downs[i].first - downs[i - 1].first, 700) << "step " << i;
    }
  }
  EXPECT_EQ(downs.back().second, 10);
  EXPECT_LE(downs.back().first - 12'300, 8'000);
  int ups = 0;
  for (const auto &step : sim.history) {
    ups += (step.t > up && step.decision.fec_changed && step.decision.fec_percentage > 10 &&
            step.decision.fec_percentage > sim.history[step.t / simulator_t::tick_ms - 2].decision.fec_percentage) ?
             1 :
             0;
  }
  EXPECT_EQ(ups, 0);
}

TEST(AbrControllerTests, FecHoldsAcrossTheGapsOfSustainedBurstLoss) {
  // Wi-Fi-like: a 200 ms burst of 30% loss every 2 s (P3's mean clean gap is 1.9 s) for 40 s
  simulator_t sim {owner_params(), loss_link([](std::int64_t t) {
                     return (t >= 12'000 && t < 52'000 && t % 2'000 < 200) ? 0.3 : 0.0;
                   }),
                   5};
  sim.run(70'000);

  const auto up = sim.first_time(12'000, [](const auto &s) {
    return s.decision.fec_percentage > 10;
  });
  ASSERT_GE(up, 0);
  // No release between bursts
  const auto downs = fec_decreases(sim, up);
  for (const auto &[t, fec] : downs) {
    EXPECT_GE(t, 52'000) << "FEC fell to " << fec << " at t=" << t;
  }
  // After the last burst it releases, once clean for the 3 s minimum (2 x the ~1.4 s clean
  // gaps between bursts is less)
  ASSERT_FALSE(downs.empty());
  EXPECT_GE(downs.front().first - 50'300, 3'000);
  EXPECT_EQ(sim.history.back().decision.fec_percentage, 10);
}

TEST(AbrControllerTests, FecHoldLengthensAfterAGapLongerThanTheMinimum) {
  // Bursts 1.5 s apart, one 5 s gap, then bursts 4 s apart: at most one partial release
  // (in the 5 s gap); after it the hold is 2 x 5 s, so the 4 s gaps release nothing
  const std::vector<std::int64_t> bursts {12'000, 13'500, 15'000, 20'000, 24'000, 28'000, 32'000, 36'000};
  simulator_t sim {owner_params(), loss_link([bursts](std::int64_t t) {
                     for (const auto b : bursts) {
                       if (t >= b && t < b + 200) {
                         return 0.3;
                       }
                     }
                     return 0.0;
                   }),
                   5};
  sim.run(40'000);

  const auto downs = fec_decreases(sim, 12'000);
  int in_long_gap = 0;
  for (const auto &[t, fec] : downs) {
    if (t > 15'200 && t < 20'000) {
      ++in_long_gap;
    } else {
      ADD_FAILURE() << "FEC fell to " << fec << " at t=" << t;
    }
  }
  EXPECT_LE(in_long_gap, 2);
  EXPECT_GT(sim.history.back().decision.fec_percentage, 10);
}

TEST(AbrControllerTests, FecFitsTheBudgetAtTheBitrateFloor) {
  // Heavy random loss raises FEC to 40%, then a deep capacity drop takes the wire budget to
  // the floor: video cannot go below 2 000 kbps, so FEC has to shrink to fit the budget
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return t >= 15'000 ? 1'000.0 : 60'000.0;
  };
  link.random_loss = [](std::int64_t t, std::mt19937 &) {
    return t >= 10'000 ? 0.12 : 0.0;
  };
  simulator_t sim {owner_params(), link, 5};
  sim.run(30'000);

  bool at_floor = false;
  bool raised = false;
  for (const auto &step : sim.history) {
    const auto &d = step.decision;
    raised = raised || d.fec_percentage == 40;
    if (d.bitrate_kbps == 2'000) {
      at_floor = true;
      ASSERT_LE(2'000 * (100 + d.fec_percentage), d.wire_budget_kbps * 100 + 100) << "t=" << step.t;
    }
  }
  EXPECT_TRUE(raised);
  EXPECT_TRUE(at_floor);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, FixedEncoderReportsTheBitrateItIsFixedAt) {
  abr::controller_t controller {owner_params(), 0};
  controller.set_adapt_bitrate(false, 8'000);
  EXPECT_EQ(controller.bitrate_kbps(), 8'000);
  // FEC may use what the wire ceiling leaves over at 8 Mbps, within abr_fec_max
  abr::tick_input_t input;
  abr::decision_t d;
  for (int i = 1; i <= 100; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 100;
    input.packets_lost = i > 30 ? 30 : 0;
    input.blocks_reported = input.packets_lost ? 1 : 0;
    input.rtt_valid = true;
    input.rtt_sample_ms = 30;
    input.srtt_ms = 30;
    d = controller.update(input);
    ASSERT_EQ(d.bitrate_kbps, 8'000);
    ASSERT_LE(8'000 * (100 + d.fec_percentage), ceiling_kbps * 120);
  }
  EXPECT_EQ(d.fec_percentage, 40);

  // Fixed at 0 (never applied a change) means the initial bitrate, the ceiling
  abr::controller_t ceiling {owner_params(), 0};
  ceiling.set_adapt_bitrate(false);
  EXPECT_EQ(ceiling.bitrate_kbps(), ceiling_kbps);
}

TEST(AbrControllerTests, LossReportedAfterTheQueueDrainsDoesNotCutTheBitrate) {
  feeder_t f;
  ASSERT_EQ(f.clean_until(12'000).bitrate_kbps, ceiling_kbps);

  // 1.5 s of heavy congestion: the controller cuts
  int cuts = 0;
  for (int i = 0; i < 15; ++i) {
    cuts += f.tick(180, 80).action == abr::action_e::decrease ? 1 : 0;
  }
  ASSERT_GE(cuts, 1);
  // Let the decrease hold and drain window expire with the queue still up but no new loss
  for (int i = 0; i < 25; ++i) {
    f.tick(180, 0);
  }
  // Last congestion burst, then the queue empties while its loss is still being reported
  for (int i = 0; i < 3; ++i) {
    f.tick(180, 90);
  }
  for (int i = 0; i < 3; ++i) {
    const auto d = f.tick(30, 90, 120);
    EXPECT_NE(d.action, abr::action_e::decrease) << "t=" << f.now;
    EXPECT_EQ(d.signals.reasons & (abr::reason_loss_severe | abr::reason_loss_only), 0u) << "t=" << f.now;
  }
  // The windowed loss is still severe while those reports age out: no cut either
  for (int i = 0; i < 5; ++i) {
    const auto d = f.tick(30, 0, 120);
    EXPECT_NE(d.action, abr::action_e::decrease) << "t=" << f.now;
  }
}

TEST(AbrControllerTests, StartsAtCeilingWithConfiguredFec) {
  const abr::controller_t controller {owner_params(), 0};

  EXPECT_EQ(controller.bitrate_kbps(), ceiling_kbps);
  EXPECT_EQ(controller.fec_percentage(), 20);
  EXPECT_DOUBLE_EQ(controller.wire_max_kbps(), ceiling_kbps * 1.2);
}

TEST(AbrControllerTests, CleanLinkNeverChangesBitrate) {
  simulator_t sim {owner_params(20, 20), link_t {}};
  sim.run(60'000);

  EXPECT_EQ(sim.bitrate_changes(0, 60'000), 0);
  for (const auto &step : sim.history) {
    ASSERT_EQ(step.decision.bitrate_kbps, ceiling_kbps);
    ASSERT_EQ(step.decision.fec_percentage, 20);
    ASSERT_FALSE(step.decision.fec_changed);
  }
}

TEST(AbrControllerTests, CleanMeshLinkStaysAtCeilingWithAdaptiveFec) {
  // P1 mesh-good: 30 ms RTT, 2 ms jitter, 0.1% random loss, 60 Mbps cap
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
  simulator_t sim {owner_params(), link, 3};
  sim.run(90'000);

  EXPECT_EQ(sim.bitrate_changes(0, 90'000), 0);
  EXPECT_EQ(sim.history.back().decision.bitrate_kbps, ceiling_kbps);
  // FEC settles at the minimum once the link has proven clean, which never lowers the bitrate
  EXPECT_EQ(sim.history.back().decision.fec_percentage, 10);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, ShortLossBurstRaisesFecButKeepsBitrate) {
  link_t link;
  link.random_loss = [](std::int64_t t, std::mt19937 &) {
    return (t > 10'000 && t <= 10'200) ? 0.2 : 0.0;
  };
  simulator_t sim {owner_params(), link, 5};
  sim.run(20'000);

  EXPECT_EQ(sim.first_time(0, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  }),
            -1);
  const auto fec_up = sim.first_time(10'000, [](const auto &s) {
    return s.decision.fec_percentage > 10;
  });
  ASSERT_GE(fec_up, 0);
  EXPECT_LE(fec_up - 10'000, 500);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, SustainedLossTriggersFecWithin500msThenDecrease) {
  link_t link;
  link.random_loss = [](std::int64_t t, std::mt19937 &) {
    return t > 10'000 ? 0.12 : 0.0;
  };
  simulator_t sim {owner_params(), link, 5};
  sim.run(25'000);

  const auto fec_up = sim.first_time(10'000, [](const auto &s) {
    return s.decision.fec_changed;
  });
  ASSERT_GE(fec_up, 0);
  EXPECT_LE(fec_up - 10'000, 500);

  const auto decrease = sim.first_time(10'000, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  ASSERT_GE(decrease, 0);
  EXPECT_LE(decrease - 10'000, 1'000);

  // Loss that does not respond to lower bitrate is Wi-Fi loss: only a bounded number of cuts
  int decreases = 0;
  for (const auto &step : sim.history) {
    decreases += step.decision.action == abr::action_e::decrease ? 1 : 0;
  }
  EXPECT_LE(decreases, 2);
  EXPECT_GE(sim.history.back().decision.bitrate_kbps, ceiling_kbps * 0.6);
  EXPECT_EQ(sim.history.back().decision.fec_percentage, 40);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, LossWithQueueingCutsWithin500ms) {
  // Policed bottleneck with a short queue: overflow loss plus queueing delay
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return t >= 10'000 ? 9'000.0 : 60'000.0;
  };
  link.queue_ms = 40.0;
  simulator_t sim {owner_params(), link, 5};
  sim.run(20'000);

  const auto decrease = sim.first_time(10'000, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  ASSERT_GE(decrease, 0);
  EXPECT_LE(decrease - 10'000, 500);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, RttGradientBacksOffBeforeAnyLoss) {
  // Deep buffer: the queue grows for seconds before it would overflow
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return t >= 10'000 ? 14'000.0 : 60'000.0;
  };
  link.queue_ms = 2'000.0;
  simulator_t sim {owner_params(), link, 5};
  sim.run(30'000);

  const auto decrease = sim.first_time(10'000, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  ASSERT_GE(decrease, 0);
  EXPECT_LE(decrease - 10'000, 1'500);
  for (const auto &step : sim.history) {
    ASSERT_EQ(step.lost, 0u) << "loss at t=" << step.t;
  }
  const auto &first_cut = *std::find_if(sim.history.begin(), sim.history.end(), [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  EXPECT_NE(first_cut.decision.signals.reasons & abr::reason_delay, 0u);
  EXPECT_LT(first_cut.decision.signals.loss_ratio, 0.001);

  // The queue drains and stays short afterwards
  double max_late_queue = 0;
  for (const auto &step : sim.history) {
    if (step.t >= 15'000) {
      max_late_queue = std::max(max_late_queue, step.queue_delay_ms);
    }
  }
  EXPECT_LT(max_late_queue, 60.0);
}

TEST(AbrControllerTests, CapacityDropRecoversTo90PercentWithin5s) {
  // P4 capacity-drop: 60 -> 12 Mbps at t=30 s for 20 s, 150 ms queue
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return (t >= 30'000 && t < 50'000) ? 12'000.0 : 60'000.0;
  };
  link.random_loss = [](std::int64_t, std::mt19937 &) {
    return 0.001;
  };
  link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
    return std::abs(std::normal_distribution<double> {0.0, 2.0}(rng));
  };
  simulator_t sim {owner_params(), link, 3};
  sim.run(70'000);

  const auto decrease = sim.first_time(30'000, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  ASSERT_GE(decrease, 0);
  EXPECT_LE(decrease - 30'000, 500);

  // p95 queueing delay during the drop: a fixed-rate sender keeps the 150 ms queue full
  std::vector<double> queue;
  for (const auto &step : sim.history) {
    if (step.t >= 30'000 && step.t < 50'000) {
      queue.push_back(step.queue_delay_ms);
    }
  }
  std::sort(queue.begin(), queue.end());
  EXPECT_LE(queue[queue.size() * 95 / 100], 75.0);

  const auto recovered = sim.first_time(50'000, [](const auto &s) {
    return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
  });
  ASSERT_GE(recovered, 0);
  EXPECT_LE(recovered - 50'000, 5'000);
  EXPECT_EQ(sim.history.back().decision.bitrate_kbps, ceiling_kbps);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, QueueDrainWithBunchedAcksKeepsBaseRttAndRecovers) {
  // S4 smoke run: 30 ms path, drop to 2 Mbps (below the floor plus FEC) at t=30 s for 20 s,
  // 150 ms queue. When capacity returns the full queue drains at once and the delayed ping
  // acknowledgements reach the host in the same tick. Before the fix, that tick was read as a
  // 1 ms sample, the 30 s base RTT became 1 ms, the empty link looked congested, and the bitrate
  // stayed at the floor until the end of the run.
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
  simulator_t sim {owner_params(), link, 3};
  sim.enet_rtt = true;
  sim.run(70'000);

  // The scenario really does land several acknowledgements in one tick when the queue drains
  const auto bunched = sim.first_time(50'000, [](const auto &s) {
    return s.acks >= 2;
  });
  ASSERT_GE(bunched, 0);
  EXPECT_LE(bunched - 50'000, 500);

  for (const auto &step : sim.history) {
    if (step.t >= 1'000) {
      ASSERT_GE(step.decision.signals.base_rtt_ms, 25u) << "t=" << step.t;
    }
  }

  const auto decrease = sim.first_time(30'000, [](const auto &s) {
    return s.decision.action == abr::action_e::decrease;
  });
  ASSERT_GE(decrease, 0);
  EXPECT_LE(decrease - 30'000, 1'000);
  EXPECT_LE(sim.history[49'000 / simulator_t::tick_ms].decision.bitrate_kbps, 3'000);

  // The empty link reads as empty again one tick after the drain
  const auto drained = sim.first_time(50'000, [](const auto &s) {
    return s.decision.signals.queue_delay_ms < 15.0;
  });
  ASSERT_GE(drained, 0);
  EXPECT_LE(drained - 50'000, 300);

  // The wire budget ramps back to the ceiling, and so does the encoder bitrate: the loss
  // reported during and right after the drop is congestion loss and must not raise FEC
  const auto recovered = sim.first_time(50'000, [&](const auto &s) {
    return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
  });
  ASSERT_GE(recovered, 0);
  EXPECT_LE(recovered - 50'000, 5'000);
  const auto video = sim.first_time(50'000, [](const auto &s) {
    return s.decision.bitrate_kbps >= 0.9 * ceiling_kbps;
  });
  ASSERT_GE(video, 0);
  EXPECT_LE(video - 50'000, 5'000);
  // FEC stays at the minimum the whole time after the starting FEC is released at 10 s
  for (const auto &step : sim.history) {
    if (step.t >= 10'500) {
      ASSERT_EQ(step.decision.fec_percentage, 10) << "t=" << step.t;
    }
  }
  EXPECT_EQ(sim.history.back().decision.bitrate_kbps, ceiling_kbps);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, BunchedAcksOnAnUncongestedLinkDoNotCutBitrate) {
  // A return path that stalls for 250 ms every 3 s (Wi-Fi power save, AWDL) and then releases
  // the queued acknowledgements together. Nothing is queued at the bottleneck, so the bitrate
  // must stay at the ceiling.
  link_t link;
  link.capacity_kbps = [](std::int64_t) {
    return 60'000.0;
  };
  link.extra_delay_ms = [](std::int64_t sent, std::mt19937 &rng) {
    const auto phase = sent % 3'000;
    return phase < 250 ? static_cast<double>(250 - phase) : std::abs(std::normal_distribution<double> {0.0, 2.0}(rng));
  };
  simulator_t sim {owner_params(), link, 9};
  sim.enet_rtt = true;
  sim.run(60'000);

  int bunched = 0;
  for (const auto &step : sim.history) {
    bunched += step.acks >= 2 ? 1 : 0;
    ASSERT_NE(step.decision.action, abr::action_e::decrease) << "t=" << step.t;
  }
  EXPECT_GE(bunched, 15);
  EXPECT_EQ(sim.history.back().decision.bitrate_kbps, ceiling_kbps);
}

TEST(AbrControllerTests, SteadyBurstLossDoesNotOscillate) {
  // P2 remote-wifi: bursty loss around 1%, jitter, 40 Mbps cap
  link_t link;
  link.capacity_kbps = [](std::int64_t) {
    return 40'000.0;
  };
  link.queue_ms = 100.0;
  add_burst_loss(link, gilbert_elliott_t {0.02, 0.4, 0.2});
  link.extra_delay_ms = [](std::int64_t, std::mt19937 &rng) {
    std::uniform_real_distribution<double> u {0.0, 1.0};
    return std::abs(std::normal_distribution<double> {0.0, 3.0}(rng)) + (u(rng) < 0.02 ? 12.0 : 0.0);
  };
  simulator_t sim {owner_params(), link, 7};
  sim.run(90'000);

  // GOALS stability: no more than one change per 2 s in a steady profile
  EXPECT_LE(sim.bitrate_changes(10'000, 90'000), 40);
  int min_bitrate = ceiling_kbps;
  for (const auto &step : sim.history) {
    min_bitrate = std::min(min_bitrate, step.decision.bitrate_kbps);
  }
  EXPECT_GE(min_bitrate, ceiling_kbps * 0.5);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, WifiDelaySpikesRaiseAdaptiveFecToItsCap) {
  // P3 remote-wifi-bad with adaptive FEC 10-40% (the earlier suggested values): FEC sizes for the
  // loss, and the bitrate stays within bounds. The bitrate under P3 is covered over 20 seeds by
  // P3SpikesKeepTheBitrateOver20Seeds (a single seed swings with one chance event).
  simulator_t sim {owner_params(), p3_link(), 11};
  sim.run(90'000);
  EXPECT_EQ(sim.history.back().decision.fec_percentage, 40);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, StableBottleneckSettlesWithoutFastOscillation) {
  link_t link;
  link.capacity_kbps = [](std::int64_t) {
    return 12'000.0;
  };
  link.queue_ms = 100.0;
  simulator_t sim {owner_params(), link, 5};
  sim.run(120'000);

  // AIMD must keep probing a fixed bottleneck, but no faster than about one change per 1.5 s
  EXPECT_LE(sim.bitrate_changes(30'000, 120'000), 60);

  // It tracks the bottleneck: average wire rate between 70% and 100% of capacity, short queue
  double wire = 0;
  double max_queue = 0;
  int n = 0;
  for (const auto &step : sim.history) {
    if (step.t >= 30'000) {
      wire += step.decision.bitrate_kbps * (100.0 + step.decision.fec_percentage) / 100.0;
      max_queue = std::max(max_queue, step.queue_delay_ms);
      ++n;
    }
  }
  wire /= n;
  EXPECT_GE(wire, 0.7 * 12'000);
  EXPECT_LE(wire, 12'000);
  EXPECT_LT(max_queue, 80.0);
}

TEST(AbrControllerTests, NeverLeavesBoundsUnderExtremeLoss) {
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return t >= 5'000 ? 500.0 : 60'000.0;
  };
  link.random_loss = [](std::int64_t t, std::mt19937 &) {
    return t >= 5'000 ? 0.6 : 0.0;
  };
  auto params = owner_params();
  params.min_bitrate_kbps = 3'000;
  simulator_t sim {params, link, 9};
  sim.run(30'000);

  EXPECT_EQ(sim.history.back().decision.bitrate_kbps, 3'000);
  EXPECT_TRUE(budget_and_bounds_held(sim));
}

TEST(AbrControllerTests, FecOverheadIsTakenFromTheVideoBitrate) {
  // 8% loss without queueing: below the loss-only threshold, so only FEC reacts
  abr::controller_t controller {owner_params(10, 40), 0};
  abr::tick_input_t input;
  abr::decision_t decision;
  for (int i = 1; i <= 40; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 1000;
    input.packets_lost = i > 30 ? 80 : 0;
    input.rtt_valid = true;
    input.srtt_ms = input.rtt_sample_ms = 30;
    decision = controller.update(input);
    ASSERT_NE(decision.action, abr::action_e::decrease);
  }

  // 2.5 x 8% = 20% of shards lost in bad frames -> 25% FEC
  ASSERT_EQ(decision.fec_percentage, 25);
  EXPECT_EQ(decision.wire_budget_kbps, 17986);
  // 14988 * 1.2 / 1.25: video plus FEC stays at the wire ceiling
  EXPECT_EQ(decision.bitrate_kbps, 14388);
  EXPECT_LE(decision.bitrate_kbps * 1.25, controller.wire_max_kbps());
}

TEST(AbrControllerTests, FecBelowConfiguredNeverRaisesBitrateAboveUpstream) {
  abr::controller_t controller {owner_params(5, 40), 0};
  abr::tick_input_t input;
  for (int i = 1; i <= 400; ++i) {
    input.now_ms = i * 100;
    input.packets_sent = 150;
    input.rtt_valid = true;
    input.srtt_ms = input.rtt_sample_ms = 30;
    const auto decision = controller.update(input);
    ASSERT_LE(decision.bitrate_kbps, ceiling_kbps);
  }
  EXPECT_EQ(controller.fec_percentage(), 5);
  EXPECT_EQ(controller.bitrate_kbps(), ceiling_kbps);
}

TEST(AbrControllerTests, FixedEncoderKeepsBitrateAndCapsFecAtWireCeiling) {
  link_t link;
  link.random_loss = [](std::int64_t t, std::mt19937 &) {
    return t > 5'000 ? 0.15 : 0.0;
  };
  simulator_t sim {owner_params(10, 40), link, 1};
  sim.controller.set_adapt_bitrate(false);
  sim.run(20'000);

  for (const auto &step : sim.history) {
    ASSERT_EQ(step.decision.bitrate_kbps, ceiling_kbps);
    ASSERT_FALSE(step.decision.bitrate_changed);
    ASSERT_LE(step.decision.fec_percentage, 20);
  }
  EXPECT_EQ(sim.history.back().decision.fec_percentage, 20);
}

TEST(AbrControllerTests, SwitchingToFixedEncoderRestoresCeiling) {
  link_t link;
  link.capacity_kbps = [](std::int64_t t) {
    return t >= 5'000 ? 8'000.0 : 60'000.0;
  };
  simulator_t sim {owner_params(), link, 1};
  sim.run(10'000);
  ASSERT_LT(sim.controller.bitrate_kbps(), ceiling_kbps);

  sim.controller.set_adapt_bitrate(false);
  EXPECT_EQ(sim.controller.bitrate_kbps(), ceiling_kbps);
  EXPECT_DOUBLE_EQ(sim.controller.wire_budget_kbps(), sim.controller.wire_max_kbps());
  EXPECT_FALSE(sim.controller.params().adapt_bitrate);
}

TEST(AbrControllerTests, WarmupIgnoresEarlyCongestion) {
  link_t link;
  link.capacity_kbps = [](std::int64_t) {
    return 8'000.0;
  };
  simulator_t sim {owner_params(), link, 1};
  sim.run(1'900);

  for (const auto &step : sim.history) {
    ASSERT_EQ(step.decision.action, abr::action_e::warmup);
    ASSERT_EQ(step.decision.bitrate_kbps, ceiling_kbps);
  }
  sim.run(1'500);
  EXPECT_LT(sim.controller.bitrate_kbps(), ceiling_kbps);
}

TEST(AbrControllerTests, ClampsInvalidParameters) {
  abr::params_t params;
  params.max_bitrate_kbps = 0;
  params.min_bitrate_kbps = 50;
  params.fec_configured = 300;
  params.fec_min = 30;
  params.fec_max = 10;
  const abr::controller_t controller {params, 0};

  EXPECT_EQ(controller.params().max_bitrate_kbps, 1);
  EXPECT_EQ(controller.params().min_bitrate_kbps, 1);
  EXPECT_EQ(controller.params().fec_configured, 255);
  EXPECT_EQ(controller.params().fec_max, 30);
  EXPECT_EQ(controller.fec_percentage(), 30);
}

TEST(AbrControllerTests, NoFeedbackAndNoRttIsHarmless) {
  abr::controller_t controller {owner_params(), 0};
  abr::tick_input_t input;
  for (int i = 1; i <= 100; ++i) {
    input.now_ms = i * 100;
    const auto decision = controller.update(input);
    ASSERT_DOUBLE_EQ(decision.signals.loss_ratio, 0.0);
    ASSERT_DOUBLE_EQ(decision.signals.queue_delay_ms, 0.0);
    ASSERT_FALSE(decision.bitrate_changed);
  }
}

TEST(AbrControllerTests, NamesAndReasons) {
  EXPECT_STREQ(abr::action_name(abr::action_e::warmup), "warmup");
  EXPECT_STREQ(abr::action_name(abr::action_e::hold), "hold");
  EXPECT_STREQ(abr::action_name(abr::action_e::decrease), "decrease");
  EXPECT_STREQ(abr::action_name(abr::action_e::increase), "increase");
  EXPECT_STREQ(abr::action_name(abr::action_e::probe), "probe");
  EXPECT_STREQ(abr::action_name(static_cast<abr::action_e>(42)), "unknown");

  EXPECT_EQ(abr::reasons_string(abr::reason_none), "none");
  EXPECT_EQ(abr::reasons_string(abr::reason_delay | abr::reason_loss_with_delay), "delay+loss_with_delay");
  EXPECT_EQ(abr::reasons_string(abr::reason_delay_heavy | abr::reason_loss_heavy | abr::reason_loss_severe | abr::reason_loss_only), "delay_heavy+loss_heavy+loss_severe+loss_only");
}

TEST(AbrControllerTests, MetricsRowMatchesHeader) {
  abr::controller_t controller {owner_params(), 0};
  abr::tick_input_t input;
  input.now_ms = 100;
  input.packets_sent = 10;
  input.rtt_valid = true;
  input.srtt_ms = 31;
  input.rttvar_ms = 4;
  input.rtt_sample_ms = 30;
  const auto decision = controller.update(input);

  const auto header = abr::metrics_csv_header();
  const auto row = abr::metrics_csv_row(100, input, decision, true);
  EXPECT_EQ(std::count(header.begin(), header.end(), ','), std::count(row.begin(), row.end(), ','));
  EXPECT_TRUE(row.starts_with("100,10,"));
  EXPECT_TRUE(row.ends_with(",14988,20,0,0,1"));

  input.rtt_valid = false;
  const auto no_rtt = abr::metrics_csv_row(200, input, decision, false);
  EXPECT_EQ(std::count(header.begin(), header.end(), ','), std::count(no_rtt.begin(), no_rtt.end(), ','));
  EXPECT_NE(no_rtt.find(",0,0,0,,,,"), std::string::npos);
  EXPECT_TRUE(no_rtt.ends_with(",0"));
}
