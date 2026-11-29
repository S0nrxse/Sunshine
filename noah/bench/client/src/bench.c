/**
 * @file bench.c
 * @brief Sunshine-NOAH headless bench client.
 *
 * A Moonlight-protocol client for benchmarking Sunshine. It uses moonlight-common-c at the
 * commit moonlight-qt v6.2.0 pins and mirrors that client's decoder behavior:
 * - decoder capabilities of the macOS Metal renderer: RFI for HEVC and AV1, no slices,
 *   plus CAPABILITY_PULL_RENDERER (moonlight-qt always uses its own decoder thread);
 * - libavcodec software HEVC with AV_CODEC_FLAG_LOW_DELAY, OUTPUT_CORRUPT, SHOW_ALL,
 *   AV_EF_EXPLODE and slice threading, as moonlight-qt's FFmpegVideoDecoder does;
 * - DR_NEED_IDR when avcodec_send_packet() fails, LiRequestIdrFrame() when
 *   avcodec_receive_frame() fails, and DR_NEED_IDR for a first frame that is not an IDR;
 * - 1392-byte requested packets with STREAM_CFG_LOCAL, ENCFLG_ALL, stereo audio
 *   (audio is received but not decoded).
 *
 * Output (in --out): frames.csv (one row per frame number, including frames lost by the
 * network), seconds.csv (one row per second), client.json (configuration and counters),
 * client.log (moonlight-common-c log) and stream_start (epoch microseconds of stream start,
 * which the impairment scheduler uses as t=0).
 *
 * Diagnostics (decode-failure investigation): --packet-size, --codec h264 and --no-rfi change
 * what the client negotiates. When moonlight-common-c is built with FEC_VERBOSE (CMakeLists.txt
 * does), frames.csv records how many data shards FEC recovered for each frame (fec_shards), and
 * how many error messages libavcodec logged while decoding it (dec_errs), and the longest run of
 * zero bytes inside it (zero_run; see interior_zero_run()).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/log.h>

#include <Limelight.h>
#include <client.h>
#include <errors.h>

/** Maximum slice threads, as moonlight-qt's MAX_SLICES. */
#define MAX_SLICES 4

/** Per-frame outcome codes written to frames.csv. */
enum frame_result {
  FR_OK = 0,        ///< Decoded and produced a picture.
  FR_LOST,          ///< Never delivered by moonlight-common-c (network loss or post-loss drop).
  FR_SEND_FAIL,     ///< avcodec_send_packet() failed; returned DR_NEED_IDR.
  FR_RECV_FAIL,     ///< avcodec_receive_frame() failed; requested an IDR frame.
  FR_NO_OUTPUT,     ///< Decoder accepted the packet but produced no picture.
  FR_REJECT_NON_IDR ///< First frame was not an IDR; returned DR_NEED_IDR.
};
static const char *RESULT_NAMES[] = {"ok", "lost", "send_fail", "recv_fail", "no_output", "reject_non_idr"};

/** One frames.csv row. */
typedef struct {
  int frame;
  int type;  ///< FRAME_TYPE_IDR, FRAME_TYPE_PFRAME, or -1 when lost.
  int64_t rx_first_us, rx_done_us, decoded_us;  ///< Relative to stream start; -1 if unknown.
  int bytes;
  int result;
  int host_latency_x10;  ///< 1/10 ms; 0 when the host did not report it.
  uint32_t rtp_ts;
  int fec_shards;  ///< Video data shards FEC recovered in this frame (needs FEC_VERBOSE).
  int dec_errs;    ///< libavcodec messages at AV_LOG_ERROR or worse while decoding this frame.
  int zero_run;    ///< Longest run of zero bytes followed by more data (not trailing padding).
} frame_row;

/** Counters shared between the decoder thread, log callback and sampler. */
typedef struct {
  long frames_rx, frames_ok, frames_lost, decode_errors;
  long long video_bytes, goodput_bytes;
  long idr_requests, rfi_requests, dr_idr_requests, unrecoverable, fec_recovered, poor_status_events;
  long fec_frames, dec_err_frames;  ///< Frames with FEC-recovered shards; frames libavcodec logged errors for.
} counters;

static struct {
  const char *host, *keydir, *app, *out, *iface, *codec;
  int seconds, bitrate, width, height, fps, packet_size;
  bool pair, list, quit_only, quit_at_end, no_rfi;
} opt = {"10.99.0.1", NULL, NULL, NULL, "bc0", "hevc", 90, 20000, 1920, 1080, 60, 1392, false, false, false, true, false};

/** Recovered-shard counts by frame number (mod size), filled from the FEC_VERBOSE log line. */
#define FEC_SLOTS 4096
static struct {
  int frame, shards;
} fec_slot[FEC_SLOTS];

/** libavcodec errors logged during the current submit(); only the decoder thread decodes. */
static atomic_int cur_dec_errs;
static atomic_int cur_dec_frame;
static int cur_zero_run;  ///< interior_zero_run() of the frame in submit(); decoder thread only.

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static counters cnt;
static frame_row *rows;
static size_t nrows, cap_rows;
static int last_frame;  ///< Last frame number delivered by moonlight-common-c (0 = none).
static atomic_int running = 1;
static atomic_int conn_status = CONN_STATUS_OKAY;
static atomic_int terminated_code = INT_MIN;
static int64_t t0_us;  ///< LiGetMicroseconds() at stream start.
static FILE *logfp;
static AVCodecContext *dec;
static AVPacket *pkt;
static AVFrame *pic;
static uint8_t *dbuf;
static size_t dbuf_cap;
static long frames_in;

static int64_t epoch_us(void) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t) ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int64_t rel_us(uint64_t mono_us) {
  return mono_us ? (int64_t) mono_us - t0_us : -1;
}

static void on_signal(int sig) {
  (void) sig;
  running = 0;
}

/** moonlight-common-c log callback: write to client.log and count protocol events. */
static void cl_log(const char *fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  pthread_mutex_lock(&lock);
  if (strstr(msg, "IDR frame request sent")) cnt.idr_requests++;
  else if (strstr(msg, "Invalidate reference frame request sent")) cnt.rfi_requests++;
  else if (strstr(msg, "Requesting IDR frame on behalf of DR")) cnt.dr_idr_requests++;
  else if (strncmp(msg, "Unrecoverable frame", 19) == 0) cnt.unrecoverable++;
  else if (strncmp(msg, "Recovered ", 10) == 0) {
    int n, f;
    if (sscanf(msg, "Recovered %d video data shards from frame %d", &n, &f) == 2) {
      cnt.fec_recovered += n;
      cnt.fec_frames++;
      fec_slot[(unsigned) f % FEC_SLOTS].frame = f;
      fec_slot[(unsigned) f % FEC_SLOTS].shards = n;
      pthread_mutex_unlock(&lock);
      return;  // one per recovered frame: counted per frame in frames.csv, not logged
    }
  }
  if (logfp) {
    fprintf(logfp, "%.6f %s", t0_us ? (LiGetMicroseconds() - t0_us) / 1e6 : 0.0, msg);
    size_t n = strlen(msg);
    if (!n || msg[n - 1] != '\n') fputc('\n', logfp);
  }
  pthread_mutex_unlock(&lock);
}

static void cl_status(int status) {
  conn_status = status;
  if (status == CONN_STATUS_POOR) {
    pthread_mutex_lock(&lock);
    cnt.poor_status_events++;
    pthread_mutex_unlock(&lock);
  }
}

static void cl_terminated(int code) {
  terminated_code = code;
  running = 0;
}

/** libavcodec log callback: count errors against the frame being decoded, log the first few. */
static void av_cb(void *avcl, int level, const char *fmt, va_list vl) {
  if (level > AV_LOG_ERROR) return;
  int n = atomic_fetch_add(&cur_dec_errs, 1);
  if (n < 3) {
    char msg[512];
    vsnprintf(msg, sizeof(msg), fmt, vl);
    cl_log("bench: libavcodec (frame %d): %s", atomic_load(&cur_dec_frame), msg);
  }
}

static frame_row *new_row(void) {
  if (nrows == cap_rows) {
    cap_rows = cap_rows ? cap_rows * 2 : 16384;
    rows = realloc(rows, cap_rows * sizeof(*rows));
    if (!rows) abort();
  }
  return &rows[nrows++];
}

static int dr_setup(int fmt, int w, int h, int rate, void *ctx, int flags) {
  bool h264 = !strcmp(opt.codec, "h264");
  const AVCodec *codec = avcodec_find_decoder_by_name(h264 ? "h264" : "hevc");
  if (!(fmt & (h264 ? VIDEO_FORMAT_MASK_H264 : VIDEO_FORMAT_MASK_H265)) || !codec) {
    cl_log("bench: unsupported video format 0x%x\n", fmt);
    return -1;
  }
  dec = avcodec_alloc_context3(codec);
  dec->flags |= AV_CODEC_FLAG_LOW_DELAY | AV_CODEC_FLAG_OUTPUT_CORRUPT;
  dec->flags2 |= AV_CODEC_FLAG2_SHOW_ALL;
  dec->err_recognition = AV_EF_EXPLODE;
  dec->thread_type = FF_THREAD_SLICE;
  long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
  dec->thread_count = ncpu < MAX_SLICES ? (int) ncpu : MAX_SLICES;
  dec->width = w;
  dec->height = h;
  if (avcodec_open2(dec, codec, NULL) < 0) return -1;
  pkt = av_packet_alloc();
  pic = av_frame_alloc();
  cl_log("bench: decoder %s (software), %d slice threads, %dx%d@%d, video format 0x%x\n", codec->name,
         dec->thread_count, w, h, rate, fmt);
  return 0;
}

static void dr_cleanup(void) {
  avcodec_free_context(&dec);
  av_packet_free(&pkt);
  av_frame_free(&pic);
}

/**
 * Longest run of zero bytes that is followed by a nonzero byte. Trailing zero padding (FEC shard
 * padding) is not counted. An H.264/HEVC Annex B stream has at most 3 zeros in a row (a 4-byte
 * start code), plus whatever padding the host puts between parameter sets in an IDR frame, so a
 * long run inside a P frame means bytes were inserted into the bitstream.
 */
static int interior_zero_run(const uint8_t *b, size_t n) {
  int best = 0, run = 0;
  for (size_t i = 0; i < n; i++) {
    if (b[i] == 0) {
      run++;
    } else {
      if (run > best) best = run;
      run = 0;
    }
  }
  return best;
}

/** Decode one frame; mirrors moonlight-qt FFmpegVideoDecoder::submitDecodeUnit(). */
static int submit(PDECODE_UNIT du) {
  int status = DR_OK, result;
  atomic_store(&cur_dec_errs, 0);
  atomic_store(&cur_dec_frame, du->frameNumber);
  cur_zero_run = 0;
  if (frames_in == 0 && du->frameType != FRAME_TYPE_IDR) {
    result = FR_REJECT_NON_IDR;
    status = DR_NEED_IDR;
  } else {
    if ((size_t) du->fullLength + AV_INPUT_BUFFER_PADDING_SIZE > dbuf_cap) {
      dbuf_cap = du->fullLength + AV_INPUT_BUFFER_PADDING_SIZE + 65536;
      dbuf = realloc(dbuf, dbuf_cap);
    }
    size_t off = 0;
    for (PLENTRY e = du->bufferList; e; e = e->next) {
      memcpy(dbuf + off, e->data, e->length);
      off += e->length;
    }
    memset(dbuf + off, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    cur_zero_run = interior_zero_run(dbuf, off);
    pkt->data = dbuf;
    pkt->size = (int) off;
    pkt->flags = du->frameType == FRAME_TYPE_IDR ? AV_PKT_FLAG_KEY : 0;
    int err = avcodec_send_packet(dec, pkt);
    if (err < 0) {
      char e[128];
      av_strerror(err, e, sizeof(e));
      cl_log("bench: avcodec_send_packet() failed: %s (frame %d)\n", e, du->frameNumber);
      result = FR_SEND_FAIL;
      status = DR_NEED_IDR;
    } else {
      frames_in++;
      result = FR_NO_OUTPUT;
      for (;;) {
        err = avcodec_receive_frame(dec, pic);
        if (err == 0) {
          result = FR_OK;
          av_frame_unref(pic);
          continue;
        }
        if (err != AVERROR(EAGAIN) && err != AVERROR_EOF) {
          char e[128];
          av_strerror(err, e, sizeof(e));
          cl_log("bench: avcodec_receive_frame() failed: %s (frame %d)\n", e, du->frameNumber);
          result = FR_RECV_FAIL;
          LiRequestIdrFrame();
        }
        break;
      }
    }
  }
  int64_t done = rel_us(LiGetMicroseconds());
  pthread_mutex_lock(&lock);
  if (last_frame && du->frameNumber > last_frame + 1) {
    for (int f = last_frame + 1; f < du->frameNumber; f++) {
      frame_row *r = new_row();
      *r = (frame_row) {f, -1, -1, -1, -1, 0, FR_LOST, 0, 0, 0, 0, 0};
    }
    cnt.frames_lost += du->frameNumber - last_frame - 1;
  }
  if (du->frameNumber > last_frame) last_frame = du->frameNumber;
  frame_row *r = new_row();
  int fec = fec_slot[(unsigned) du->frameNumber % FEC_SLOTS].frame == du->frameNumber ?
              fec_slot[(unsigned) du->frameNumber % FEC_SLOTS].shards :
              0;
  int errs = atomic_load(&cur_dec_errs);
  *r = (frame_row) {du->frameNumber, du->frameType, rel_us(du->receiveTimeUs), rel_us(du->enqueueTimeUs), done,
                    du->fullLength, result, du->frameHostProcessingLatency, du->rtpTimestamp, fec, errs,
                    cur_zero_run};
  if (errs) cnt.dec_err_frames++;
  cnt.frames_rx++;
  cnt.video_bytes += du->fullLength;
  if (result == FR_OK) {
    cnt.frames_ok++;
    cnt.goodput_bytes += du->fullLength;
  } else if (result != FR_NO_OUTPUT) {
    cnt.decode_errors++;
  }
  pthread_mutex_unlock(&lock);
  return status;
}

/** Pull-model decoder thread, like moonlight-qt's. */
static void *decoder_thread(void *arg) {
  VIDEO_FRAME_HANDLE h;
  PDECODE_UNIT du;
  while (LiWaitForNextVideoFrame(&h, &du)) LiCompleteVideoFrame(h, submit(du));
  return NULL;
}

static pthread_t dthread;
static bool dthread_started;
static void dr_start(void) {
  dthread_started = pthread_create(&dthread, NULL, decoder_thread, NULL) == 0;
}
static void dr_stop(void) {
  LiWakeWaitForVideoFrame();
  if (dthread_started) pthread_join(dthread, NULL);
  dthread_started = false;
}

/** Worst oversleep (us) of the watchdog in the current second; a starved WSL VM shows here. */
static atomic_llong stall_max_us;

/** Sleeps 5 ms in a loop and records how late it wakes up. */
static void *watchdog_thread(void *arg) {
  (void) arg;
  while (running) {
    struct timespec a, b, d = {0, 5000000};
    clock_gettime(CLOCK_MONOTONIC, &a);
    nanosleep(&d, NULL);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long long late = (b.tv_sec - a.tv_sec) * 1000000LL + (b.tv_nsec - a.tv_nsec) / 1000 - 5000;
    long long cur = atomic_load(&stall_max_us);
    while (late > cur && !atomic_compare_exchange_weak(&stall_max_us, &cur, late)) {}
  }
  return NULL;
}

static long long read_stat(const char *name) {
  char path[256];
  snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s", opt.iface, name);
  FILE *f = fopen(path, "r");
  long long v = -1;
  if (f) {
    if (fscanf(f, "%lld", &v) != 1) v = -1;
    fclose(f);
  }
  return v;
}

static void usage(void) {
  fprintf(stderr,
          "usage: noah-bench-client --keydir DIR [--host ADDR] (--pair | --list | --quit |\n"
          "         --app NAME --out DIR [--seconds 90] [--bitrate 20000] [--width 1920]\n"
          "         [--height 1080] [--fps 60] [--iface bc0] [--no-quit] [--packet-size 1392]\n"
          "         [--codec hevc|h264] [--no-rfi])\n");
  exit(2);
}

static void parse(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
#define ARG() (i + 1 < argc ? argv[++i] : (usage(), ""))
    if (!strcmp(a, "--host")) opt.host = ARG();
    else if (!strcmp(a, "--keydir")) opt.keydir = ARG();
    else if (!strcmp(a, "--app")) opt.app = ARG();
    else if (!strcmp(a, "--out")) opt.out = ARG();
    else if (!strcmp(a, "--iface")) opt.iface = ARG();
    else if (!strcmp(a, "--seconds")) opt.seconds = atoi(ARG());
    else if (!strcmp(a, "--bitrate")) opt.bitrate = atoi(ARG());
    else if (!strcmp(a, "--width")) opt.width = atoi(ARG());
    else if (!strcmp(a, "--height")) opt.height = atoi(ARG());
    else if (!strcmp(a, "--fps")) opt.fps = atoi(ARG());
    else if (!strcmp(a, "--pair")) opt.pair = true;
    else if (!strcmp(a, "--list")) opt.list = true;
    else if (!strcmp(a, "--quit")) opt.quit_only = true;
    else if (!strcmp(a, "--no-quit")) opt.quit_at_end = false;
    else if (!strcmp(a, "--packet-size")) opt.packet_size = atoi(ARG());
    else if (!strcmp(a, "--codec")) opt.codec = ARG();
    else if (!strcmp(a, "--no-rfi")) opt.no_rfi = true;
    else usage();
  }
  if (!opt.keydir) usage();
  if (strcmp(opt.codec, "hevc") && strcmp(opt.codec, "h264")) usage();
  if (opt.packet_size <= 0) usage();
  if (!opt.pair && !opt.list && !opt.quit_only && (!opt.app || !opt.out)) usage();
}

static FILE *open_out(const char *name, const char *mode) {
  char path[PATH_MAX];
  snprintf(path, sizeof(path), "%s/%s", opt.out, name);
  FILE *f = fopen(path, mode);
  if (!f) {
    perror(path);
    exit(1);
  }
  return f;
}

int main(int argc, char **argv) {
  parse(argc, argv);
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGPIPE, SIG_IGN);
  av_log_set_level(AV_LOG_ERROR);
  av_log_set_callback(av_cb);

  SERVER_DATA server;
  memset(&server, 0, sizeof(server));
  int ret = gs_init(&server, (char *) opt.host, 47989, opt.keydir, 0, true);
  if (ret != GS_OK) {
    fprintf(stderr, "gs_init failed: %d (%s)\n", ret, gs_error ? gs_error : "");
    return 1;
  }
  fprintf(stderr, "host %s: Sunshine %s, paired=%d, currentGame=%d, codecs=0x%x\n", opt.host,
          server.serverInfo.serverInfoAppVersion, server.paired, server.currentGame,
          server.serverInfo.serverCodecModeSupport);

  if (opt.pair) {
    if (server.paired) {
      printf("ALREADY_PAIRED\n");
      return 0;
    }
    FILE *ur = fopen("/dev/urandom", "rb");
    unsigned v = 0;
    if (!ur || fread(&v, sizeof(v), 1, ur) != 1) return 1;
    fclose(ur);
    char pin[5];
    snprintf(pin, sizeof(pin), "%04u", v % 10000);
    printf("PIN %s\n", pin);
    fflush(stdout);
    ret = gs_pair(&server, pin);
    printf(ret == GS_OK ? "PAIRED\n" : "PAIR_FAILED %d\n", ret);
    return ret == GS_OK ? 0 : 1;
  }
  if (!server.paired) {
    fprintf(stderr, "not paired; run with --pair\n");
    return 1;
  }
  if (opt.quit_only) {
    ret = server.currentGame ? gs_quit_app(&server) : GS_OK;
    fprintf(stderr, "quit: %d\n", ret);
    return ret == GS_OK ? 0 : 1;
  }

  PAPP_LIST apps = NULL;
  if (gs_applist(&server, &apps) != GS_OK) {
    fprintf(stderr, "applist failed: %s\n", gs_error ? gs_error : "");
    return 1;
  }
  int app_id = -1;
  for (PAPP_LIST a = apps; a; a = a->next) {
    if (opt.list) printf("%d\t%s\n", a->id, a->name);
    if (opt.app && !strcmp(a->name, opt.app)) app_id = a->id;
  }
  if (opt.list) return 0;
  if (app_id < 0) {
    fprintf(stderr, "app not found: %s\n", opt.app);
    return 1;
  }
  // Each run starts the app fresh so the workload clip starts from its first frame.
  if (server.currentGame) {
    fprintf(stderr, "quitting running app %d first\n", server.currentGame);
    if (gs_quit_app(&server) != GS_OK) {
      fprintf(stderr, "quit failed: %s\n", gs_error ? gs_error : "");
      return 1;
    }
    sleep(2);
  }

  mkdir(opt.out, 0755);
  logfp = open_out("client.log", "w");
  setvbuf(logfp, NULL, _IOLBF, 0);

  STREAM_CONFIGURATION cfg;
  LiInitializeStreamConfiguration(&cfg);
  cfg.width = opt.width;
  cfg.height = opt.height;
  cfg.fps = opt.fps;
  cfg.bitrate = opt.bitrate;
  cfg.packetSize = opt.packet_size;
  cfg.streamingRemotely = STREAM_CFG_LOCAL;
  cfg.audioConfiguration = AUDIO_CONFIGURATION_STEREO;
  cfg.supportedVideoFormats = !strcmp(opt.codec, "h264") ? VIDEO_FORMAT_H264 : VIDEO_FORMAT_H265;
  cfg.encryptionFlags = ENCFLG_ALL;
  cfg.colorSpace = COLORSPACE_REC_709;
  cfg.colorRange = COLOR_RANGE_LIMITED;

  ret = gs_start_app(&server, &cfg, app_id, true, false, 0);
  if (ret != GS_OK) {
    fprintf(stderr, "launch failed: %d (%s)\n", ret, gs_error ? gs_error : "");
    return 1;
  }

  CONNECTION_LISTENER_CALLBACKS cl;
  LiInitializeConnectionCallbacks(&cl);
  cl.logMessage = cl_log;
  cl.connectionStatusUpdate = cl_status;
  cl.connectionTerminated = cl_terminated;
  DECODER_RENDERER_CALLBACKS dr;
  LiInitializeVideoCallbacks(&dr);
  dr.setup = dr_setup;
  dr.start = dr_start;
  dr.stop = dr_stop;
  dr.cleanup = dr_cleanup;
  // moonlight-qt's macOS renderer advertises RFI for HEVC and AV1 only, so H.264 runs without RFI.
  dr.capabilities = CAPABILITY_PULL_RENDERER;
  if (!opt.no_rfi) dr.capabilities |= CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC | CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;

  int64_t launch_epoch = epoch_us();
  ret = LiStartConnection(&server.serverInfo, &cfg, &cl, &dr, NULL, NULL, 0, NULL, 0);
  if (ret != 0) {
    fprintf(stderr, "LiStartConnection failed: %d\n", ret);
    gs_quit_app(&server);
    return 1;
  }
  // t=0: stream established.
  int64_t t0_epoch = epoch_us();
  pthread_mutex_lock(&lock);
  t0_us = (int64_t) LiGetMicroseconds();
  pthread_mutex_unlock(&lock);
  {
    char tmp[PATH_MAX], fin[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/stream_start.tmp", opt.out);
    snprintf(fin, sizeof(fin), "%s/stream_start", opt.out);
    struct timespec mono;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    FILE *f = fopen(tmp, "w");
    // "<epoch us> <CLOCK_MONOTONIC us>": WSL steps CLOCK_REALTIME by up to ~1 s every ~32 s,
    // so the impairment scheduler runs on CLOCK_MONOTONIC.
    fprintf(f, "%lld %lld\n", (long long) t0_epoch, (long long) mono.tv_sec * 1000000 + mono.tv_nsec / 1000);
    fclose(f);
    rename(tmp, fin);
  }
  fprintf(stderr, "streaming %d s from %s\n", opt.seconds, opt.host);

  pthread_t wd;
  pthread_create(&wd, NULL, watchdog_thread, NULL);
  FILE *sec = open_out("seconds.csv", "w");
  fprintf(sec, "t_s,epoch_ms,rtt_ms,rtt_var_ms,conn_status,frames_rx,frames_ok,frames_lost,decode_errors,"
               "video_bytes,goodput_bytes,idr_requests,rfi_requests,dr_idr_requests,unrecoverable,"
               "fec_recovered,net_rx_bytes,net_rx_packets,net_tx_bytes,pending_frames,sched_stall_max_ms\n");
  struct timespec next;
  clock_gettime(CLOCK_MONOTONIC, &next);
  counters prev = {0};
  long long rx0 = read_stat("rx_bytes"), rxp0 = read_stat("rx_packets"), tx0 = read_stat("tx_bytes");
  for (int t = 1; t <= opt.seconds && running; t++) {
    next.tv_sec += 1;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR && running) {}
    if (!running) break;
    double stall_ms = atomic_exchange(&stall_max_us, 0) / 1000.0;
    uint32_t rtt = 0, rttv = 0;
    bool have_rtt = LiGetEstimatedRttInfo(&rtt, &rttv);
    pthread_mutex_lock(&lock);
    counters c = cnt;
    pthread_mutex_unlock(&lock);
    long long rx = read_stat("rx_bytes"), rxp = read_stat("rx_packets"), tx = read_stat("tx_bytes");
    char rtt_s[16] = "", rttv_s[16] = "";
    if (have_rtt) {
      snprintf(rtt_s, sizeof(rtt_s), "%u", rtt);
      snprintf(rttv_s, sizeof(rttv_s), "%u", rttv);
    }
    fprintf(sec, "%d,%lld,%s,%s,%d,%ld,%ld,%ld,%ld,%lld,%lld,%ld,%ld,%ld,%ld,%ld,%lld,%lld,%lld,%d,%.2f\n", t,
            (long long) (epoch_us() / 1000), rtt_s, rttv_s, (int) conn_status, c.frames_rx - prev.frames_rx,
            c.frames_ok - prev.frames_ok, c.frames_lost - prev.frames_lost, c.decode_errors - prev.decode_errors,
            c.video_bytes - prev.video_bytes, c.goodput_bytes - prev.goodput_bytes, c.idr_requests - prev.idr_requests,
            c.rfi_requests - prev.rfi_requests, c.dr_idr_requests - prev.dr_idr_requests,
            c.unrecoverable - prev.unrecoverable, c.fec_recovered - prev.fec_recovered,
            rx >= 0 && rx0 >= 0 ? rx - rx0 : -1, rxp >= 0 && rxp0 >= 0 ? rxp - rxp0 : -1,
            tx >= 0 && tx0 >= 0 ? tx - tx0 : -1, LiGetPendingVideoFrames(), stall_ms);
    fflush(sec);
    prev = c;
    rx0 = rx;
    rxp0 = rxp;
    tx0 = tx;
  }
  fclose(sec);
  running = 0;
  pthread_join(wd, NULL);
  int64_t end_epoch = epoch_us();
  int term = terminated_code;
  LiStopConnection();
  int quit_ret = opt.quit_at_end ? gs_quit_app(&server) : GS_OK;

  FILE *fr = open_out("frames.csv", "w");
  fprintf(fr, "frame,type,rx_first_us,rx_done_us,decoded_us,bytes,result,host_latency_ms,rtp_ts,fec_shards,dec_errs,zero_run\n");
  for (size_t i = 0; i < nrows; i++) {
    frame_row *r = &rows[i];
    fprintf(fr, "%d,%s,%lld,%lld,%lld,%d,%s,%.1f,%u,%d,%d,%d\n", r->frame,
            r->type < 0 ? "" : (r->type == FRAME_TYPE_IDR ? "I" : "P"), (long long) r->rx_first_us,
            (long long) r->rx_done_us, (long long) r->decoded_us, r->bytes, RESULT_NAMES[r->result],
            r->host_latency_x10 / 10.0, r->rtp_ts, r->fec_shards, r->dec_errs, r->zero_run);
  }
  fclose(fr);

  char term_s[16] = "null";
  if (term != INT_MIN) snprintf(term_s, sizeof(term_s), "%d", term);
  FILE *js = open_out("client.json", "w");
  fprintf(js,
          "{\n  \"client\": \"noah-bench-client\",\n  \"moonlight_common_c\": \"f900dd4767759c7b9d0e93bcea666b55c69ea62f\",\n"
          "  \"libavcodec\": \"%s\",\n  \"host\": \"%s\",\n  \"server_version\": \"%s\",\n  \"app\": \"%s\",\n"
          "  \"width\": %d, \"height\": %d, \"fps\": %d, \"bitrate_kbps\": %d, \"packet_size\": %d,\n"
          "  \"codec\": \"%s\", \"rfi_advertised\": %s, \"mlc_variant\": \"%s\",\n"
          "  \"seconds_requested\": %d,\n  \"launch_epoch_us\": %lld,\n  \"t0_epoch_us\": %lld,\n  \"end_epoch_us\": %lld,\n"
          "  \"terminated_code\": %s,\n  \"quit_result\": %d,\n"
          "  \"frames_rx\": %ld, \"frames_ok\": %ld, \"frames_lost\": %ld, \"decode_errors\": %ld,\n"
          "  \"idr_requests\": %ld, \"rfi_requests\": %ld, \"dr_idr_requests\": %ld, \"unrecoverable_logs\": %ld,\n"
          "  \"fec_recovered_logs\": %ld, \"poor_status_events\": %ld,\n"
          "  \"fec_recovered_frames\": %ld, \"dec_err_frames\": %ld\n}\n",
          av_version_info(), opt.host, server.serverInfo.serverInfoAppVersion, opt.app, opt.width, opt.height,
          opt.fps, opt.bitrate, opt.packet_size, opt.codec, opt.no_rfi ? "false" : "true", NOAH_MLC_VARIANT,
          opt.seconds, (long long) launch_epoch, (long long) t0_epoch, (long long) end_epoch,
          term_s, quit_ret, cnt.frames_rx, cnt.frames_ok, cnt.frames_lost,
          cnt.decode_errors, cnt.idr_requests, cnt.rfi_requests, cnt.dr_idr_requests, cnt.unrecoverable,
          cnt.fec_recovered, cnt.poor_status_events, cnt.fec_frames, cnt.dec_err_frames);
  fclose(js);
  fprintf(stderr, "done: rx=%ld ok=%ld lost=%ld idr=%ld rfi=%ld term=%d quit=%d\n", cnt.frames_rx, cnt.frames_ok,
          cnt.frames_lost, cnt.idr_requests, cnt.rfi_requests, term == INT_MIN ? 0 : term, quit_ret);
  fclose(logfp);
  return 0;
}
