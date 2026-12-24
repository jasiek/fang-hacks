/* The little H.264 parsing that is needed: split a frame into its NAL units,
   and rewrite the SPS.

   A NAL unit starts after the bytes 00 00 01, and the low 5 bits of its first byte say what it is.
   SPS and PPS are the "parameter sets", the settings a decoder needs before the first frame. */
#include "fangd.h"
#include <string.h>

enum { NAL_SLICE = 1, NAL_KEY_SLICE = 5, NAL_SPS = 7, NAL_PPS = 8 };

/* ---- reading and writing single bits ---- */

struct bit_reader {
  const u8 *data;
  int len; /* bytes */
  int pos; /* bits; goes on past the end, so running out can be noticed */
};

static int read_bit(struct bit_reader *r) {
  int pos = r->pos++;
  if (pos >= r->len * 8)
    return 0;
  return r->data[pos / 8] >> (7 - pos % 8) & 1;
}

static u32 read_bits(struct bit_reader *r, int count) {
  u32 value = 0;
  while (count--)
    value = value << 1 | read_bit(r);
  return value;
}

/* Exp-Golomb code, "ue(v)" in the standard: n zeros, a one, then n more bits. */
static u32 read_golomb(struct bit_reader *r) {
  int zeros = 0;
  while (zeros < 32 && r->pos < r->len * 8 && !read_bit(r))
    zeros++;
  if (!zeros)
    return 0;
  zeros &= 31;
  return (1u << zeros) - 1 + read_bits(r, zeros);
}

struct bit_writer {
  u8 *data;
  int cap; /* bytes */
  int pos; /* bits */
};

static void write_bit(struct bit_writer *w, int bit) {
  int pos = w->pos++;
  if (pos >= w->cap * 8)
    return;
  if (pos % 8 == 0)
    w->data[pos / 8] = 0;
  w->data[pos / 8] |= bit << (7 - pos % 8);
}

static void write_golomb(struct bit_writer *w, u32 value) {
  int zeros = 0;
  value++;
  while (value >> (zeros + 1))
    zeros++;
  for (int i = 0; i < zeros; i++)
    write_bit(w, 0);
  for (int i = zeros; i >= 0; i--)
    write_bit(w, value >> i & 1);
}

/* ---- the SPS ---- */

/* Inside a NAL unit 00 00 is followed by an extra 03, so that it never looks like the start of the
   next one. These two take the extra bytes out and put them back. */
static int remove_escapes(const u8 *in, int len, u8 *out) {
  int out_len = 0, zeros = 0;
  for (int i = 0; i < len; i++) {
    if (zeros >= 2 && in[i] == 3) {
      zeros = 0;
      continue;
    }
    zeros = in[i] ? 0 : zeros + 1;
    out[out_len++] = in[i];
  }
  return out_len;
}

static int add_escapes(const u8 *in, int len, u8 *out, int cap) {
  int out_len = 0, zeros = 0;
  for (int i = 0; i < len; i++) {
    if (zeros >= 2 && in[i] <= 3) {
      if (out_len >= cap)
        return 0;
      out[out_len++] = 3;
      zeros = 0;
    }
    if (out_len >= cap)
      return 0;
    out[out_len++] = in[i];
    zeros = in[i] ? 0 : zeros + 1;
  }
  return out_len;
}

/* Reads an SPS up to the flag that says whether a VUI follows. Returns 0 if it has parts
   this encoder never writes. */
static int skip_to_vui_flag(struct bit_reader *r, u32 *reference_frames) {
  u32 profile = read_bits(r, 8);
  read_bits(r, 16); /* constraint flags, level */
  read_golomb(r);   /* seq_parameter_set_id */
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
    if (read_golomb(r) == 3) /* chroma_format_idc */
      read_bit(r);           /* separate_colour_plane_flag */
    read_golomb(r);          /* bit_depth_luma_minus8 */
    read_golomb(r);          /* bit_depth_chroma_minus8 */
    read_bit(r);             /* qpprime_y_zero_transform_bypass_flag */
    if (read_bit(r))         /* seq_scaling_matrix_present_flag */
      return 0;
  }
  read_golomb(r); /* log2_max_frame_num_minus4 */
  u32 picture_order_type = read_golomb(r);
  if (picture_order_type == 0)
    read_golomb(r); /* log2_max_pic_order_cnt_lsb_minus4 */
  else if (picture_order_type == 1)
    return 0;
  *reference_frames = read_golomb(r);
  read_bit(r);      /* gaps_in_frame_num_value_allowed_flag */
  read_golomb(r);   /* width in macroblocks */
  read_golomb(r);   /* height in macroblocks */
  if (!read_bit(r)) /* frame_mbs_only_flag */
    read_bit(r);    /* mb_adaptive_frame_field_flag */
  read_bit(r);      /* direct_8x8_inference_flag */
  if (read_bit(r))  /* frame_cropping_flag */
    for (int side = 0; side < 4; side++)
      read_golomb(r);
  return 1;
}

static void write_low_delay_vui(struct bit_writer *w, u32 reference_frames) {
  /* not present: aspect ratio, overscan, signal type, chroma location, timing,
     two HRDs, picture structure */
  for (int i = 0; i < 8; i++)
    write_bit(w, 0);
  write_bit(w, 1);     /* bitstream_restriction_flag */
  write_bit(w, 1);     /* motion_vectors_over_pic_boundaries_flag */
  write_golomb(w, 0);  /* max_bytes_per_pic_denom: no limit */
  write_golomb(w, 0);  /* max_bits_per_mb_denom: no limit */
  write_golomb(w, 15); /* log2_max_mv_length_horizontal */
  write_golomb(w, 15); /* log2_max_mv_length_vertical */
  write_golomb(w, 0);  /* max_num_reorder_frames: this is the point of it all */
  write_golomb(w, reference_frames ? reference_frames : 1); /* max_dec_frame_buffering */
}

/* The encoder never sends frames out of order, but its SPS does not say so. A decoder must
   then assume that it might, and hold frames back. A VUI (extra information at the end of the
   SPS) can settle it. */
int h264_low_delay_sps(const u8 *in, int len, u8 *out, int cap) {
  u8 plain[80], changed[96];
  if (len < 5 || len > 64 || cap < 1)
    return 0;
  int plain_len = remove_escapes(in + 1, len - 1, plain);

  struct bit_reader r = { plain, plain_len, 0 };
  u32 reference_frames;
  if (!skip_to_vui_flag(&r, &reference_frames))
    return 0;
  int vui_flag_at = r.pos;
  int has_vui = read_bit(&r), ran_out = r.pos > plain_len * 8;
  if (has_vui || ran_out || reference_frames > 16)
    return 0;

  struct bit_writer w = { changed, sizeof changed, 0 };
  r.pos = 0;
  while (w.pos < vui_flag_at)
    write_bit(&w, read_bit(&r));
  write_bit(&w, 1); /* vui_parameters_present_flag */
  write_low_delay_vui(&w, reference_frames);
  write_bit(&w, 1); /* end mark, then zeros up to a whole byte */
  while (w.pos % 8)
    write_bit(&w, 0);

  out[0] = in[0];
  int body_len = add_escapes(changed, w.pos / 8, out + 1, cap - 1);
  return body_len ? body_len + 1 : 0;
}

/* ---- splitting a frame ---- */

static void store_sps(struct h264_params *params, const u8 *nal, int len, int *changed) {
  u8 sps[sizeof params->sps];
  int sps_len = h264_low_delay_sps(nal, len, sps, sizeof sps);
  if (!sps_len) { /* use it as it is */
    if (len > (int)sizeof sps)
      return;
    memcpy(sps, nal, len);
    sps_len = len;
  }
  if (sps_len == params->sps_len && !memcmp(sps, params->sps, sps_len))
    return;
  memcpy(params->sps, sps, sps_len);
  params->sps_len = sps_len;
  *changed = 1;
}

static void store_pps(struct h264_params *params, const u8 *nal, int len, int *changed) {
  if (len > (int)sizeof params->pps)
    return;
  if (len == params->pps_len && !memcmp(nal, params->pps, len))
    return;
  memcpy(params->pps, nal, len);
  params->pps_len = len;
  *changed = 1;
}

static int is_picture(int nal_type) {
  return nal_type == NAL_SLICE || nal_type == NAL_KEY_SLICE;
}

/* Where the NAL unit that starts at `start` ends: at the next 00 00 00 or 00 00 01. */
static int find_nal_end(const struct frame *f, int start) {
  const u8 *d = f->data;
  for (int i = start; i + 2 < f->len; i++)
    if (!d[i] && !d[i + 1] && d[i + 2] <= 1)
      return i;
  return f->len;
}

int h264_split(struct frame *f, struct h264_params *params, int *params_changed) {
  const u8 *d = f->data;
  int pos = 0;
  f->num_nals = 0;
  f->is_key = 0;
  while (pos + 3 < f->len && f->num_nals < MAX_NALS) {
    if (d[pos] || d[pos + 1] || d[pos + 2] != 1) {
      pos++;
      continue;
    }
    int start = pos + 3, type = d[start] & 31;
    /* The encoder puts the whole picture last, in one slice. Not searching through it saves a
       lot on this CPU. */
    int end = is_picture(type) ? f->len : find_nal_end(f, start);
    pos = end;
    while (end > start && !d[end - 1])
      end--; /* zeros added as padding */
    int len = end - start;
    if (!len)
      continue;

    if (type == NAL_SPS) {
      store_sps(params, d + start, len, params_changed);
    } else if (type == NAL_PPS) {
      store_pps(params, d + start, len, params_changed);
    } else if (is_picture(type)) {
      if (type == NAL_KEY_SLICE)
        f->is_key = 1;
      f->nals[f->num_nals].offset = start;
      f->nals[f->num_nals].len = len;
      f->num_nals++;
    }
  }
  return f->num_nals;
}
