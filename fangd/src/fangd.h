/* fangd - single-binary firmware for the XiaoFang (SONiX SN98600) camera.

   How a picture travels:

     video.c   captures it and has the chip compress it     video thread
     h264.c    finds the parts of the compressed frame      video thread
     hub.c     hands the frame over                         to the network thread
     net.c     gives it to every viewer's queue             network thread
     send.c    packs it as RTP or MP4 and sends it          network thread

   Requests come in through conn.c, and http.c or rtsp.c answers them. main.c runs all this in a
   child process, and starts it again when it fails. */
#ifndef FANGD_H
#define FANGD_H
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#define VERSION      "0.1.0"
#define AUTH_REALM   "fangd"
#define EXIT_RESTART 42 /* exit code with which the child asks for a clean restart */

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/* ---- util.c ---- */

extern const char *log_path; /* null: log to stderr */
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

u64 now_ms(void);  /* time since boot */
u32 now_90k(void); /* the same in 1/90000 s, the clock of RTP video. Wraps around. */
u32 now_8k(void);  /* the same in 1/8000 s, the clock of RTP audio. Wraps around. */

void random_bytes(void *out, int count);
int base64(const u8 *in, int len, char *out); /* out needs 4 * (len + 2) / 3 + 1 bytes */
int equal_const_time(const char *a, const char *b);
int url_decode(char *s); /* in place; -1 on bad escapes or control characters */

/* Both return the bytes read, or -1. The text always ends with a 0. */
int read_file(const char *path, char *buf, int cap);
int read_file_end(const char *path, char *buf, int cap); /* the last whole lines that fit */
int write_file(const char *path, const char *text);      /* for /proc and /sys; 0 on success */

struct strbuf { /* a string that grows as needed; start with { 0 }, free .data at the end */
  char *data;
  int len, cap;
};

void strbuf_add(struct strbuf *b, const void *data, int len);
void strbuf_printf(struct strbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void strbuf_json(struct strbuf *b, const char *s); /* quoted and escaped */

/* ---- md5.c ---- */

void md5_hex(const void *data, size_t len, char out[33]);
void md5_hex_printf(char out[33], const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* ---- config.c ---- */

enum { SUB_H264, SUB_MJPEG };

enum { NIGHT_AUTO, NIGHT_DAY, NIGHT_ON };

struct config {
  char name[32], timezone[48];
  char user[32], password_hash[33]; /* MD5 of user:realm:password, as Digest login needs it */
  int status_led;
  int http_port, rtsp_port;
  int main_size, main_fps, main_kbps, main_key_interval;
  int sub_codec, sub_size, sub_fps, sub_kbps, sub_jpeg_quality;
  int audio, audio_gain, audio_boost;
  int brightness, contrast, saturation, sharpness;
  int mirror, flip, mains_60hz, night, clock;
};
extern struct config cfg;

void config_load(const char *path);
int config_save(const struct config *c);
int config_has_password(void);
void config_json(struct strbuf *b); /* values, limits and defaults, but never the password */

/* Sets one value from text. */
enum { CONFIG_OK, CONFIG_NEEDS_RESTART, CONFIG_UNKNOWN_KEY = -1, CONFIG_BAD_VALUE = -2 };

int config_set(struct config *c, const char *key, const char *value);

/* ---- hub.c: frames from the capture threads to the network thread ---- */

enum { STREAM_MAIN, STREAM_SUB, STREAM_AUDIO, STREAM_SNAPSHOT, NUM_STREAMS };

#define NUM_VIDEO_STREAMS 2
#define MAX_NALS          6

struct frame {
  struct frame *next;
  int refs; /* network thread only */
  int stream;
  int is_key;    /* can be decoded without the frames before it */
  u32 timestamp; /* now_90k() for video, now_8k() for audio */
  int num_nals;  /* H.264 only: the parts of the frame, without parameter sets */

  struct {
    int offset, len;
  } nals[MAX_NALS];

  int len;
  u8 data[];
};

int hub_init(void); /* returns a file descriptor that is readable while frames wait */
struct frame *frame_new(int cap);
void frame_unref(struct frame *f);
void hub_push(struct frame *f);   /* the hub owns the frame from then on */
struct frame *hub_take_all(void); /* linked list, oldest first */

/* Requests to the capture threads, set by the network thread. */
extern volatile int hub_viewers[NUM_STREAMS];
extern volatile int hub_need_key[NUM_VIDEO_STREAMS]; /* the next frame must be a key frame */
extern volatile int hub_need_snapshot;

/* ---- h264.c ---- */

struct h264_params { /* what a decoder must know before the first frame */
  u8 sps[80], pps[64];
  int sps_len, pps_len;
  int width, height;
};

/* Rewrites an SPS so that it tells decoders not to hold frames back. Returns the new length, or 0
   if there was nothing to do. */
int h264_low_delay_sps(const u8 *in, int len, u8 *out, int cap);

/* Finds the NAL units of a frame and fills in nals, num_nals and is_key. Parameter sets go to
   params instead. Returns the number of units. */
int h264_split(struct frame *f, struct h264_params *params, int *params_changed);

/* ---- video.c and audio.c ---- */

void video_start(void);
extern struct h264_params
    video_params[NUM_VIDEO_STREAMS]; /* fixed once video_params_ready is set */
extern volatile int video_params_ready[NUM_VIDEO_STREAMS];
extern volatile int video_qp[NUM_VIDEO_STREAMS]; /* compression now: 22 fine to 48 coarse */
extern volatile int sensor_fps_x10;

void audio_start(void);
extern volatile int audio_available;

/* Heartbeats hold the low 32 bits of now_ms(), since this CPU cannot read or write 64 at once.
   Compare them by difference only. */
extern volatile u32 video_heartbeat; /* last picture from the sensor; 0 before the first */
extern volatile u32 *net_heartbeat;  /* last turn of the network loop; shared with the supervisor */

/* ---- isp.c: picture settings of the image signal processor, night vision, lights ---- */

void isp_init(void);
void isp_apply(void);        /* after a change of settings */
void isp_every_second(void); /* switches between day and night */
int isp_is_night(void);

void timezone_init(void);  /* only while there is a single thread: setenv is not thread safe */
void timezone_apply(void); /* tells the kernel the current offset, for the clock on the picture */

/* ---- wifi.c ---- */

extern const char *wifi_conf_path;

enum { WIFI_STARTED, WIFI_BUSY = -1, WIFI_BAD_INPUT = -2 };

int wifi_start_scan(void);
int wifi_start_join(const char *ssid, const char *password);
void wifi_json(struct strbuf *b);

/* ---- mp4.c ---- */

#define MP4_FRAGMENT_HEADER_LEN 108

/* The start of an MP4 stream. Returns its length, or -1 if it does not fit. */
int mp4_init_segment(u8 *out, int cap, const struct h264_params *params);
/* What goes before each frame. Writes MP4_FRAGMENT_HEADER_LEN bytes. Times in 1/90000 s. */
void mp4_fragment_header(u8 *out, u32 seq, u64 start_time, u32 duration, u32 size, int is_key);

/* ---- auth.c ---- */

/* Adds a WWW-Authenticate line; extra goes at its end. */
void auth_challenge(struct strbuf *b, const char *extra);
/* authorization: the client's header or null. uri: what it must be signed for, or null for any. */
int auth_ok(const char *authorization, const char *method, const char *uri);

/* ---- net.c ---- */

void net_run(void) __attribute__((noreturn));

/* ---- web/index.html, compressed; made by the Makefile ---- */

extern const u8 web_index_gz[];
extern const unsigned web_index_gz_len;

#endif
