/* fangd - single-binary firmware for the XiaoFang (SONiX SN98600) camera. */
#ifndef FANGD_H
#define FANGD_H
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#define VERSION "0.1.0"
#define REALM "fangd"
#define EXIT_RESTART 42 /* child asks the supervisor for a clean restart */

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/* ---- util.c ---- */
void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
u64 now_ms(void);      /* monotonic */
u32 now_90k(void);     /* monotonic, RTP video clock; wraps */
void random_bytes(void *p, int n);
void md5_hex(const void *data, size_t n, char out[33]);
void md5_hexf(char out[33], const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int base64(const u8 *in, int n, char *out); /* out needs 4*(n+2)/3+1 */
int ct_equal(const char *a, const char *b); /* constant time */
int read_file(const char *path, char *buf, int cap); /* bytes read, NUL-terminated, or -1 */
int read_tail(const char *path, char *buf, int cap); /* the same for the end of the file, whole lines */
int write_file(const char *path, const char *text);  /* for /proc and /sys; 0 on success */
int url_decode(char *s); /* in place; -1 on malformed or control characters */
extern const char *log_path;

struct sb { char *p; int len, cap; }; /* growable string */
void sb_add(struct sb *b, const void *d, int n);
void sb_fmt(struct sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json(struct sb *b, const char *s); /* quoted and escaped */

/* ---- config.c ---- */
struct config {
  char name[32], user[32], ha1[33], tz[48];
  int http_port, rtsp_port;
  int main_size, main_fps, main_kbps, main_gop;
  int sub_codec, sub_size, sub_fps, sub_kbps, sub_quality;
  int audio, audio_gain, audio_boost;
  int brightness, contrast, saturation, sharpness, mirror, flip, hz;
  int night, osd, led;
};
enum { SUB_H264, SUB_MJPEG };
enum { NIGHT_AUTO, NIGHT_DAY, NIGHT_ON };
extern struct config cfg;
void config_load(const char *path);
int config_save(const struct config *c);
/* Sets one key from text. 0 ok, 1 ok but needs a restart, -1 unknown key, -2 bad value. */
int config_set(struct config *c, const char *key, const char *val);
void config_json(struct sb *b); /* values plus schema, never the password hash */
int config_auth_on(void);

/* ---- hub.c: frames from the capture threads to the network thread ---- */
enum { ST_MAIN, ST_SUB, ST_AUDIO, ST_JPEG, NSTREAM };
#define MAXNAL 6
struct frame {
  struct frame *next;
  int ref, stream, key;
  u32 ts; /* 90 kHz for video, 8 kHz for audio */
  int len, nnal;
  struct { int off, len; } nal[MAXNAL];
  u8 data[];
};
int hub_init(void); /* returns the fd that turns readable when frames wait */
struct frame *frame_new(int cap);
void hub_push(struct frame *f);  /* takes ownership */
struct frame *hub_take(void);    /* whole list, oldest first */
void frame_unref(struct frame *f); /* network thread only */

/* Written by the network thread, read by the capture threads. */
extern volatile int hub_want[NSTREAM]; /* subscribers per stream */
extern volatile int hub_key[2];        /* next frame must be a key frame */
extern volatile int hub_snap;          /* a JPEG is wanted */

/* ---- h264.c ---- */
struct params { u8 sps[80], pps[64]; int nsps, npps, w, h; };
/* Adds a VUI saying "no reordering" to an SPS that has none. Returns the new length, or 0 if left alone. */
int sps_low_delay(const u8 *in, int n, u8 *out, int cap);
int h264_split(struct frame *f, struct params *p, int *params_changed); /* fills nal[], key */

/* ---- video.c / audio.c ---- */
extern struct params vparams[2];
extern volatile int vparams_ready[2];
/* Heartbeats are the low 32 bits of now_ms(): this CPU cannot read or write 64 at once. Compare by difference. */
extern volatile u32 video_beat; /* last sensor frame; 0 before the first */
extern volatile int sensor_fps10, video_qp[2];
void video_start(void);
void audio_start(void);
extern volatile int audio_ok;

/* ---- isp.c ---- */
void isp_init(void);
void isp_apply(void); /* image settings, OSD, LED from cfg */
void isp_tick(void);  /* once a second: day/night */
int isp_is_night(void);
void tz_init(void);   /* reads the time zone setting; before any thread starts, setenv is not thread safe */
void tz_apply(void);  /* hands the current offset to the kernel, for the clock on the picture */

/* ---- wifi.c ---- */
int wifi_start_scan(void);                              /* -1 if a job is running */
extern const char *wpa_conf;
int wifi_start_join(const char *ssid, const char *psk); /* -1 busy, -2 bad input */
void wifi_json(struct sb *b);

/* ---- mp4.c ---- */
int mp4_init_segment(u8 *out, int cap, const struct params *p);
#define MP4_FRAG_HDR 108 /* moof + mdat header */
void mp4_fragment(u8 *out, u32 seq, u64 tfdt, u32 dur, u32 size, int key);

/* ---- auth.c ---- */
void auth_challenge(struct sb *b, const char *proto_header_end); /* WWW-Authenticate line */
int auth_ok(const char *authorization, const char *method, const char *must_uri);

/* ---- net.c ---- */
extern volatile u32 *net_beat; /* tells the supervisor that the loop turns */
void net_run(void) __attribute__((noreturn));

/* ---- embedded page (generated) ---- */
extern const u8 web_index_gz[];
extern const unsigned web_index_gz_len;
#endif
