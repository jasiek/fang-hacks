/* Fragmented MP4, as browsers want it for Media Source Extensions. Every frame is a fragment of its
   own, so packing adds no delay.

   An MP4 file is a tree of boxes: 4 bytes of length, 4 letters of type, then the
   content. The numbers written below are the fields of each box in the order of the
   standard (ISO 14496-12 and -15). */
#include "fangd.h"
#include <string.h>

#define VIDEO_TIMESCALE 90000
#define TRACK_ID        1

struct writer {
  u8 *out;
  int len, cap; /* len goes on past cap, so that running out can be noticed */
};

static void put_bytes(struct writer *w, const void *data, int len) {
  if (w->len + len <= w->cap)
    memcpy(w->out + w->len, data, len);
  w->len += len;
}

static void put_u8(struct writer *w, u32 value) {
  u8 byte = value;
  put_bytes(w, &byte, 1);
}

static void put_u16(struct writer *w, u32 value) {
  put_u8(w, value >> 8);
  put_u8(w, value);
}

static void put_u32(struct writer *w, u32 value) {
  put_u16(w, value >> 16);
  put_u16(w, value);
}

static void put_zeros(struct writer *w, int count) {
  while (count-- > 0)
    put_u8(w, 0);
}

/* Starts a box and returns its position for box_end(), which fills in the length. */
static int box_start(struct writer *w, const char *type) {
  int start = w->len;
  put_u32(w, 0);
  put_bytes(w, type, 4);
  return start;
}

/* A "full" box also has a version and flags. */
static int full_box_start(struct writer *w, const char *type, u32 version_and_flags) {
  int start = box_start(w, type);
  put_u32(w, version_and_flags);
  return start;
}

static void box_end(struct writer *w, int start) {
  if (w->len > w->cap)
    return;
  struct writer length = { w->out + start, 0, 4 };
  put_u32(&length, w->len - start);
}

static void put_identity_matrix(struct writer *w) {
  static const u32 matrix[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
  for (int i = 0; i < 9; i++)
    put_u32(w, matrix[i]);
}

static void put_file_type(struct writer *w) {
  int ftyp = box_start(w, "ftyp");
  put_bytes(w, "iso5", 4);
  put_u32(w, 512);
  put_bytes(w, "iso5iso6mp41avc1", 16);
  box_end(w, ftyp);
}

static void put_movie_header(struct writer *w) {
  int mvhd = full_box_start(w, "mvhd", 0);
  put_zeros(w, 8);     /* created, modified */
  put_u32(w, 1000);    /* timescale */
  put_u32(w, 0);       /* duration: unknown */
  put_u32(w, 0x10000); /* rate 1.0 */
  put_u16(w, 0x100);   /* volume 1.0 */
  put_zeros(w, 10);
  put_identity_matrix(w);
  put_zeros(w, 24);
  put_u32(w, TRACK_ID + 1); /* next track id */
  box_end(w, mvhd);
}

static void put_track_header(struct writer *w, int width, int height) {
  int tkhd = full_box_start(w, "tkhd", 3); /* enabled, in the movie */
  put_zeros(w, 8);                         /* created, modified */
  put_u32(w, TRACK_ID);
  put_zeros(w, 4 + 4); /* reserved, duration */
  put_zeros(w, 16);    /* reserved, layer, group, volume */
  put_identity_matrix(w);
  put_u32(w, width << 16); /* 16.16 fixed point */
  put_u32(w, height << 16);
  box_end(w, tkhd);
}

static void put_media_header(struct writer *w) {
  int mdhd = full_box_start(w, "mdhd", 0);
  put_zeros(w, 8); /* created, modified */
  put_u32(w, VIDEO_TIMESCALE);
  put_u32(w, 0);      /* duration */
  put_u16(w, 0x55c4); /* language: undetermined */
  put_u16(w, 0);
  box_end(w, mdhd);

  int hdlr = full_box_start(w, "hdlr", 0);
  put_u32(w, 0);
  put_bytes(w, "vide", 4);
  put_zeros(w, 12);
  put_bytes(w, "video", 6); /* with its final 0 */
  box_end(w, hdlr);
}

static void put_data_reference(struct writer *w) { /* "the data is in this same file" */
  int dinf = box_start(w, "dinf");
  int dref = full_box_start(w, "dref", 0);
  put_u32(w, 1); /* entries */
  int url = full_box_start(w, "url ", 1);
  box_end(w, url);
  box_end(w, dref);
  box_end(w, dinf);
}

static void put_decoder_settings(struct writer *w, const struct h264_params *params) {
  int avcc = box_start(w, "avcC");
  put_u8(w, 1);              /* version */
  put_u8(w, params->sps[1]); /* profile */
  put_u8(w, params->sps[2]); /* compatibility */
  put_u8(w, params->sps[3]); /* level */
  put_u8(w, 0xff);           /* each NAL unit is preceded by 4 bytes of length */
  put_u8(w, 0xe0 | 1);       /* one SPS */
  put_u16(w, params->sps_len);
  put_bytes(w, params->sps, params->sps_len);
  put_u8(w, 1); /* one PPS */
  put_u16(w, params->pps_len);
  put_bytes(w, params->pps, params->pps_len);
  if (params->sps[1] >= 100) { /* High profile and up */
    put_u8(w, 0xfc | 1);       /* 4:2:0 */
    put_u8(w, 0xf8);           /* 8 bit luma */
    put_u8(w, 0xf8);           /* 8 bit chroma */
    put_u8(w, 0);              /* no SPS extensions */
  }
  box_end(w, avcc);
}

static void put_sample_description(struct writer *w, const struct h264_params *params) {
  int stsd = full_box_start(w, "stsd", 0);
  put_u32(w, 1); /* entries */
  int avc1 = box_start(w, "avc1");
  put_zeros(w, 6);
  put_u16(w, 1); /* data reference */
  put_zeros(w, 16);
  put_u16(w, params->width);
  put_u16(w, params->height);
  put_u32(w, 0x480000); /* 72 dpi */
  put_u32(w, 0x480000);
  put_u32(w, 0);
  put_u16(w, 1);    /* frames per sample */
  put_zeros(w, 32); /* compressor name */
  put_u16(w, 24);   /* depth */
  put_u16(w, 0xffff);
  put_decoder_settings(w, params);
  box_end(w, avc1);
  box_end(w, stsd);
}

/* The tables that list the frames of a normal MP4. Here they are empty: the
   fragments bring the frames. */
static void put_empty_table(struct writer *w, const char *type, int content_len) {
  int table = full_box_start(w, type, 0);
  put_zeros(w, content_len);
  box_end(w, table);
}

static void put_track(struct writer *w, const struct h264_params *params) {
  int trak = box_start(w, "trak");
  put_track_header(w, params->width, params->height);
  int mdia = box_start(w, "mdia");
  put_media_header(w);
  int minf = box_start(w, "minf");
  int vmhd = full_box_start(w, "vmhd", 1);
  put_zeros(w, 8);
  box_end(w, vmhd);
  put_data_reference(w);
  int stbl = box_start(w, "stbl");
  put_sample_description(w, params);
  put_empty_table(w, "stts", 4);
  put_empty_table(w, "stsc", 4);
  put_empty_table(w, "stsz", 8);
  put_empty_table(w, "stco", 4);
  box_end(w, stbl);
  box_end(w, minf);
  box_end(w, mdia);
  box_end(w, trak);
}

static void put_fragment_defaults(struct writer *w) {
  int mvex = box_start(w, "mvex");
  int trex = full_box_start(w, "trex", 0);
  put_u32(w, TRACK_ID);
  put_u32(w, 1);    /* sample description */
  put_zeros(w, 12); /* default duration, size, flags */
  box_end(w, trex);
  box_end(w, mvex);
}

int mp4_init_segment(u8 *out, int cap, const struct h264_params *params) {
  struct writer w = { out, 0, cap };
  put_file_type(&w);
  int moov = box_start(&w, "moov");
  put_movie_header(&w);
  put_track(&w, params);
  put_fragment_defaults(&w);
  box_end(&w, moov);
  return w.len <= cap ? w.len : -1;
}

void mp4_fragment_header(u8 *out, u32 seq, u64 start_time, u32 duration, u32 size, int is_key) {
  struct writer writer = { out, 0, MP4_FRAGMENT_HEADER_LEN }, *w = &writer;
  int moof = box_start(w, "moof");
  int mfhd = full_box_start(w, "mfhd", 0);
  put_u32(w, seq);
  box_end(w, mfhd);

  int traf = box_start(w, "traf");
  int tfhd = full_box_start(w, "tfhd", 0x020000); /* offsets count from the start of moof */
  put_u32(w, TRACK_ID);
  box_end(w, tfhd);
  int tfdt = full_box_start(w, "tfdt", 0x01000000); /* version 1: 64 bit time */
  put_u32(w, start_time >> 32);
  put_u32(w, start_time);
  box_end(w, tfdt);
  int trun = full_box_start(w, "trun", 0x000701); /* has offset, duration, size and flags */
  put_u32(w, 1);                                  /* samples */
  put_u32(w, MP4_FRAGMENT_HEADER_LEN);            /* offset of the data */
  put_u32(w, duration);
  put_u32(w, size);
  put_u32(w, is_key ? 0x02000000 : 0x01010000); /* depends on no other frame, or on earlier ones */
  box_end(w, trun);
  box_end(w, traf);
  box_end(w, moof);

  put_u32(w, size + 8); /* the frame itself follows */
  put_bytes(w, "mdat", 4);
}
