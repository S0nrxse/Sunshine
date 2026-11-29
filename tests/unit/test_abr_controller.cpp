/**
 * @file tests/unit/test_abr_controller.cpp
 * @brief Tests for the Sunshine-NOAH adaptive bitrate and FEC controller (src/abr/abr_controller.*).
 */

// test includes
#include "../tests_common.h"
#include "abr_test_simulator.h"

// standard includes
#include <algorithm>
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
      const double wire = d.bitrate_kbps * (100.0 + d.fec_percentage) / 100.0;
      if (d.bitrate_kbps > params.min_bitrate_kbps && wire > d.wire_budget_kbps + 1.0) {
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

}  // namespace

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

  // The wire budget ramps back to the ceiling. The encoder bitrate then waits for the FEC
  // release (the loss reported during the drop raised FEC to 40%, which holds for 10 s).
  const auto recovered = sim.first_time(50'000, [&](const auto &s) {
    return s.decision.wire_budget_kbps >= 0.9 * sim.controller.wire_max_kbps();
  });
  ASSERT_GE(recovered, 0);
  EXPECT_LE(recovered - 50'000, 5'000);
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

TEST(AbrControllerTests, WifiDelaySpikesDoNotCollapseBitrate) {
  // P3 remote-wifi-bad: +50-110 ms spikes in 20% of 100 ms windows, ~3% bursty loss, 30 Mbps cap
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
  simulator_t sim {owner_params(), link, 11};
  sim.run(90'000);

  EXPECT_LE(sim.bitrate_changes(10'000, 90'000), 40);
  int delay_cuts = 0;
  int min_bitrate = ceiling_kbps;
  for (const auto &step : sim.history) {
    min_bitrate = std::min(min_bitrate, step.decision.bitrate_kbps);
    if (step.decision.action == abr::action_e::decrease && (step.decision.signals.reasons & abr::reason_delay)) {
      ++delay_cuts;
    }
  }
  EXPECT_GE(min_bitrate, ceiling_kbps * 0.5);
  EXPECT_LE(delay_cuts, 3);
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
