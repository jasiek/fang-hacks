/* One client connection, HTTP or RTSP, and what the network files share. All of it belongs
   to the network thread. */
#ifndef CONN_H
#define CONN_H
#include "fangd.h"
#include <netinet/in.h>
#include <sys/uio.h>

#define MAX_CONNECTIONS 24
#define REQUEST_MAX     6144
#define UNSENT_MAX                                                                                 \
  (64 * 1024) /* take no more requests from a client that does not read the replies */
#define QUEUE_FRAMES      90 /* per client */
#define QUEUE_BYTES       (700 * 1024)
#define RTP_PAYLOAD_MAX   1400
#define RTP_HEADER_MAX    20 /* 4 for RTP over TCP, 12 for RTP, 2 for a split NAL unit, 2 spare */
#define PACKETS_PER_WRITE 14
#define UDP_FIRST_PORT    6970 /* RTP; RTCP is the next one */

enum mode {
  MODE_REQUESTS, /* answering requests, not streaming */
  MODE_RTSP,
  MODE_MP4,
  MODE_MJPEG,
  MODE_AUDIO,
  MODE_SNAPSHOT /* waiting for the picture that was asked for */
};

struct track { /* RTSP sends picture and sound as two tracks */
  int enabled;
  int over_tcp, channel;              /* inside the RTSP connection; RTCP uses channel + 1 */
  struct sockaddr_in rtp_to, rtcp_to; /* over UDP */
  u16 sequence;
  u32 source_id, packets, bytes;
  u64 next_report; /* now_ms() */
};

enum { TRACK_VIDEO, TRACK_AUDIO };

struct conn {
  int fd;
  int is_rtsp;
  char ip[16];
  u64 last_active; /* now_ms() */
  int closing;     /* close as soon as everything is sent */
  int blocked;     /* the socket is full: wait until it takes more */

  enum mode mode;
  int video_stream; /* STREAM_MAIN or STREAM_SUB */

  /* requests in, replies out */
  char in[REQUEST_MAX + 1];
  int in_len;
  struct strbuf out;
  int out_sent;

  /* frames waiting to be sent: a ring */
  struct frame *queue[QUEUE_FRAMES];
  int queue_first, queue_len, queue_bytes;
  int wait_for_key;

  /* the frame being sent, and how far it is */
  struct frame *frame;
  int nal_index, nal_offset;

  /* the current write: pieces of memory, sent in one go */
  struct iovec pieces[2 * PACKETS_PER_WRITE + 4];
  int piece_count, piece_next;
  u8 headers[PACKETS_PER_WRITE * RTP_HEADER_MAX + 64];
  u8 nal_lengths[MAX_NALS][4];

  /* RTSP */
  struct track tracks[2];
  char session[17];
  int playing;

  /* MP4 */
  u32 mp4_sequence, mp4_last_timestamp;
  u64 mp4_time;
};

/* ---- conn.c ---- */

extern struct conn *connections[MAX_CONNECTIONS]; /* null where free */
void conn_accept(int listen_fd, int is_rtsp);
void conn_close(int index);
int conn_read(struct conn *c); /* reads and answers requests; -1: close the connection */
void conn_enqueue(struct conn *c, struct frame *f);
void conn_clear_queue(struct conn *c);
void conn_count_viewers(void); /* call after any change of mode or playing */
/* The value of a header, or null. Copied to out. */
const char *find_header(const char *request, const char *name, char *out, int cap);

/* ---- send.c ---- */

int conn_send(struct conn *c); /* sends what the socket takes; -1: close the connection */
extern int rtp_fd, rtcp_fd;    /* UDP sockets, -1 if there are none */
extern int udp_blocked;

/* ---- http.c and rtsp.c ---- */

void http_request(struct conn *c, const char *request, char *body);
void http_reply(struct conn *c, int code, const char *type, const char *headers, const void *body,
                int len);
void http_text(struct conn *c, int code, const char *text);
void rtsp_request(struct conn *c, const char *request);

/* ---- status.c ---- */

void status_count_frame(const struct frame *f);
void status_every_second(u64 now);
void status_json(struct strbuf *b);

/* ---- lan.c: the local network ---- */

struct lan {
  struct in_addr address, netmask; /* 0 while there is none */
  u8 mac[6];
};
extern struct lan lan;
void lan_update(void); /* every second */
int lan_is_neighbor(struct in_addr from);
int lan_open(int port, int hops);
void lan_join(int fd, const char *group);
void lan_report_membership(const char *group);

/* ---- onvif.c: for Home Assistant and video recorders ---- */

int onvif_open(int http_port); /* returns the socket for searches, or -1 */
void onvif_receive(void);
void onvif_every_second(void);
void onvif_request(struct conn *c, const char *service, const char *xml, int logged_in);

/* ---- mdns.c: the name xiaofang.local ---- */

int mdns_open(int http_port, int rtsp_port); /* returns the socket, or -1 */
void mdns_receive(void);
void mdns_run(u64 now); /* on every turn of the loop */
void mdns_every_second(void);
const char *mdns_host_name(void); /* "" while there is none */

/* ---- net.c ---- */

extern int udp_port;         /* of rtp_fd */
void net_restart_soon(void); /* after the reply has gone out */
void net_reboot_soon(void);
int net_is_restarting(void);

#endif
