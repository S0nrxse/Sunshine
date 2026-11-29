/**
 * @file src/abr/abr_session.cpp
 * @brief Definitions for the per-stream ABR runtime.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <system_error>

// local includes
#include "abr_session.h"
#include "src/logging.h"

namespace abr {

  params_t make_params(int session_bitrate_kbps, int min_kbps, int fec_configured, int fec_min, int fec_max) {
    params_t params;
    params.max_bitrate_kbps = std::clamp(session_bitrate_kbps, 1, max_session_bitrate_kbps);
    params.min_bitrate_kbps = std::clamp(min_kbps, 1, params.max_bitrate_kbps);
    params.fec_configured = std::clamp(fec_configured, 0, 255);
    params.fec_min = fec_min < 0 ? params.fec_configured : std::clamp(fec_min, 0, 255);
    params.fec_max = fec_max < 0 ? params.fec_configured : std::clamp(fec_max, 0, 255);
    if (params.fec_max < params.fec_min) {
      params.fec_max = params.fec_min;
    }
    return params;
  }

  std::string metrics_file_path(const std::string &metrics_path, std::uint32_t session_id, std::int64_t unix_ms) {
    if (metrics_path.empty()) {
      return {};
    }

    const std::filesystem::path path {metrics_path};
    if (path.extension() == ".csv") {
      return (path.parent_path() / std::format("{}_{}_{}.csv", path.stem().string(), session_id, unix_ms)).string();
    }
    return (path / std::format("abr_{}_{}.csv", session_id, unix_ms)).string();
  }

  metrics_writer_t::metrics_writer_t(std::string path, std::size_t queue_rows, std::uint64_t max_bytes):
      path_ {std::move(path)},
      queue_rows_ {std::max<std::size_t>(queue_rows, 1)},
      max_bytes_ {max_bytes},
      thread_ {&metrics_writer_t::run, this} {
  }

  metrics_writer_t::~metrics_writer_t() {
    {
      std::lock_guard lock {mutex_};
      stop_ = true;
    }
    cv_.notify_one();
    thread_.join();
    if (const auto n = dropped(); n > 0) {
      BOOST_LOG(warning) << "ABR: dropped " << n << " metrics rows for " << path_;
    }
  }

  bool metrics_writer_t::push(std::string row) {
    {
      std::lock_guard lock {mutex_};
      if (failed_ || queue_.size() >= queue_rows_) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      queue_.push_back(std::move(row));
    }
    cv_.notify_one();
    return true;
  }

  void metrics_writer_t::run() {
    std::ofstream file;
    std::uint64_t size = 0;
    {
      std::error_code ec;
      const std::filesystem::path path {path_};
      if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
      }
      const auto status = std::filesystem::status(path, ec);
      if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status)) {
        BOOST_LOG(warning) << "ABR: metrics path " << path_ << " exists and is not a regular file; metrics disabled";
      } else {
        size = std::filesystem::exists(status) ? std::filesystem::file_size(path, ec) : 0;
        file.open(path, std::ios::out | std::ios::app | std::ios::binary);
        if (!file.is_open()) {
          BOOST_LOG(warning) << "ABR: could not open metrics file " << path_;
        } else {
          if (size == 0) {
            const auto header = metrics_csv_header() + '\n';
            file << header;
            size += header.size();
          }
          file.flush();
          BOOST_LOG(info) << "ABR: writing per-tick metrics to " << path_;
        }
      }
    }

    std::unique_lock lock {mutex_};
    if (!file.is_open()) {
      failed_ = true;
      dropped_.fetch_add(queue_.size(), std::memory_order_relaxed);
      queue_.clear();
      return;
    }

    bool capped = false;
    while (true) {
      cv_.wait(lock, [this] {
        return stop_ || !queue_.empty();
      });
      std::deque<std::string> batch;
      batch.swap(queue_);
      const bool stopping = stop_;
      lock.unlock();

      for (auto &row : batch) {
        if (capped || size + row.size() + 1 > max_bytes_) {
          if (!capped) {
            capped = true;
            BOOST_LOG(warning) << "ABR: metrics file " << path_ << " reached " << max_bytes_ << " bytes; further rows are dropped";
          }
          dropped_.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        row += '\n';
        file << row;
        size += row.size();
      }
      file.flush();

      lock.lock();
      if (stopping && queue_.empty()) {
        return;
      }
    }
  }

  stream_state_t::stream_state_t(const params_t &params, std::string metrics_path, std::uint32_t session_id):
      params_ {params},
      metrics_path_ {std::move(metrics_path)},
      session_id_ {session_id},
      link_ {std::make_shared<encoder_link_t>()},
      fec_ {0} {
    const controller_t probe {params_, 0};
    params_ = probe.params();
    fec_.store(probe.fec_percentage(), std::memory_order_relaxed);
    logged_bitrate_ = min_bitrate_seen_ = probe.bitrate_kbps();
    logged_fec_ = max_fec_seen_ = probe.fec_percentage();

    if (!metrics_path_.empty()) {
      const auto unix_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      metrics_ = std::make_unique<metrics_writer_t>(metrics_file_path(metrics_path_, session_id_, unix_ms));
    }

    BOOST_LOG(info) << "ABR: enabled for session " << session_id_ << ": bitrate " << probe.params().min_bitrate_kbps << '-'
                    << probe.params().max_bitrate_kbps << " kbps, FEC " << probe.params().fec_min << '-' << probe.params().fec_max
                    << "% (configured " << probe.params().fec_configured << "%)";
  }

  stream_state_t::~stream_state_t() {
    if (controller_) {
      BOOST_LOG(info) << "ABR: session " << session_id_ << " ended: " << bitrate_changes_ << " bitrate changes (lowest "
                      << min_bitrate_seen_ << " kbps), " << fec_changes_ << " FEC changes (highest " << max_fec_seen_ << "%)";
    }
  }

  void stream_state_t::on_frame_sent(std::uint32_t packets, std::uint64_t bytes) {
    packets_sent_.fetch_add(packets, std::memory_order_relaxed);
    bytes_sent_.fetch_add(bytes, std::memory_order_relaxed);
  }

  bool stream_state_t::on_fec_status(std::string_view payload) {
    const auto status = parse_frame_fec_status(payload);
    if (!status) {
      BOOST_LOG(debug) << "ABR: short SS_FRAME_FEC_STATUS payload (" << payload.size() << " bytes)";
      return false;
    }

    feedback_.add_fec_status(*status);
    return true;
  }

  void stream_state_t::on_rfi_request() {
    feedback_.add_rfi_request();
  }

  void stream_state_t::on_idr_request() {
    feedback_.add_idr_request();
  }

  bool stream_state_t::tick_due(std::int64_t now_ms) const {
    return !controller_ || now_ms >= next_tick_ms_;
  }

  void stream_state_t::log_change(std::int64_t now_ms, const decision_t &decision) {
    if (decision.bitrate_changed || decision.fec_changed) {
      ++unlogged_changes_;
    }
    if (unlogged_changes_ == 0 || (last_log_ms_ >= 0 && now_ms - last_log_ms_ < 1000)) {
      return;
    }

    const auto &s = decision.signals;
    BOOST_LOG(info) << "ABR: bitrate " << logged_bitrate_ << " -> " << decision.bitrate_kbps << " kbps, FEC " << logged_fec_ << "% -> "
                    << decision.fec_percentage << "% (" << action_name(decision.action) << ", " << reasons_string(s.reasons)
                    << "; loss " << std::format("{:.1f}", s.loss_ratio * 100.0) << "%, queue " << std::format("{:.0f}", s.queue_delay_ms)
                    << " ms, rtt " << std::format("{:.0f}", s.short_rtt_ms) << " ms"
                    << (unlogged_changes_ > 1 ? std::format("; {} changes since last log", unlogged_changes_) : std::string {}) << ')';

    last_log_ms_ = now_ms;
    logged_bitrate_ = decision.bitrate_kbps;
    logged_fec_ = decision.fec_percentage;
    unlogged_changes_ = 0;
  }

  decision_t stream_state_t::tick(std::int64_t now_ms, bool rtt_valid, std::uint32_t srtt_ms, std::uint32_t rttvar_ms) {
    if (!controller_) {
      controller_.emplace(params_, now_ms);
      start_ms_ = now_ms;
      next_tick_ms_ = now_ms;
    }
    next_tick_ms_ = std::max(next_tick_ms_ + tick_interval_ms, now_ms + tick_interval_ms / 2);

    if (link_->unsupported.load(std::memory_order_acquire) && controller_->params().adapt_bitrate) {
      // The encoder stays where it last applied a change (0: its initial bitrate, the ceiling)
      controller_->set_adapt_bitrate(false, link_->applied_kbps.load(std::memory_order_relaxed));
      if (!unsupported_logged_) {
        unsupported_logged_ = true;
        BOOST_LOG(info) << "ABR: encoder bitrate is fixed at " << controller_->bitrate_kbps()
                        << " kbps, adaptive FEC remains active (up to " << controller_->fec_percentage() << "% or the wire ceiling)";
      }
    }

    tick_input_t input;
    input.now_ms = now_ms;
    input.packets_sent = packets_sent_.exchange(0, std::memory_order_relaxed);
    input.bytes_sent = bytes_sent_.exchange(0, std::memory_order_relaxed);
    feedback_.drain_into(input);
    input.rtt_valid = rtt_valid;
    input.rtt_sample_ms = rtt_valid ? rtt_estimator_.update(srtt_ms, rttvar_ms) : 0;
    input.srtt_ms = srtt_ms;
    input.rttvar_ms = rttvar_ms;

    const auto decision = controller_->update(input);

    if (decision.bitrate_changed) {
      link_->target_kbps.store(decision.bitrate_kbps, std::memory_order_relaxed);
      ++bitrate_changes_;
      min_bitrate_seen_ = std::min(min_bitrate_seen_, decision.bitrate_kbps);
    }
    if (decision.fec_changed) {
      ++fec_changes_;
      max_fec_seen_ = std::max(max_fec_seen_, decision.fec_percentage);
    }
    fec_.store(decision.fec_percentage, std::memory_order_relaxed);

    log_change(now_ms, decision);

    // The writer thread does the file I/O; this only formats and queues the row
    if (metrics_) {
      metrics_->push(metrics_csv_row(now_ms - start_ms_, input, decision, controller_->params().adapt_bitrate));
    }

    return decision;
  }

}  // namespace abr
