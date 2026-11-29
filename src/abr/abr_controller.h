/**
 * @file src/abr/abr_controller.h
 * @brief Declarations for the Sunshine-NOAH adaptive bitrate and FEC controller.
 *
 * The controller is a pure, dependency-free state machine. Time and network
 * feedback are passed in through `abr::tick_input_t`, which makes it
 * deterministic and unit-testable. See `noah/ABR.md` for the design.
 */
#pragma once

// standard includes
#include <cstdint>
#include <deque>
#include <string>
#include <utility>

namespace abr {

  /**
   * @brief Tunable constants for the controller.
   *
   * The defaults are the values documented in `noah/ABR.md`. They are not exposed
   * as configuration options; tests and future tuning may override them.
   */
  struct tuning_t {
    std::int64_t warmup_ms = 2000;  ///< Ignore congestion signals for this long after the session starts.
    std::int64_t loss_window_ms = 500;  ///< Sliding window for the packet-loss ratio.
    double loss_tick_threshold = 0.03;  ///< A tick whose own loss ratio reaches this counts as a lossy tick.
    int loss_sustain_ticks = 3;  ///< Lossy ticks inside the loss window for loss with queueing delay to count as sustained.
    int loss_only_sustain_ticks = 4;  ///< Lossy ticks inside the loss window for loss without queueing delay to count as sustained.
    double loss_heavy = 0.10;  ///< Sustained loss ratio that is treated as congestion on its own.
    double loss_with_delay = 0.03;  ///< Sustained loss ratio that is congestion when queueing delay is also present.
    double loss_severe = 0.40;  ///< Loss ratio that triggers an immediate decrease.
    int loss_only_cut_limit = 2;  ///< Loss-only decreases that did not reduce loss before loss-only decreases stop.
    double loss_only_improvement = 0.7;  ///< A loss-only decrease helped if the loss fell below this fraction.
    double loss_clean = 0.02;  ///< Loss ratio below which a tick may count as clean.
    double delay_threshold_ms = 30.0;  ///< Queueing delay that is treated as congestion.
    double delay_heavy_ms = 100.0;  ///< Queueing delay that triggers an immediate, deeper decrease.
    double delay_clean_ms = 15.0;  ///< Queueing delay below which a tick may count as clean.
    std::int64_t rtt_short_window_ms = 200;  ///< Window for the short-term RTT minimum (filters spikes).
    std::int64_t rtt_sustained_window_ms = 500;  ///< A `delay` cut needs the RTT minimum over this window at the delay threshold (a standing queue, not a spike).
    std::int64_t rtt_bottleneck_window_ms = 300;  ///< The same, while sending above a bottleneck rate a queue-driven cut found.
    std::int64_t rtt_base_window_ms = 30000;  ///< Window for the base (propagation) RTT minimum.
    double beta_delay = 0.85;  ///< Multiplicative decrease for delay-driven congestion.
    double beta_delay_heavy = 0.70;  ///< Multiplicative decrease for heavy queueing delay.
    double beta_loss_slope = 1.5;  ///< Loss-driven decrease factor is `1 - slope * loss`.
    double beta_loss_only = 0.90;  ///< Decrease for loss without queueing delay (likely Wi-Fi loss, not congestion).
    double delivered_margin = 0.90;  ///< With loss and queueing, the new budget is at most this fraction of the delivered rate.
    std::int64_t gradient_window_ms = 300;  ///< Window for the queueing-delay gradient.
    double gradient_min = 0.05;  ///< Smallest delay gradient (ms per ms) used to estimate capacity.
    double beta_drain = 0.75;  ///< With a capacity estimate, the new budget is at most this fraction of it, to drain the queue.
    double beta_heavy_first = 0.6;  ///< The first `delay_heavy` cut of an episode goes to at most this fraction of the delivered rate.
    double beta_min = 0.50;  ///< Deepest single decrease.
    double beta_max = 0.85;  ///< Shallowest loss-driven decrease.
    std::int64_t decrease_hold_ms = 500;  ///< Minimum spacing of decreases (also at least srtt + 200 ms).
    std::int64_t drain_window_ms = 2000;  ///< After a decrease, further decreases need non-improving signals for this long.
    double improving_ratio = 0.8;  ///< A signal improved if it fell below this fraction of its value at the last decrease.
    std::int64_t clean_hold_ms = 1000;  ///< Clean time required before the first increase.
    std::int64_t increase_interval_ms = 500;  ///< Minimum spacing of increases while no congestion rate is remembered (capacity grew).
    std::int64_t steady_change_interval_ms = 2000;  ///< Probes near a known congestion rate, loss-only cuts and the return after them wait this long after any change.
    double increase_step = 0.075;  ///< First increase step, as a fraction of the wire ceiling.
    double increase_accel = 1.5;  ///< Growth of the step for each consecutive clean increase.
    double increase_step_max = 0.15;  ///< Largest increase step, as a fraction of the wire ceiling.
    int bottleneck_restart_streak = -2;  ///< Fast-ramp streak after a probe forgets the rate near a recent bottleneck (negative: smaller first steps).
    double probe_zone = 0.95;  ///< Below `probe_zone * last congestion rate`, ramp fast; above it, probe slowly.
    double probe_step = 0.02;  ///< Probe step per `probe_interval_ms`, as a fraction of the wire ceiling.
    std::int64_t probe_interval_ms = 1000;  ///< Minimum spacing of probe steps.
    std::int64_t probe_interval_max_ms = 2500;  ///< Probe spacing after repeated congestion at the same rate.
    std::int64_t probe_confirm_ms = 700;  ///< Clean time above the old congestion rate before it is forgotten.
    double probe_clean_ms = 8.0;  ///< Queueing delay must stay below this while confirming a probe.
    double same_rate_tolerance = 0.15;  ///< Congestion within this fraction of the previous congestion rate counts as the same rate.
    std::int64_t congestion_memory_ms = 20000;  ///< How long the last congestion rate is remembered.
    double min_bitrate_change = 0.01;  ///< Smallest encoder bitrate increase worth applying, as a fraction of the ceiling.
    double fec_loss_margin = 2.5;  ///< FEC sizing margin over the loss envelope (bursty loss concentrates in frames).
    double fec_loss_cap = 0.8;  ///< Upper bound on `margin * loss` used for FEC sizing.
    std::int64_t fec_loss_halflife_ms = 8000;  ///< Half-life of the loss envelope used for FEC.
    int fec_quantum = 5;  ///< FEC percentage changes are multiples of this.
    std::int64_t fec_up_interval_ms = 200;  ///< Minimum spacing of FEC increases.
    std::int64_t fec_down_hold_ms = 10000;  ///< Time since the last FEC increase before FEC may decrease.
    std::int64_t fec_down_interval_ms = 5000;  ///< Minimum spacing of FEC decreases.
    std::int64_t fec_report_interval_ms = 100;  ///< How long the client batches FEC status reports (moonlight-common-c flushes them with its 100 ms periodic ping).
    std::int64_t fec_release_clean_ms = 3000;  ///< Least clean time after a loss episode before FEC steps down (2x the mean loss-burst gap of the P2/P3 Wi-Fi profiles).
    double fec_release_gap_factor = 2.0;  ///< The clean time must also exceed this multiple of the longest clean gap seen in the episode.
  };

  /**
   * @brief Session limits and feature switches for the controller.
   */
  struct params_t {
    int max_bitrate_kbps = 0;  ///< Encoder bitrate ceiling: the bitrate upstream Sunshine would use for this session.
    int min_bitrate_kbps = 0;  ///< Encoder bitrate floor (`abr_min_kbps`), clamped to the ceiling.
    int fec_configured = 20;  ///< Configured `fec_percentage`; with the ceiling it defines the wire budget ceiling.
    int fec_min = 20;  ///< Lowest FEC percentage the controller may choose.
    int fec_max = 20;  ///< Highest FEC percentage the controller may choose.
    bool adapt_bitrate = true;  ///< Whether the encoder bitrate may change (false when live reconfiguration is unsupported).
    tuning_t tuning;  ///< Tunable constants.
  };

  /**
   * @brief Feedback and counters gathered since the previous tick.
   */
  struct tick_input_t {
    std::int64_t now_ms = 0;  ///< Monotonic time of this tick in milliseconds.
    std::uint32_t packets_sent = 0;  ///< Video data and parity packets sent since the last tick.
    std::uint64_t bytes_sent = 0;  ///< Video bytes sent since the last tick.
    std::uint32_t packets_lost = 0;  ///< Video packets the client reported lost since the last tick.
    std::uint32_t blocks_reported = 0;  ///< FEC blocks the client reported on since the last tick.
    std::uint32_t blocks_unrecoverable = 0;  ///< Reported FEC blocks that could not be recovered.
    std::uint32_t rfi_requests = 0;  ///< Reference frame invalidation requests since the last tick.
    std::uint32_t idr_requests = 0;  ///< IDR frame requests since the last tick.
    bool rtt_valid = false;  ///< Whether the RTT fields hold a measurement.
    std::uint32_t rtt_sample_ms = 0;  ///< Latest RTT sample (unsmoothed estimate); drives the delay signal.
    std::uint32_t srtt_ms = 0;  ///< Smoothed control-stream round-trip time (ENet).
    std::uint32_t rttvar_ms = 0;  ///< Control-stream round-trip time variance (ENet).
  };

  /**
   * @brief Action the controller took on a tick.
   */
  enum class action_e : int {
    warmup,  ///< Still in the warm-up period; no rate decisions.
    hold,  ///< No change to the wire budget.
    decrease,  ///< Multiplicative decrease of the wire budget.
    increase,  ///< Fast additive increase of the wire budget.
    probe,  ///< Slow probe step near the last congestion rate.
  };

  /**
   * @brief Bit flags explaining why the controller saw congestion.
   */
  enum reason_e : unsigned {
    reason_none = 0,  ///< No congestion signal.
    reason_delay = 1u << 0,  ///< Queueing delay above the threshold.
    reason_delay_heavy = 1u << 1,  ///< Queueing delay above the heavy threshold.
    reason_loss_heavy = 1u << 2,  ///< Sustained heavy loss (with or without queueing delay).
    reason_loss_with_delay = 1u << 3,  ///< Sustained loss together with queueing delay.
    reason_loss_severe = 1u << 4,  ///< Severe loss.
    reason_loss_only = 1u << 5,  ///< Sustained heavy loss without queueing delay while FEC is already at its cap.
  };

  /**
   * @brief Derived signals for one tick, exported for metrics.
   */
  struct signals_t {
    double loss_ratio = 0.0;  ///< Packet-loss ratio over the loss window.
    double loss_envelope = 0.0;  ///< Decaying peak of the loss ratio, used for FEC sizing.
    int lossy_ticks = 0;  ///< Lossy ticks inside the loss window.
    std::uint32_t events = 0;  ///< Unrecoverable blocks plus RFI and IDR requests inside the loss window.
    double base_rtt_ms = 0.0;  ///< Base RTT (minimum over the base window).
    double short_rtt_ms = 0.0;  ///< Short-term RTT minimum.
    double queue_delay_ms = 0.0;  ///< Estimated queueing delay: short-term minimum minus base.
    double delay_gradient = 0.0;  ///< Growth of the queueing delay, in ms per ms, over the gradient window.
    double sustained_queue_ms = 0.0;  ///< Queueing delay of the RTT minimum over the sustained window.
    double bottleneck_queue_ms = 0.0;  ///< Queueing delay of the RTT minimum over the bottleneck window.
    double capacity_kbps = 0.0;  ///< Capacity estimated from the delay gradient when the queue grows, or 0.
    double sent_kbps = 0.0;  ///< Video send rate over the loss window.
    unsigned reasons = reason_none;  ///< Congestion reasons seen this tick (`reason_e` flags).
    bool congested = false;  ///< Whether a congestion condition was present this tick.
    bool clean = false;  ///< Whether this tick counted as clean.
  };

  /**
   * @brief Controller output for one tick.
   */
  struct decision_t {
    int bitrate_kbps = 0;  ///< Encoder bitrate target.
    int fec_percentage = 0;  ///< FEC percentage for the next frames.
    int wire_budget_kbps = 0;  ///< Wire budget (video plus FEC) chosen by AIMD.
    bool bitrate_changed = false;  ///< Whether `bitrate_kbps` changed on this tick.
    bool fec_changed = false;  ///< Whether `fec_percentage` changed on this tick.
    action_e action = action_e::hold;  ///< AIMD action taken on this tick.
    signals_t signals;  ///< Derived signals for metrics.
  };

  /**
   * @brief Name of an action for logs and metrics.
   *
   * @param action Action to name.
   * @return Lowercase action name.
   */
  const char *action_name(action_e action);

  /**
   * @brief Format congestion reason flags for logs and metrics.
   *
   * @param reasons `reason_e` flags.
   * @return Reason names joined by `+`, or `none`.
   */
  std::string reasons_string(unsigned reasons);

  /**
   * @brief Loss-and-delay AIMD bitrate controller with adaptive FEC.
   */
  class controller_t {
  public:
    /**
     * @brief Create a controller that starts at the bitrate ceiling.
     *
     * @param params Session limits and tuning.
     * @param start_ms Monotonic time at which the session starts.
     */
    controller_t(const params_t &params, std::int64_t start_ms);

    /**
     * @brief Advance the controller by one tick.
     *
     * @param input Feedback gathered since the previous tick.
     * @return Decision for this tick.
     */
    decision_t update(const tick_input_t &input);

    /**
     * @brief Enable or disable encoder bitrate adaptation.
     *
     * Called when the encoder's bitrate becomes fixed: it never supported live
     * reconfiguration, or a change kept failing. The controller then reports the bitrate
     * the encoder really runs at, and limits FEC so that video plus FEC stays within the
     * wire ceiling at that bitrate.
     *
     * @param enabled Whether the encoder bitrate may change.
     * @param fixed_kbps Bitrate the encoder is fixed at, or 0 for the ceiling (the initial bitrate).
     */
    void set_adapt_bitrate(bool enabled, int fixed_kbps = 0);

    /**
     * @brief Current encoder bitrate target.
     *
     * @return Bitrate in kbps.
     */
    int bitrate_kbps() const {
      return bitrate_kbps_;
    }

    /**
     * @brief Current FEC percentage.
     *
     * @return FEC percentage.
     */
    int fec_percentage() const {
      return fec_;
    }

    /**
     * @brief Current wire budget.
     *
     * @return Wire budget in kbps.
     */
    double wire_budget_kbps() const {
      return wire_;
    }

    /**
     * @brief Wire budget ceiling: the encoder ceiling plus the configured FEC overhead.
     *
     * @return Wire ceiling in kbps.
     */
    double wire_max_kbps() const {
      return wire_max_;
    }

    /**
     * @brief Effective parameters after clamping.
     *
     * @return Parameters in use.
     */
    const params_t &params() const {
      return params_;
    }

  private:
    /**
     * @brief Per-tick sample kept for the loss window.
     */
    struct sample_t {
      std::int64_t t;  ///< Tick time.
      std::uint32_t sent;  ///< Packets sent.
      std::uint32_t lost;  ///< Packets lost.
      std::uint32_t events;  ///< Loss events.
      std::uint64_t bytes;  ///< Bytes sent.
      bool lossy;  ///< Whether the tick was lossy.
      bool congestion = false;  ///< Whether the tick's loss is attributed to congestion (excluded from FEC sizing).
      double budget = 0.0;  ///< Wire budget the tick's packets were sent under.
    };

    /**
     * @brief Timestamped RTT value.
     */
    struct rtt_point_t {
      std::int64_t t;  ///< Time of the sample or bucket start.
      std::uint32_t rtt;  ///< RTT in milliseconds.
    };

    /**
     * @brief Update RTT windows and compute RTT signals.
     *
     * A sample below half of the current base RTT is implausible and is replaced by the
     * smoothed RTT before it enters either window.
     *
     * @param input Tick input.
     * @param signals Signals to fill.
     */
    void update_rtt(const tick_input_t &input, signals_t &signals);

    /**
     * @brief Update loss windows and compute loss signals.
     *
     * @param input Tick input.
     * @param signals Signals to fill.
     */
    void update_loss(const tick_input_t &input, signals_t &signals);

    /**
     * @brief Run the AIMD step on the wire budget.
     *
     * @param input Tick input.
     * @param signals Signals for this tick.
     * @return Action taken.
     */
    action_e update_wire(const tick_input_t &input, signals_t &signals);

    /**
     * @brief Attribute this tick's reported loss to congestion or to random loss.
     *
     * Loss is congestion loss while the filtered or the raw queueing delay is at the queueing
     * level, and for a hangover of `srtt + fec_report_interval_ms + tick` after the filtered
     * queue falls, because loss reports lag the queue signal by up to that much. Fills in the
     * random loss ratio and lossy ticks of the loss window, which FEC sizing uses always and
     * the bitrate controller uses while no queue is visible.
     *
     * @param input Tick input.
     * @param signals Signals for this tick (queueing delay already computed).
     */
    void attribute_loss(const tick_input_t &input, const signals_t &signals);

    /**
     * @brief Largest FEC percentage at which the wire budget still covers the bitrate floor.
     *
     * @return FEC cap, at least `fec_min` (255 when the bitrate is fixed).
     */
    int floor_fec_cap() const;

    /**
     * @brief Run the adaptive FEC step.
     *
     * Only random loss (see `attribute_loss()`) feeds the loss envelope. FEC is capped at
     * `fec_cap()` and at `floor_fec_cap()`.
     *
     * Raises FEC to the envelope's target at once, and releases it in one of two ways:
     * - after a loss episode, once the random loss has needed no more than `fec_min` for
     *   `max(fec_release_clean_ms, fec_release_gap_factor * longest clean gap in the episode)`,
     *   one quantum per loss window plus hangover;
     * - otherwise as before, to the envelope's target after `fec_down_hold_ms`, at most every
     *   `fec_down_interval_ms`; during a loss episode never below what the peak random loss
     *   of the last `fec_down_hold_ms` needs, so FEC does not dip between the bursts of a
     *   sustained loss process.
     *
     * @param input Tick input.
     * @param signals Signals for this tick; the loss envelope is filled in.
     * @return Whether the FEC percentage changed.
     */
    bool update_fec(const tick_input_t &input, signals_t &signals);

    /**
     * @brief FEC percentage needed for a loss ratio.
     *
     * @param loss Loss ratio.
     * @return Target FEC percentage, clamped to [`fec_min`, `cap`].
     */
    int fec_target(double loss, int cap) const;

    /**
     * @brief Highest FEC percentage allowed in the current mode.
     *
     * @return FEC cap.
     */
    int fec_cap() const;

    /**
     * @brief Compute the encoder bitrate for the current wire budget and FEC.
     *
     * @return Encoder bitrate in kbps.
     */
    int compute_bitrate() const;

    params_t params_;  ///< Effective parameters.
    std::int64_t start_ms_;  ///< Session start.
    std::int64_t last_ms_;  ///< Time of the previous tick.
    double wire_max_;  ///< Wire ceiling.
    double wire_min_;  ///< Wire floor.
    double wire_;  ///< Current wire budget.
    int fec_;  ///< Current FEC percentage.
    int bitrate_kbps_;  ///< Current encoder bitrate.
    int fixed_bitrate_kbps_ = 0;  ///< Bitrate the encoder is fixed at while `adapt_bitrate` is off.

    std::deque<sample_t> samples_;  ///< Loss window samples.
    std::deque<rtt_point_t> rtt_short_;  ///< RTT samples in the short window.
    std::deque<rtt_point_t> rtt_buckets_;  ///< One-second RTT minimum buckets for the base window.
    std::deque<std::pair<std::int64_t, double>> queue_history_;  ///< Recent queueing-delay estimates for the gradient.
    double loss_envelope_ = 0.0;  ///< Decaying peak loss ratio.

    std::int64_t last_dirty_ = -1;  ///< Last tick that was not clean (or the last decrease).
    std::int64_t last_decrease_ = -1;  ///< Last decrease, or -1.
    std::int64_t last_increase_ = -1;  ///< Last increase or probe step, or -1.
    double queue_at_decrease_ = 0.0;  ///< Queueing delay at the last decrease.
    double loss_at_decrease_ = 0.0;  ///< Loss ratio at the last decrease.
    int increase_streak_ = 0;  ///< Consecutive fast increases since the last decrease.
    int loss_only_cuts_ = 0;  ///< Loss-only decreases in a row that did not reduce loss.
    bool probe_dirty_ = false;  ///< Whether a queue appeared since the last probe step.
    double congestion_rate_ = 0.0;  ///< Wire budget at the last congestion, or 0 if forgotten.
    std::int64_t congestion_time_ = -1;  ///< Time of the last congestion.
    double previous_congestion_rate_ = 0.0;  ///< Wire budget at the previous congestion (never forgotten).
    std::int64_t probe_interval_ = 0;  ///< Current probe spacing.

    std::int64_t last_fec_change_ = -1;  ///< Last FEC change, or -1.
    std::int64_t last_fec_up_ = -1;  ///< Last FEC increase, or -1.
    double raw_queue_ms_ = 0.0;  ///< Queueing delay in this tick's raw RTT sample (no short-window filter).
    double loss_only_restore_ = 0.0;  ///< Budget before the current run of loss-only cuts, or 0.
    double bottleneck_rate_ = 0.0;  ///< Rate of the last queue-driven congestion (not forgotten by probing), or 0.
    std::int64_t bottleneck_time_ = -1;  ///< Time of the last queue-driven congestion.
    double budget_per_sent_ = 1.0;  ///< Wire budget per measured send rate over the loss window, at most 1 (headers, encoder overshoot).
    bool queue_up_ = false;  ///< Whether this tick's filtered or raw queueing delay is at the queueing level.
    std::int64_t hangover_ms_ = 0;  ///< This tick's loss-report hangover.
    double random_loss_ = 0.0;  ///< Random (non-congestion) loss ratio over the loss window.
    int random_lossy_ticks_ = 0;  ///< Lossy ticks in the loss window whose loss is random.
    std::int64_t last_queueing_ = -1;  ///< Last tick whose filtered queueing delay reached the queueing level, or -1.
    bool fec_episode_ = false;  ///< Whether FEC is raised because of loss (not the session's starting FEC).
    std::int64_t last_fec_dirty_ = -1;  ///< Last tick whose random loss needed more than `fec_min`, or -1.
    std::int64_t fec_longest_gap_ = 0;  ///< Longest clean gap between dirty ticks in the current loss episode.
    std::deque<std::pair<std::int64_t, double>> random_loss_history_;  ///< Random loss ratio per tick over the last `fec_down_hold_ms`.
  };

  /**
   * @brief CSV header for the per-tick metrics file.
   *
   * @return Header line without a trailing newline.
   */
  std::string metrics_csv_header();

  /**
   * @brief Format one per-tick metrics CSV row.
   *
   * @param elapsed_ms Milliseconds since the session started.
   * @param input Tick input.
   * @param decision Decision for the tick.
   * @param adapt_bitrate Whether the encoder bitrate is adaptive.
   * @return CSV row without a trailing newline.
   */
  std::string metrics_csv_row(std::int64_t elapsed_ms, const tick_input_t &input, const decision_t &decision, bool adapt_bitrate);

}  // namespace abr
