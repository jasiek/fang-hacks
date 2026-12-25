/* What the web page shows about the camera: load, memory, streams and viewers. */
#include "conn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static struct {
  u32 frames, bytes; /* since the last measurement */
  int fps_x10, kbps;
} stream_stats[NUM_STREAMS];

static int cpu_percent = -1; /* whole camera, over the last 2 s; -1 until known */

void status_count_frame(const struct frame *f) {
  stream_stats[f->stream].frames++;
  stream_stats[f->stream].bytes += f->len;
}

static void measure_streams(u32 elapsed_ms) {
  for (int i = 0; i < NUM_STREAMS; i++) {
    stream_stats[i].fps_x10 = stream_stats[i].frames * 10000 / elapsed_ms;
    stream_stats[i].kbps = (u64)stream_stats[i].bytes * 8 / elapsed_ms;
    stream_stats[i].frames = stream_stats[i].bytes = 0;
  }
}

/* /proc/stat counts the ticks spent in each state since boot. Usage is the
   difference between two readings. */
static void measure_cpu(void) {
  static u32 last_total, last_idle;

  enum { USER, NICE, SYSTEM, IDLE, WAITING_FOR_CARD, IRQ, SOFTIRQ, STOLEN, NUM_STATES };

  u32 ticks[NUM_STATES] = { 0 };
  char text[256];
  if (read_file("/proc/stat", text, sizeof text) <= 0)
    return;
  int found =
      sscanf(text, "cpu %u %u %u %u %u %u %u %u", &ticks[USER], &ticks[NICE], &ticks[SYSTEM],
             &ticks[IDLE], &ticks[WAITING_FOR_CARD], &ticks[IRQ], &ticks[SOFTIRQ], &ticks[STOLEN]);
  if (found <= IDLE)
    return;
  u32 total = 0;
  for (int i = 0; i < NUM_STATES; i++)
    total += ticks[i];
  u32 idle = ticks[IDLE] + ticks[WAITING_FOR_CARD];

  u32 total_passed = total - last_total, idle_passed = idle - last_idle;
  if (last_total && total_passed)
    cpu_percent =
        idle_passed >= total_passed ? 0 : (int)((total_passed - idle_passed) * 100 / total_passed);
  last_total = total;
  last_idle = idle;
}

void status_every_second(u64 now) {
  static u64 last_measured;
  if (now - last_measured < 2000)
    return;
  measure_streams(now - last_measured);
  measure_cpu();
  last_measured = now;
}

/* ---- JSON ---- */

static long number_after(const char *text, const char *label) {
  const char *found = strstr(text, label);
  return found ? atol(found + strlen(label)) : 0;
}

static void add_memory(struct strbuf *b) { /* in kB */
  char text[2048];
  if (read_file("/proc/meminfo", text, sizeof text) <= 0)
    return;
  /* The kernel gives buffers and cache back when somebody needs them, so they count as free. */
  long free_kb = number_after(text, "MemFree:") + number_after(text, "Buffers:") +
                 number_after(text, "\nCached:");
  strbuf_printf(b, ",\"mem_total\":%ld,\"mem_free\":%ld", number_after(text, "MemTotal:"), free_kb);
}

static int wifi_quality(void) { /* -1 if unknown */
  char text[1024];
  int quality = -1;
  if (read_file("/proc/net/wireless", text, sizeof text) > 0) {
    const char *line = strstr(text, "wlan0:");
    if (line)
      sscanf(line, "wlan0: %*s %d", &quality);
  }
  return quality;
}

static void add_video_stream(struct strbuf *b, int stream) {
  int is_sub = stream == STREAM_SUB;
  int halvings = is_sub ? cfg.sub_size + 1 : cfg.main_size;
  strbuf_printf(b,
                "{\"codec\":\"%s\",\"width\":%d,\"height\":%d,\"fps\":%.1f,\"kbps\":%d,\"qp\":%d,"
                "\"viewers\":%d}",
                is_sub && cfg.sub_codec == SUB_MJPEG ? "mjpeg" : "h264", 1920 >> halvings,
                1080 >> halvings, stream_stats[stream].fps_x10 / 10.0, stream_stats[stream].kbps,
                video_qp[stream], hub_viewers[stream]);
}

static const char *client_kind(const struct conn *c) {
  if (c->mode == MODE_AUDIO)
    return "Web audio";
  if (c->mode != MODE_RTSP)
    return "Web";
  return c->tracks[TRACK_VIDEO].over_tcp || c->tracks[TRACK_AUDIO].over_tcp ? "RTSP/TCP"
                                                                            : "RTSP/UDP";
}

static const char *client_stream(const struct conn *c) {
  if (c->mode == MODE_AUDIO)
    return "audio";
  return c->video_stream == STREAM_SUB ? "sub" : "main";
}

static int is_streaming(const struct conn *c) {
  if (c->mode == MODE_RTSP)
    return c->playing;
  return c->mode != MODE_REQUESTS && c->mode != MODE_SNAPSHOT;
}

static void add_clients(struct strbuf *b) {
  const char *separator = "";
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    const struct conn *c = connections[i];
    if (!c || !is_streaming(c))
      continue;
    strbuf_printf(b, "%s{\"ip\":\"%s\",\"what\":\"%s\",\"stream\":\"%s\"}", separator, c->ip,
                  client_kind(c), client_stream(c));
    separator = ",";
  }
}

void status_json(struct strbuf *b) {
  char time_text[32], load[64];
  time_t now = time(0);
  struct tm tm;
  localtime_r(&now, &tm);
  strftime(time_text, sizeof time_text, "%Y-%m-%d %H:%M:%S", &tm);

  strbuf_printf(b, "{\"version\":\"%s\",\"name\":", VERSION);
  strbuf_json(b, cfg.name);
  strbuf_printf(b, ",\"host\":\"%s\"", mdns_host_name());
  strbuf_printf(b, ",\"time\":\"%s\",\"uptime\":%u,\"auth\":%d,\"user\":", time_text,
                (u32)(now_ms() / 1000), config_has_password());
  strbuf_json(b, cfg.user);
  if (read_file("/proc/loadavg", load, sizeof load) > 0)
    strbuf_printf(b, ",\"load\":%.2f", atof(load));
  strbuf_printf(b, ",\"cpu\":%d", cpu_percent);
  add_memory(b);
  strbuf_printf(b, ",\"wifi_quality\":%d,\"night\":%d,\"audio\":%d,\"sensor_fps\":%.1f",
                wifi_quality(), isp_is_night(), audio_available, sensor_fps_x10 / 10.0);
  strbuf_printf(b, ",\"streams\":[");
  add_video_stream(b, STREAM_MAIN);
  strbuf_printf(b, ",");
  add_video_stream(b, STREAM_SUB);
  strbuf_printf(b, "],\"clients\":[");
  add_clients(b);
  strbuf_printf(b, "]}");
}
