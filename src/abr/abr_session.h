/**
 * @file src/abr/abr_session.h
 * @brief Declarations for the per-stream ABR runtime: feedback intake, ticking, metrics and logging.
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// local includes
#include "abr_controller.h"
#include "abr_feedback.h"
#include "abr_link.h"

namespace abr {

  /**
   * @brief Build controller parameters for a session.
   *
   * @param session_bitrate_kbps Encoder bitrate upstream Sunshine chose for the session.
   * @param min_kbps Configured `abr_min_kbps`.
   * @param fec_configured Configured `fec_percentage`.
   * @param fec_min Configured `abr_fec_min`, or a negative value to use `fec_configured`.
   * @param fec_max Configured `abr_fec_max`, or a negative value to use `fec_configured`.
   * @return Controller parameters.
   */
  params_t make_params(int session_bitrate_kbps, int min_kbps, int fec_configured, int fec_min, int fec_max);

  /**
   * @brief Resolve the per-session metrics CSV file.
   *
   * A path ending in `.csv` names the file itself (appended to). Any other path is a
   * directory that receives one `abr_<session>_<unix ms>.csv` file per session.
   *
   * @param metrics_path Configured `abr_metrics_path`.
   * @param session_id Launch session ID.
   * @param unix_ms Wall-clock time in milliseconds.
   * @return File path, or an empty string if metrics are disabled.
   */
  std::string metrics_file_path(const std::string &metrics_path, std::uint32_t session_id, std::int64_t unix_ms);

  /**
   * @brief ABR runtime state of one stream session.
   *
   * Threading: `on_*` feedback calls and `tick()` run on the control-stream thread.
   * `on_frame_sent()` and `fec_percentage()` run on the video send thread and use
   * atomics only. The encode thread talks to this object only through `link()`.
   */
  class stream_state_t {
  public:
    /**
     * @brief Create the ABR state for a session.
     *
     * @param params Controller parameters.
     * @param metrics_path Configured `abr_metrics_path` (may be empty).
     * @param session_id Launch session ID, used in logs and file names.
     */
    stream_state_t(const params_t &params, std::string metrics_path, std::uint32_t session_id);

    /**
     * @brief Log a session summary and close the metrics file.
     */
    ~stream_state_t();

    stream_state_t(const stream_state_t &) = delete;
    stream_state_t &operator=(const stream_state_t &) = delete;

    /**
     * @brief Shared encoder link for this session.
     *
     * @return Encoder link.
     */
    std::shared_ptr<encoder_link_t> link() const {
      return link_;
    }

    /**
     * @brief FEC percentage to use for the next frame.
     *
     * @return FEC percentage.
     */
    int fec_percentage() const {
      return fec_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Account a sent video frame (video send thread).
     *
     * @param packets Data and parity packets sent.
     * @param bytes Bytes sent.
     */
    void on_frame_sent(std::uint32_t packets, std::uint64_t bytes);

    /**
     * @brief Handle an `SS_FRAME_FEC_STATUS` payload (control thread).
     *
     * @param payload Message payload.
     * @return `true` if the payload was valid.
     */
    bool on_fec_status(std::string_view payload);

    /**
     * @brief Handle an RFI request (control thread).
     */
    void on_rfi_request();

    /**
     * @brief Handle an IDR request (control thread).
     */
    void on_idr_request();

    /**
     * @brief Whether a controller tick is due.
     *
     * @param now_ms Monotonic time in milliseconds.
     * @return `true` if `tick()` should be called.
     */
    bool tick_due(std::int64_t now_ms) const;

    /**
     * @brief Run one controller tick (control thread).
     *
     * @param now_ms Monotonic time in milliseconds.
     * @param rtt_valid Whether the RTT values are valid.
     * @param srtt_ms Smoothed RTT.
     * @param rttvar_ms RTT variance.
     * @return Decision of the tick.
     */
    decision_t tick(std::int64_t now_ms, bool rtt_valid, std::uint32_t srtt_ms, std::uint32_t rttvar_ms);

    /**
     * @brief Controller tick interval.
     */
    static constexpr std::int64_t tick_interval_ms = 100;

  private:
    /**
     * @brief Open the metrics file on first use.
     */
    void open_metrics();

    /**
     * @brief Log bitrate and FEC changes at info level, at most once per second.
     *
     * @param now_ms Monotonic time.
     * @param decision Decision of the tick.
     */
    void log_change(std::int64_t now_ms, const decision_t &decision);

    params_t params_;  ///< Controller parameters.
    std::string metrics_path_;  ///< Configured metrics path.
    std::uint32_t session_id_;  ///< Launch session ID.
    std::shared_ptr<encoder_link_t> link_;  ///< Encoder link.
    std::atomic<int> fec_;  ///< FEC percentage published to the video thread.
    std::atomic<std::uint32_t> packets_sent_ {0};  ///< Packets sent since the last tick.
    std::atomic<std::uint64_t> bytes_sent_ {0};  ///< Bytes sent since the last tick.

    std::optional<controller_t> controller_;  ///< Controller, created on the first tick.
    feedback_accumulator_t feedback_;  ///< Feedback since the last tick.
    rtt_sample_estimator_t rtt_estimator_;  ///< Raw RTT sample recovery.
    std::int64_t start_ms_ = 0;  ///< Time of the first tick.
    std::int64_t next_tick_ms_ = 0;  ///< Time of the next tick.

    std::ofstream metrics_;  ///< Metrics file.
    bool metrics_opened_ = false;  ///< Whether opening the metrics file was attempted.
    std::int64_t last_flush_ms_ = 0;  ///< Last metrics flush.

    std::int64_t last_log_ms_ = -1;  ///< Last change log.
    int logged_bitrate_ = 0;  ///< Bitrate in the last change log.
    int logged_fec_ = 0;  ///< FEC in the last change log.
    int unlogged_changes_ = 0;  ///< Changes not yet logged.
    bool unsupported_logged_ = false;  ///< Whether the fixed-bitrate fallback was logged.

    int bitrate_changes_ = 0;  ///< Bitrate changes in the session.
    int fec_changes_ = 0;  ///< FEC changes in the session.
    int min_bitrate_seen_ = 0;  ///< Lowest bitrate in the session.
    int max_fec_seen_ = 0;  ///< Highest FEC in the session.
  };

}  // namespace abr
