/**
 * @file src/abr/abr_controller.cpp
 * @brief Definitions for the Sunshine-NOAH adaptive bitrate and FEC controller.
 */
// standard includes
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

// local includes
#include "abr_controller.h"

namespace abr {

  namespace {
    /**
     * @brief Convert to int, saturating at the int range (NaN gives 0).
     *
     * `std::lround()` returns `long`, which is 32-bit on Windows, and a double-to-int cast
     * outside the range is undefined, so every conversion of a computed rate goes through this.
     *
     * @param value Value to convert (rounded toward zero).
     * @return Saturated int.
     */
    int saturate_int(double value) {
      if (std::isnan(value)) {
        return 0;
      }
      return static_cast<int>(std::clamp(value, static_cast<double>(std::numeric_limits<int>::min()), static_cast<double>(std::numeric_limits<int>::max())));
    }
  }  // namespace

  const char *action_name(action_e action) {
    switch (action) {
      case action_e::warmup:
        return "warmup";
      case action_e::hold:
        return "hold";
      case action_e::decrease:
        return "decrease";
      case action_e::increase:
        return "increase";
      case action_e::probe:
        return "probe";
    }
    return "unknown";
  }

  std::string reasons_string(unsigned reasons) {
    static constexpr struct {
      unsigned flag;
      const char *name;
    } names[] = {
      {reason_delay, "delay"},
      {reason_delay_heavy, "delay_heavy"},
      {reason_loss_heavy, "loss_heavy"},
      {reason_loss_with_delay, "loss_with_delay"},
      {reason_loss_severe, "loss_severe"},
      {reason_loss_only, "loss_only"},
    };

    std::string out;
    for (const auto &entry : names) {
      if (reasons & entry.flag) {
        if (!out.empty()) {
          out += '+';
        }
        out += entry.name;
      }
    }
    return out.empty() ? "none" : out;
  }

  controller_t::controller_t(const params_t &params, std::int64_t start_ms):
      params_ {params},
      start_ms_ {start_ms},
      last_ms_ {start_ms} {
    params_.max_bitrate_kbps = std::max(params_.max_bitrate_kbps, 1);
    params_.min_bitrate_kbps = std::clamp(params_.min_bitrate_kbps, 1, params_.max_bitrate_kbps);
    params_.fec_configured = std::clamp(params_.fec_configured, 0, 255);
    params_.fec_min = std::clamp(params_.fec_min, 0, 255);
    params_.fec_max = std::clamp(params_.fec_max, params_.fec_min, 255);

    wire_max_ = params_.max_bitrate_kbps * (100.0 + params_.fec_configured) / 100.0;
    wire_min_ = std::min(wire_max_, params_.min_bitrate_kbps * (100.0 + params_.fec_min) / 100.0);
    wire_ = wire_max_;
    fec_ = std::clamp(params_.fec_configured, params_.fec_min, fec_cap());
    bitrate_kbps_ = compute_bitrate();

    // Start at the configured FEC and keep it until the link has been clean for a while
    last_fec_up_ = start_ms;
    last_fec_change_ = start_ms;
  }

  void controller_t::set_adapt_bitrate(bool enabled, int fixed_kbps) {
    params_.adapt_bitrate = enabled;
    if (!enabled) {
      fixed_bitrate_kbps_ = fixed_kbps > 0 ? std::clamp(fixed_kbps, 1, params_.max_bitrate_kbps) : params_.max_bitrate_kbps;
      // No AIMD any more: the budget is what the fixed bitrate and the largest allowed FEC use
      fec_ = std::min(fec_, fec_cap());
      wire_ = fixed_bitrate_kbps_ * (100.0 + fec_cap()) / 100.0;
      congestion_rate_ = 0.0;
    }
    bitrate_kbps_ = compute_bitrate();
  }

  int controller_t::fec_cap() const {
    if (params_.adapt_bitrate) {
      return params_.fec_max;
    }

    // With a fixed encoder bitrate, FEC may only use what the wire ceiling leaves over.
    const auto fixed = fixed_bitrate_kbps_ > 0 ? fixed_bitrate_kbps_ : params_.max_bitrate_kbps;
    const auto spare = std::clamp(saturate_int(std::floor(100.0 * wire_max_ / fixed - 100.0 + 1e-9)), 0, 255);
    return std::clamp(spare, params_.fec_min, params_.fec_max);
  }

  int controller_t::compute_bitrate() const {
    if (!params_.adapt_bitrate) {
      return fixed_bitrate_kbps_ > 0 ? fixed_bitrate_kbps_ : params_.max_bitrate_kbps;
    }

    const auto raw = saturate_int(std::floor(wire_ * 100.0 / (100.0 + fec_) + 1e-9));
    return std::clamp(raw, params_.min_bitrate_kbps, params_.max_bitrate_kbps);
  }

  void controller_t::update_loss(const tick_input_t &input, signals_t &signals) {
    const auto &tuning = params_.tuning;
    const auto now = input.now_ms;

    const auto tick_denominator = std::max(input.packets_sent, input.packets_lost);
    const double tick_loss = tick_denominator ? static_cast<double>(input.packets_lost) / tick_denominator : 0.0;

    samples_.push_back(sample_t {
      now,
      input.packets_sent,
      input.packets_lost,
      input.blocks_unrecoverable + input.rfi_requests + input.idr_requests,
      input.bytes_sent,
      tick_loss >= tuning.loss_tick_threshold,
      false,
      wire_,
    });
    while (!samples_.empty() && samples_.front().t <= now - tuning.loss_window_ms) {
      samples_.pop_front();
    }

    std::uint64_t sent = 0;
    std::uint64_t lost = 0;
    std::uint64_t bytes = 0;
    double budget = 0.0;
    for (const auto &sample : samples_) {
      sent += sample.sent;
      lost += sample.lost;
      bytes += sample.bytes;
      budget += sample.budget;
      signals.events += sample.events;
      signals.lossy_ticks += sample.lossy ? 1 : 0;
    }

    const auto denominator = std::max(sent, lost);
    signals.loss_ratio = denominator ? static_cast<double>(lost) / static_cast<double>(denominator) : 0.0;
    signals.sent_kbps = static_cast<double>(bytes) * 8.0 / static_cast<double>(tuning.loss_window_ms);

    // The wire carries more than the budget: packet headers, audio, and while lost frames are
    // recovered an encoder overshoot (measured: +6% steady, about +20% during RFI). Rates the
    // controller measures (sent, delivered, capacity) are scaled by this before they become a
    // budget, so a cut "below capacity" is below capacity on the wire. Never above 1: an encoder
    // that sends less than its budget (static content) does not raise the targets.
    const double window_budget_kbps = samples_.empty() ? 0.0 : budget / static_cast<double>(samples_.size());
    budget_per_sent_ = signals.sent_kbps > 0.0 && window_budget_kbps > 0.0 ? std::clamp(window_budget_kbps / signals.sent_kbps, 0.5, 1.0) : 1.0;
  }

  void controller_t::update_rtt(const tick_input_t &input, signals_t &signals) {
    const auto &tuning = params_.tuning;
    const auto now = input.now_ms;

    raw_queue_ms_ = 0.0;
    if (input.rtt_valid) {
      auto sample = input.rtt_sample_ms ? input.rtt_sample_ms : input.srtt_ms;

      // The propagation RTT does not halve within the base window, so a raw sample below half
      // of the current minimum is a bad reconstruction, not a faster path. Use the smoothed
      // RTT, which never undercuts the smallest real sample, so neither minimum can latch onto
      // it. A genuinely faster path still lowers the minimum: the smoothed RTT follows the new
      // samples down, and once the minimum is within a factor of two they are used directly.
      if (!rtt_buckets_.empty()) {
        const auto base = std::min_element(rtt_buckets_.begin(), rtt_buckets_.end(), [](const auto &a, const auto &b) {
                            return a.rtt < b.rtt;
                          })->rtt;
        if (static_cast<std::uint64_t>(sample) * 2 < base) {
          sample = std::max(sample, input.srtt_ms);
        }
      }

      rtt_short_.push_back(rtt_point_t {now, sample});

      const auto bucket_start = now - (now % 1000);
      if (rtt_buckets_.empty() || rtt_buckets_.back().t != bucket_start) {
        rtt_buckets_.push_back(rtt_point_t {bucket_start, sample});
      } else {
        rtt_buckets_.back().rtt = std::min(rtt_buckets_.back().rtt, sample);
      }
    }

    // The deque keeps the longer of the two windows; each minimum filters by time
    while (!rtt_short_.empty() && rtt_short_.front().t <= now - std::max({tuning.rtt_short_window_ms, tuning.rtt_sustained_window_ms, tuning.rtt_bottleneck_window_ms})) {
      rtt_short_.pop_front();
    }
    while (!rtt_buckets_.empty() && rtt_buckets_.front().t + 1000 <= now - tuning.rtt_base_window_ms) {
      rtt_buckets_.pop_front();
    }

    if (rtt_short_.empty() || rtt_buckets_.empty()) {
      return;
    }

    auto short_min = rtt_short_.back().rtt;
    auto sustained_min = rtt_short_.back().rtt;
    auto bottleneck_min = rtt_short_.back().rtt;
    for (const auto &point : rtt_short_) {
      if (point.t > now - tuning.rtt_bottleneck_window_ms) {
        bottleneck_min = std::min(bottleneck_min, point.rtt);
      }
      if (point.t > now - tuning.rtt_short_window_ms) {
        short_min = std::min(short_min, point.rtt);
      }
      if (point.t > now - tuning.rtt_sustained_window_ms) {
        sustained_min = std::min(sustained_min, point.rtt);
      }
    }
    auto base = rtt_buckets_.front().rtt;
    for (const auto &bucket : rtt_buckets_) {
      base = std::min(base, bucket.rtt);
    }

    signals.short_rtt_ms = short_min;
    signals.base_rtt_ms = base;
    signals.queue_delay_ms = short_min > base ? static_cast<double>(short_min - base) : 0.0;
    signals.sustained_queue_ms = sustained_min > base ? static_cast<double>(sustained_min - base) : 0.0;
    signals.bottleneck_queue_ms = bottleneck_min > base ? static_cast<double>(bottleneck_min - base) : 0.0;
    const auto latest = input.rtt_valid ? rtt_short_.back().rtt : 0;
    raw_queue_ms_ = latest > base ? static_cast<double>(latest - base) : 0.0;

    // Delay gradient: how fast the queue grows. If the queue grows at g ms per ms while
    // we send at rate S, the bottleneck drains at about S / (1 + g).
    queue_history_.emplace_back(now, signals.queue_delay_ms);
    while (queue_history_.size() > 1 && queue_history_.front().first < now - tuning.gradient_window_ms) {
      queue_history_.pop_front();
    }
    const auto &[oldest_t, oldest_q] = queue_history_.front();
    if (now > oldest_t) {
      signals.delay_gradient = (signals.queue_delay_ms - oldest_q) / static_cast<double>(now - oldest_t);
    }
  }

  action_e controller_t::update_wire(const tick_input_t &input, signals_t &signals) {
    const auto &tuning = params_.tuning;
    const auto now = input.now_ms;

    if (now - start_ms_ < tuning.warmup_ms) {
      signals.clean = true;
      return action_e::warmup;
    }

    const auto queue = signals.queue_delay_ms;
    const bool queueing = queue >= tuning.delay_threshold_ms / 2.0;
    // While the queue is up, all loss is congestion signal. Once it is down, loss still
    // reported from the queueing episode (the hangover) is old news and must not cut again.
    const auto loss = queue_up_ ? signals.loss_ratio : random_loss_;
    const auto lossy_ticks = queue_up_ ? signals.lossy_ticks : random_lossy_ticks_;

    // A `delay` cut needs evidence that the queue is ours:
    // - sending above a bottleneck rate we already hit (a queue-driven cut set it): the minimum
    //   over the shorter bottleneck window at the threshold is enough;
    // - otherwise a standing queue (every sample over the sustained window) that is not
    //   shrinking. A Wi-Fi delay spike (P3) passes the 200 ms minimum but not the standing
    //   condition; a probe a few percent over capacity grows the queue slowly, so any growth
    //   counts.
    // The immediate `delay_heavy` path below is unchanged.
    const bool above_bottleneck = bottleneck_rate_ > 0.0 && signals.sent_kbps * budget_per_sent_ > bottleneck_rate_;
    const bool growing = signals.delay_gradient > 0.0;
    unsigned reasons = reason_none;
    const bool standing = above_bottleneck ? signals.bottleneck_queue_ms >= tuning.delay_threshold_ms : signals.sustained_queue_ms >= tuning.delay_threshold_ms && growing;
    if (queue >= tuning.delay_threshold_ms && standing) {
      reasons |= reason_delay;
    }
    if (queue >= tuning.delay_heavy_ms) {
      reasons |= reason_delay_heavy;
    }
    if (lossy_ticks >= tuning.loss_sustain_ticks && queueing) {
      if (loss >= tuning.loss_with_delay) {
        reasons |= reason_loss_with_delay;
      }
      if (loss >= tuning.loss_heavy) {
        reasons |= reason_loss_heavy;
      }
    }
    // Loss without queueing is handled by FEC first; it only counts once FEC is at its cap
    if (lossy_ticks >= tuning.loss_only_sustain_ticks && !queueing && loss >= tuning.loss_heavy && fec_ >= fec_cap()) {
      reasons |= reason_loss_only;
    }
    if (lossy_ticks >= tuning.loss_sustain_ticks && loss >= tuning.loss_severe) {
      reasons |= reason_loss_severe;
    }
    signals.reasons = reasons;
    signals.congested = reasons != reason_none;

    // Loss conditions require several lossy ticks, and `delay` a queue sustained over its window,
    // so every congestion reason is confirmed when it is raised
    const bool confirmed = signals.congested;

    signals.clean = !signals.congested && loss < tuning.loss_clean && queue < tuning.delay_clean_ms;
    if (!signals.clean) {
      last_dirty_ = now;
    } else if (now - last_dirty_ >= tuning.clean_hold_ms) {
      loss_only_cuts_ = 0;
    }

    if (!params_.adapt_bitrate) {
      return action_e::hold;
    }

    // Loss without queueing is most likely Wi-Fi loss rather than congestion. Cut gently,
    // and stop cutting once cuts have not reduced it: FEC handles that loss instead.
    const bool loss_only = reasons == reason_loss_only;
    if (confirmed && !(loss_only && loss_only_cuts_ >= tuning.loss_only_cut_limit)) {
      // A loss-only cut is a hedge, not a congestion response: it keeps the steady spacing
      if (loss_only) {
        const auto last_change = std::max(last_decrease_, last_increase_);
        if (last_change >= 0 && now - last_change < tuning.steady_change_interval_ms) {
          return action_e::hold;
        }
      }
      const auto hold = std::max<std::int64_t>(tuning.decrease_hold_ms, input.rtt_valid ? input.srtt_ms + 200 : 0);
      if (last_decrease_ >= 0 && now - last_decrease_ < hold) {
        return action_e::hold;
      }

      const bool draining = last_decrease_ >= 0 && now - last_decrease_ < tuning.drain_window_ms;
      const bool queue_improving = queue <= queue_at_decrease_ * tuning.improving_ratio || queue < tuning.delay_threshold_ms;
      const bool loss_improving = loss <= loss_at_decrease_ * tuning.improving_ratio || loss < tuning.loss_with_delay;
      if (draining && queue_improving && loss_improving) {
        return action_e::hold;
      }

      double target;
      if (loss_only) {
        // Come back to this budget in one step once the loss is gone (no queue: not a capacity limit)
        loss_only_restore_ = std::max(loss_only_restore_, wire_);
        target = wire_ * tuning.beta_loss_only;
        if (last_decrease_ >= 0 && loss >= loss_at_decrease_ * tuning.loss_only_improvement) {
          ++loss_only_cuts_;
        } else {
          loss_only_cuts_ = 1;
        }
      } else {
        double factor = tuning.beta_max;
        if (reasons & (reason_delay | reason_loss_with_delay)) {
          factor = std::min(factor, tuning.beta_delay);
        }
        if (reasons & reason_delay_heavy) {
          factor = std::min(factor, tuning.beta_delay_heavy);
        }
        if (reasons & (reason_loss_heavy | reason_loss_severe | reason_loss_with_delay)) {
          factor = std::min(factor, std::clamp(1.0 - tuning.beta_loss_slope * loss, tuning.beta_min, tuning.beta_max));
        }
        target = wire_ * std::max(factor, tuning.beta_min);

        // The first heavy cut of an episode goes below the delivered rate in one step, so the
        // queue that built before it drains instead of waiting for a second cut
        const bool first_cut = last_decrease_ < 0 || now - last_decrease_ >= tuning.drain_window_ms;
        if ((reasons & reason_delay_heavy) && first_cut && signals.sent_kbps > 0.0) {
          target = std::min(target, tuning.beta_heavy_first * signals.sent_kbps * (1.0 - loss) * budget_per_sent_);
        }

        // With loss and queueing, the path delivers about sent * (1 - loss): go below that so the queue drains
        if ((reasons & (reason_loss_heavy | reason_loss_with_delay | reason_loss_severe)) && signals.sent_kbps > 0.0) {
          target = std::min(target, tuning.delivered_margin * signals.sent_kbps * (1.0 - loss) * budget_per_sent_);
        }
        // A growing queue tells the bottleneck capacity; go below it so the queue drains
        if (signals.delay_gradient >= tuning.gradient_min && signals.sent_kbps > 0.0) {
          signals.capacity_kbps = signals.sent_kbps / (1.0 + signals.delay_gradient);
          target = std::min(target, tuning.beta_drain * signals.capacity_kbps * budget_per_sent_);
        }
        target = std::max(target, wire_ * tuning.beta_min);
        loss_only_cuts_ = 0;
        loss_only_restore_ = 0.0;
      }

      // Loss without queueing says nothing about capacity: only congestion cuts set the rates
      if (!loss_only) {
        // Probe more slowly when congestion keeps recurring at the same rate (a stable bottleneck)
        if (previous_congestion_rate_ > 0.0 && std::abs(wire_ - previous_congestion_rate_) <= tuning.same_rate_tolerance * previous_congestion_rate_) {
          probe_interval_ = std::min(std::max(probe_interval_, tuning.probe_interval_ms) * 2, tuning.probe_interval_max_ms);
        } else {
          probe_interval_ = tuning.probe_interval_ms;
        }
        previous_congestion_rate_ = wire_;

        congestion_rate_ = signals.capacity_kbps > 0.0 ? std::min(wire_, signals.capacity_kbps * budget_per_sent_) : wire_;
        if (reasons & (reason_delay | reason_delay_heavy | reason_loss_with_delay)) {
          bottleneck_rate_ = congestion_rate_;
          bottleneck_time_ = now;
        }
        congestion_time_ = now;
      }
      wire_ = std::max(wire_min_, std::min(target, wire_));
      last_decrease_ = now;
      last_dirty_ = now;
      queue_at_decrease_ = queue;
      loss_at_decrease_ = loss;
      increase_streak_ = 0;
      return action_e::decrease;
    }

    if (congestion_rate_ > 0.0 && now - congestion_time_ > tuning.congestion_memory_ms) {
      congestion_rate_ = 0.0;
    }
    if (bottleneck_rate_ > 0.0 && now - bottleneck_time_ > tuning.congestion_memory_ms) {
      bottleneck_rate_ = 0.0;
    }

    if (!signals.clean || wire_ >= wire_max_ || now - last_dirty_ < tuning.clean_hold_ms) {
      return action_e::hold;
    }
    if (last_increase_ >= 0 && now - last_increase_ < tuning.increase_interval_ms) {
      return action_e::hold;
    }
    // Near a known congestion rate (steady conditions), probes and the return after loss-only
    // cuts come at most once per `steady_change_interval_ms` after any change. Once the probe
    // finds the old rate gone, it is forgotten and the fast ramp keeps its own spacing.
    const auto last_change = std::max(last_decrease_, last_increase_);
    const bool steady_wait = last_change >= 0 && now - last_change < tuning.steady_change_interval_ms;

    // After loss-only cuts, return to the budget before them in one step
    if (loss_only_restore_ > wire_) {
      if (steady_wait) {
        return action_e::hold;
      }
      wire_ = std::min(loss_only_restore_, wire_max_);
      loss_only_restore_ = 0.0;
      last_increase_ = now;
      return action_e::increase;
    }

    const double step_fraction = std::min(tuning.increase_step * std::pow(tuning.increase_accel, increase_streak_), tuning.increase_step_max);
    const double step = wire_max_ * step_fraction;

    if (congestion_rate_ > 0.0) {
      const double zone = std::min(wire_max_, tuning.probe_zone * congestion_rate_);
      if (wire_ < zone) {
        // The one step back toward a known rate after a congestion cut keeps the clean hold only:
        // waiting longer here is what P4 recovery pays when capacity returns right after a cut
        // Return to the probe zone in one step when it is within the largest step
        wire_ = std::min(wire_ + std::max(step, std::min(zone - wire_, wire_max_ * tuning.increase_step_max)), zone);
        ++increase_streak_;
        last_increase_ = now;
        return action_e::increase;
      }

      // Above the old congestion rate with no queue building: the path has more capacity now.
      // A small overshoot builds the queue slowly, so require it to stay nearly empty.
      const auto interval = std::max(probe_interval_, tuning.probe_interval_ms);
      // Steps are sized for the spacing they really get, so probing keeps its average rate
      const auto step_interval = std::max(interval, tuning.steady_change_interval_ms);
      if (wire_ >= congestion_rate_) {
        if (queue >= tuning.probe_clean_ms) {
          probe_dirty_ = true;
        }
        if (!probe_dirty_ && now - last_increase_ >= tuning.probe_confirm_ms) {
          congestion_rate_ = 0.0;
          // Near a bottleneck a queue-driven cut found recently, restart the fast ramp with
          // smaller steps: if the old rate was an underestimate, the first steps would otherwise
          // overshoot the bottleneck far enough to build a large queue before the next cut
          if (bottleneck_rate_ > 0.0) {
            increase_streak_ = tuning.bottleneck_restart_streak;
          }
          return action_e::hold;
        }
        if (now - last_increase_ < interval || steady_wait) {
          return action_e::hold;
        }
        // Some queueing but no congestion: keep probing slowly from here
        congestion_rate_ = wire_ + tuning.probe_step * wire_max_ * static_cast<double>(step_interval) / static_cast<double>(tuning.probe_interval_ms);
      } else if ((last_increase_ >= 0 && now - last_increase_ < interval) || steady_wait) {
        return action_e::hold;
      }

      // Probe at a constant average rate: a longer interval gets a larger step
      const double probe = tuning.probe_step * wire_max_ * static_cast<double>(step_interval) / static_cast<double>(tuning.probe_interval_ms);
      wire_ = std::min(wire_ + probe, wire_max_);
      last_increase_ = now;
      probe_dirty_ = false;
      return action_e::probe;
    }

    wire_ = std::min(wire_ + step, wire_max_);
    ++increase_streak_;
    last_increase_ = now;
    return action_e::increase;
  }

  int controller_t::fec_target(double loss, int cap) const {
    const auto &tuning = params_.tuning;
    const double scaled = std::min(tuning.fec_loss_margin * loss, tuning.fec_loss_cap);
    const double raw = 100.0 * scaled / (1.0 - scaled);
    const int quantum = std::max(1, tuning.fec_quantum);
    const int target = saturate_int(std::ceil(raw / quantum - 1e-9)) * quantum;
    return std::clamp(target, params_.fec_min, cap);
  }

  void controller_t::attribute_loss(const tick_input_t &input, const signals_t &signals) {
    const auto &tuning = params_.tuning;
    const auto now = input.now_ms;

    // Attribute this tick's loss reports. A report arrives up to one report batch plus one
    // RTT after the loss, and is consumed on the next tick, so loss reported that long after
    // the queue fell is still congestion loss. At the onset the filtered queue lags the raw
    // RTT sample (short-window minimum), while the overflow loss is already being reported.
    const double queueing_level = tuning.delay_threshold_ms / 2.0;
    const auto tick = std::max<std::int64_t>(0, now - last_ms_);
    hangover_ms_ = (input.rtt_valid ? static_cast<std::int64_t>(input.srtt_ms) : 0) + tuning.fec_report_interval_ms + tick;
    if (signals.queue_delay_ms >= queueing_level) {
      last_queueing_ = now;
    }
    queue_up_ = signals.queue_delay_ms >= queueing_level || raw_queue_ms_ >= queueing_level;
    const bool congestion = queue_up_ || (last_queueing_ >= 0 && now - last_queueing_ <= hangover_ms_);
    if (!samples_.empty()) {
      samples_.back().congestion = congestion;
    }

    // Random (non-congestion) loss over the loss window
    std::uint64_t sent = 0;
    std::uint64_t lost = 0;
    std::uint64_t random_lost = 0;
    random_lossy_ticks_ = 0;
    for (const auto &sample : samples_) {
      sent += sample.sent;
      lost += sample.lost;
      if (!sample.congestion) {
        random_lost += sample.lost;
        random_lossy_ticks_ += sample.lossy ? 1 : 0;
      }
    }
    const auto denominator = std::max(sent, lost);
    random_loss_ = denominator ? static_cast<double>(random_lost) / static_cast<double>(denominator) : 0.0;
  }

  int controller_t::floor_fec_cap() const {
    if (!params_.adapt_bitrate) {
      return 255;
    }
    // The largest FEC at which the budget still covers the video floor; above it the encoder
    // would be clamped to the floor and video plus FEC would exceed the budget
    const int quantum = std::max(1, params_.tuning.fec_quantum);
    const double room = 100.0 * wire_ / params_.min_bitrate_kbps - 100.0;
    return std::clamp(saturate_int(std::floor(room / quantum + 1e-9)) * quantum, params_.fec_min, 255);
  }

  bool controller_t::update_fec(const tick_input_t &input, signals_t &signals) {
    const auto &tuning = params_.tuning;
    const auto now = input.now_ms;
    const auto cap = std::min(fec_cap(), floor_fec_cap());
    const auto previous = fec_;
    const int quantum = std::max(1, tuning.fec_quantum);
    const auto hangover = hangover_ms_;
    const double random_loss = random_loss_;
    random_loss_history_.emplace_back(now, random_loss);
    while (!random_loss_history_.empty() && random_loss_history_.front().first <= now - tuning.fec_down_hold_ms) {
      random_loss_history_.pop_front();
    }

    // Loss envelope for FEC sizing. Congestion loss is the bitrate controller's job; more FEC
    // would only take bitrate from video.
    const auto dt = std::max<std::int64_t>(0, now - last_ms_);
    const double decay = std::pow(0.5, static_cast<double>(dt) / static_cast<double>(std::max<std::int64_t>(1, tuning.fec_loss_halflife_ms)));
    loss_envelope_ = std::max(loss_envelope_ * decay, random_loss);

    if (fec_ > cap) {
      fec_ = cap;
    }

    if (params_.fec_min < cap) {
      // Clean gaps between ticks whose random loss needs more than the minimum FEC
      if (fec_target(random_loss, cap) > params_.fec_min) {
        if (last_fec_dirty_ >= 0 && fec_episode_) {
          fec_longest_gap_ = std::max(fec_longest_gap_, now - last_fec_dirty_);
        }
        last_fec_dirty_ = now;
      }

      const int target = fec_target(loss_envelope_, cap);
      const auto release_clean = std::max<std::int64_t>(tuning.fec_release_clean_ms, static_cast<std::int64_t>(tuning.fec_release_gap_factor * static_cast<double>(fec_longest_gap_)));
      const auto release_step = tuning.loss_window_ms + hangover;

      if (target > fec_ && (last_fec_change_ < 0 || now - last_fec_change_ >= tuning.fec_up_interval_ms)) {
        fec_ = target;
        fec_episode_ = true;
        last_fec_up_ = now;
        last_fec_change_ = now;
      } else if (fec_episode_ && fec_ > params_.fec_min && last_fec_dirty_ >= 0 && now - last_fec_dirty_ >= release_clean &&
                 now - last_fec_change_ >= release_step) {
        // The episode is over: step down one quantum per loss window, so returning loss stops
        // the release at the level it needs. The envelope keeps only what the new level covers.
        fec_ = std::max(params_.fec_min, fec_ - quantum);
        const double covered = static_cast<double>(fec_) / (100.0 + fec_) / tuning.fec_loss_margin;
        loss_envelope_ = std::min(loss_envelope_, covered * (1.0 - 1e-6));
        last_fec_change_ = now;
      } else if (target < fec_ &&
                 (last_fec_up_ < 0 || now - last_fec_up_ >= tuning.fec_down_hold_ms) &&
                 (last_fec_change_ < 0 || now - last_fec_change_ >= tuning.fec_down_interval_ms)) {
        int floor = params_.fec_min;
        if (fec_episode_) {
          double peak = 0.0;
          for (const auto &[t, ratio] : random_loss_history_) {
            peak = std::max(peak, ratio);
          }
          floor = fec_target(peak, cap);
        }
        if (std::max(target, floor) < fec_) {
          fec_ = std::max(target, floor);
          last_fec_change_ = now;
        }
      }
      if (fec_ <= params_.fec_min) {
        fec_episode_ = false;
        fec_longest_gap_ = 0;
      }
    }
    signals.loss_envelope = loss_envelope_;

    return fec_ != previous;
  }

  decision_t controller_t::update(const tick_input_t &input) {
    decision_t decision;
    auto &signals = decision.signals;

    update_loss(input, signals);
    update_rtt(input, signals);
    attribute_loss(input, signals);
    decision.action = update_wire(input, signals);
    decision.fec_changed = update_fec(input, signals);

    const auto target = compute_bitrate();
    const auto min_change = saturate_int(params_.tuning.min_bitrate_change * params_.max_bitrate_kbps);
    if (target < bitrate_kbps_ ||
        (target > bitrate_kbps_ && (target - bitrate_kbps_ >= min_change || target == params_.max_bitrate_kbps))) {
      decision.bitrate_changed = true;
      bitrate_kbps_ = target;
    }

    last_ms_ = input.now_ms;

    decision.bitrate_kbps = bitrate_kbps_;
    decision.fec_percentage = fec_;
    decision.wire_budget_kbps = saturate_int(std::round(wire_));
    return decision;
  }

  std::string metrics_csv_header() {
    return "t_ms,packets_sent,bytes_sent,packets_lost,blocks_reported,blocks_unrecoverable,rfi_requests,idr_requests,"
           "rtt_sample_ms,srtt_ms,rttvar_ms,base_rtt_ms,short_rtt_ms,queue_delay_ms,delay_gradient,capacity_kbps,"
           "loss_ratio,loss_envelope,lossy_ticks,events,sent_kbps,congested,reasons,action,wire_budget_kbps,bitrate_kbps,"
           "fec_percentage,bitrate_changed,fec_changed,adapt_bitrate";
  }

  std::string metrics_csv_row(std::int64_t elapsed_ms, const tick_input_t &input, const decision_t &decision, bool adapt_bitrate) {
    const auto &s = decision.signals;
    return std::format(
      "{},{},{},{},{},{},{},{},{},{},{},{:.0f},{:.0f},{:.0f},{:.3f},{:.0f},{:.4f},{:.4f},{},{},{:.0f},{},{},{},{},{},{},{},{},{}",
      elapsed_ms,
      input.packets_sent,
      input.bytes_sent,
      input.packets_lost,
      input.blocks_reported,
      input.blocks_unrecoverable,
      input.rfi_requests,
      input.idr_requests,
      input.rtt_valid ? std::to_string(input.rtt_sample_ms) : std::string {},
      input.rtt_valid ? std::to_string(input.srtt_ms) : std::string {},
      input.rtt_valid ? std::to_string(input.rttvar_ms) : std::string {},
      s.base_rtt_ms,
      s.short_rtt_ms,
      s.queue_delay_ms,
      s.delay_gradient,
      s.capacity_kbps,
      s.loss_ratio,
      s.loss_envelope,
      s.lossy_ticks,
      s.events,
      s.sent_kbps,
      s.congested ? 1 : 0,
      reasons_string(s.reasons),
      action_name(decision.action),
      decision.wire_budget_kbps,
      decision.bitrate_kbps,
      decision.fec_percentage,
      decision.bitrate_changed ? 1 : 0,
      decision.fec_changed ? 1 : 0,
      adapt_bitrate ? 1 : 0
    );
  }

}  // namespace abr
