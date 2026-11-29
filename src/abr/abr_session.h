/**
 * @file src/abr/abr_session.h
 * @brief Declarations for the per-stream ABR runtime: feedback intake, ticking, metrics and logging.
 */
#pragma once

// standard includes
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

// local includes
#include "abr_controller.h"
#include "abr_feedback.h"
#include "abr_link.h"

namespace abr {

  /**
   * @brief Largest session bitrate the controller accepts, in kbps.
   *
   * The session bitrate comes from the client. 1 Gbps is above what any encoder Sunshine
   * drives accepts, and keeps every product the controller and the pacing compute
   * (bitrate x (100 + FEC), bitrate x 1000) far inside 32-bit range.
   */
  constexpr int max_session_bitrate_kbps = 1'000'000;

  /**
   * @brief Build controller parameters for a session.
   *
   * @param session_bitrate_kbps Encoder bitrate upstream Sunshine chose for the session, clamped
   *        to [1, `max_session_bitrate_kbps`].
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
   * Every session gets its own file. A path ending in `.csv` is a name pattern:
   * `dir/name.csv` becomes `dir/name_<session>_<unix ms>.csv`. Any other path is a directory
   * that receives `abr_<session>_<unix ms>.csv`.
   *
   * @param metrics_path Configured `abr_metrics_path`.
   * @param session_id Launch session ID.
   * @param unix_ms Wall-clock time in milliseconds.
   * @return File path, or an empty string if metrics are disabled.
   */
  std::string metrics_file_path(const std::string &metrics_path, std::uint32_t session_id, std::int64_t unix_ms);

  /**
   * @brief Writes metrics CSV rows on its own thread.
   *
   * `push()` never blocks on I/O: it appends to a bounded queue under a short lock and
   * drops the row (counting it) when the queue is full. The writer thread opens the file,
   * writes the header to an empty file, appends rows and flushes after each batch.
   *
   * The file is refused if the path exists and is not a regular file (a directory, device,
   * FIFO, or a link to one). Writing stops once the file reaches `max_bytes`; later rows are
   * counted as dropped.
   */
  class metrics_writer_t {
  public:
    static constexpr std::size_t default_queue_rows = 1024;  ///< About 100 s of ticks.
    static constexpr std::uint64_t default_max_bytes = 64ull << 20;  ///< About 12 h of ticks.

    /**
     * @brief Start the writer thread for a file.
     *
     * @param path File to write.
     * @param queue_rows Rows the queue holds before `push()` drops.
     * @param max_bytes Size cap of the file.
     */
    explicit metrics_writer_t(std::string path, std::size_t queue_rows = default_queue_rows, std::uint64_t max_bytes = default_max_bytes);

    /**
     * @brief Write the queued rows, stop the thread and log the dropped count.
     */
    ~metrics_writer_t();

    metrics_writer_t(const metrics_writer_t &) = delete;
    metrics_writer_t &operator=(const metrics_writer_t &) = delete;

    /**
     * @brief Queue one row (without a newline).
     *
     * @param row CSV row.
     * @return `false` if the row was dropped.
     */
    bool push(std::string row);

    /**
     * @brief Rows dropped so far (queue full, file at its cap, or the file could not be opened).
     *
     * @return Dropped rows.
     */
    std::uint64_t dropped() const {
      return dropped_.load(std::memory_order_relaxed);
    }

  private:
    /**
     * @brief Writer thread body.
     */
    void run();

    const std::string path_;  ///< File path.
    const std::size_t queue_rows_;  ///< Queue capacity.
    const std::uint64_t max_bytes_;  ///< File size cap.
    std::mutex mutex_;  ///< Guards `queue_` and `stop_`.
    std::condition_variable cv_;  ///< Wakes the writer.
    std::deque<std::string> queue_;  ///< Rows waiting to be written.
    bool stop_ = false;  ///< Set by the destructor.
    bool failed_ = false;  ///< Set by the writer when the file is unusable (rows are then dropped).
    std::atomic<std::uint64_t> dropped_ {0};  ///< Dropped rows.
    std::thread thread_;  ///< Writer thread.
  };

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

    std::unique_ptr<metrics_writer_t> metrics_;  ///< Metrics writer, or null when metrics are disabled.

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
