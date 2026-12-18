//
// printx.c - Evebot Print X protocol, swath encoders and image pipeline.
//
// Copyright (c) 2026 Nicklas Jonsson. MIT license.
//

#include "printx.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  define poll WSAPoll
#  define px_close closesocket
typedef SSIZE_T ssize_t;
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  define px_close close
#endif

static const unsigned char HDR[3] = { 0x6a, 0xa6, 0xab };


// ======================================================================= encoders

// Band order top->bottom, fire-bit index j = group * 3 + bit
static const int ORDER[12] = { 0, 3, 1, 4, 2, 5, 6, 9, 7, 10, 8, 11 };
static const int GBYTE[4] = { 0, 1, 4, 5 };
static const int K0[3] = { 7, 4, 1 };        // Y, M, C


void
px_blank_mono(unsigned char *out)
{
  for (int i = 0; i < PX_BLOCKS; i ++)
  {
    memset(out + i * 9, 7, 8);
    out[i * 9 + 8] = 0;
  }
}


void
px_encode_mono(const unsigned char *rows, unsigned char *out)
{
  px_blank_mono(out);

  for (int c = 0; c < PX_NCOL; c ++)
  {
    for (int k = 0; k < 14; k ++)
    {
      int fire[12] = { 0 }, any = 0;

      for (int n = 0; n < 12; n ++)
      {
        fire[ORDER[n]] = rows[(n * 14 + k) * PX_NCOL + c] ? 1 : 0;
        any |= fire[ORDER[n]];
      }
      if (!any)
        continue;

      unsigned char *b = out + (1 + c * 14 + (13 - k)) * 9;

      for (int g = 0; g < 4; g ++)
      {
        int v = 7;
        for (int bit = 0; bit < 3; bit ++)
          if (fire[g * 3 + bit])
            v &= ~(1 << bit);
        b[GBYTE[g]] = (unsigned char)v;
      }

      int lo = fire[0] | fire[1] | fire[2] | fire[3] | fire[4] | fire[5];
      int hi = fire[6] | fire[7] | fire[8] | fire[9] | fire[10] | fire[11];

      if (lo)
      {
        b[5] |= 0x08;
        b[6] |= 0x08;
        b[7] |= 0x08;
      }
      b[8] = hi ? 0x10 : 0x00;
    }
  }
}


void
px_encode_color(const unsigned char *planes, bool forward, unsigned char *out)
{
  for (int c = 0; c < PX_CNCOL; c ++)
    for (int k = 0; k < 14; k ++)
    {
      unsigned char *b = out + (c * 14 + k) * 9;
      memset(b, 7, 8);
      b[8] = 0;
    }

  for (int bit = 0; bit < 3; bit ++)
    for (int n = 0; n < PX_CROWS; n ++)
    {
      int by = (n + 7) / 14, k = (K0[bit] + 5 * n) % 14;
      const unsigned char *row = planes + (bit * PX_CROWS + n) * PX_CNCOL;

      for (int c = 0; c < PX_CNCOL; c ++)
      {
        int src = forward ? c : PX_CNCOL - 1 - c;
        if (row[src])
          out[(c * 14 + k) * 9 + by] &= (unsigned char)~(1 << bit);
      }
    }

  for (int i = 0; i < PX_CNCOL * 14; i ++)
  {
    unsigned char *b = out + i * 9;
    int f3 = 0, f4 = 0;

    for (int by = 0; by < 8; by ++)
      if ((b[by] & 7) != 7)
      {
        f4 = 1;
        if (by < 4)
          f3 = 1;
      }
    if (f3)
    {
      b[5] |= 8;
      b[6] |= 8;
      b[7] |= 8;
    }
    b[8] = f4 ? 16 : 0;
  }
}


void
px_blank_color(unsigned char *out)
{
  unsigned char *z = calloc(3 * PX_CROWS * PX_CNCOL, 1);
  px_encode_color(z, true, out);
  free(z);
}


// ======================================================================= images

px_image_t *
px_image_new(int width, int height, int channels)
{
  px_image_t *im = calloc(1, sizeof(px_image_t));

  if (!im)
    return NULL;
  im->width    = width;
  im->height   = height;
  im->channels = channels;
  im->pixels   = malloc((size_t)width * height * channels);
  if (!im->pixels)
  {
    free(im);
    return NULL;
  }
  memset(im->pixels, 255, (size_t)width * height * channels);
  return im;
}


void
px_image_free(px_image_t *im)
{
  if (im)
  {
    free(im->pixels);
    free(im);
  }
}


px_image_t *
px_image_convert(const px_image_t *im, int channels)
{
  px_image_t *out = px_image_new(im->width, im->height, channels);
  size_t n = (size_t)im->width * im->height;

  if (!out)
    return NULL;
  for (size_t i = 0; i < n; i ++)
  {
    const unsigned char *s = im->pixels + i * im->channels;
    unsigned char *d = out->pixels + i * channels;

    if (im->channels == channels)
      memcpy(d, s, channels);
    else if (channels == 1)             // ITU-R 601 luma, like PIL "L"
      d[0] = (unsigned char)((s[0] * 299 + s[1] * 587 + s[2] * 114 + 500) / 1000);
    else
      d[0] = d[1] = d[2] = s[0];
  }
  return out;
}


static int
px_luma(const px_image_t *im, int x, int y)
{
  const unsigned char *p = im->pixels + ((size_t)y * im->width + x) * im->channels;

  if (im->channels == 1)
    return p[0];
  return (p[0] * 299 + p[1] * 587 + p[2] * 114) / 1000;
}


px_image_t *
px_image_trim(const px_image_t *im, int threshold)
{
  int x0 = im->width, y0 = im->height, x1 = -1, y1 = -1;

  for (int y = 0; y < im->height; y ++)
    for (int x = 0; x < im->width; x ++)
      if (px_luma(im, x, y) < threshold)
      {
        if (x < x0) x0 = x;
        if (x > x1) x1 = x;
        if (y < y0) y0 = y;
        if (y > y1) y1 = y;
      }

  if (x1 < 0)
    return NULL;

  px_image_t *out = px_image_new(x1 - x0 + 1, y1 - y0 + 1, im->channels);
  if (!out)
    return NULL;
  for (int y = y0; y <= y1; y ++)
    memcpy(out->pixels + (size_t)(y - y0) * out->width * out->channels,
           im->pixels + ((size_t)y * im->width + x0) * im->channels,
           (size_t)out->width * out->channels);
  return out;
}


// Separable area-average resampling (correct for up- and down-scaling).
static void
px_scale_axis(const float *src, int n_in, int stride_in, float *dst, int n_out,
              int stride_out, int count, int count_stride_in, int count_stride_out)
{
  double scale = (double)n_in / n_out;

  for (int o = 0; o < n_out; o ++)
  {
    double a = o * scale, b = (o + 1) * scale;
    int ia = (int)floor(a), ib = (int)ceil(b);

    if (ib > n_in)
      ib = n_in;
    for (int k = 0; k < count; k ++)
    {
      double sum = 0.0, wsum = 0.0;

      for (int i = ia; i < ib; i ++)
      {
        double w = fmin(b, i + 1) - fmax(a, i);
        if (w <= 0)
          continue;
        sum  += w * src[(size_t)i * stride_in + (size_t)k * count_stride_in];
        wsum += w;
      }
      dst[(size_t)o * stride_out + (size_t)k * count_stride_out] = wsum > 0 ? (float)(sum / wsum) : 255.0f;
    }
  }
}


px_image_t *
px_image_scale(const px_image_t *im, int width, int height)
{
  int ch = im->channels, w = im->width, h = im->height;
  float *src = malloc(sizeof(float) * (size_t)w * h * ch);
  float *tmp = malloc(sizeof(float) * (size_t)width * h * ch);
  float *dst = malloc(sizeof(float) * (size_t)width * height * ch);
  px_image_t *out = px_image_new(width, height, ch);

  if (!src || !tmp || !dst || !out)
  {
    free(src); free(tmp); free(dst); px_image_free(out);
    return NULL;
  }
  for (size_t i = 0; i < (size_t)w * h * ch; i ++)
    src[i] = im->pixels[i];

  // horizontal: for each row and channel
  for (int y = 0; y < h; y ++)
    for (int c = 0; c < ch; c ++)
      px_scale_axis(src + (size_t)y * w * ch + c, w, ch, tmp + (size_t)y * width * ch + c, width, ch, 1, 0, 0);
  // vertical: for each column and channel
  for (int x = 0; x < width; x ++)
    for (int c = 0; c < ch; c ++)
      px_scale_axis(tmp + (size_t)x * ch + c, h, width * ch, dst + (size_t)x * ch + c, height, width * ch, 1, 0, 0);

  for (size_t i = 0; i < (size_t)width * height * ch; i ++)
  {
    float v = dst[i] + 0.5f;
    out->pixels[i] = (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v);
  }
  free(src); free(tmp); free(dst);
  return out;
}


px_image_t *
px_image_stack(px_image_t **pages, int count, int gap)
{
  int width = 0, height = 0, ch = pages[0]->channels;

  for (int i = 0; i < count; i ++)
  {
    if (pages[i]->width > width)
      width = pages[i]->width;
    height += pages[i]->height + (i ? gap : 0);
  }

  px_image_t *out = px_image_new(width, height, ch);
  if (!out)
    return NULL;

  int y = 0;
  for (int i = 0; i < count; i ++)
  {
    for (int r = 0; r < pages[i]->height; r ++)
      memcpy(out->pixels + ((size_t)(y + r) * width) * ch,
             pages[i]->pixels + (size_t)r * pages[i]->width * ch, (size_t)pages[i]->width * ch);
    y += pages[i]->height + gap;
  }
  return out;
}


// Floyd-Steinberg on one channel, returns 1 = ink (dark) per pixel.
static unsigned char *
px_dither(const px_image_t *im, int channel)
{
  int w = im->width, h = im->height;
  unsigned char *out = calloc((size_t)w * h, 1);
  float *cur = calloc((size_t)w + 2, sizeof(float)), *nxt = calloc((size_t)w + 2, sizeof(float));

  if (!out || !cur || !nxt)
  {
    free(out); free(cur); free(nxt);
    return NULL;
  }
  for (int y = 0; y < h; y ++)
  {
    for (int x = 0; x < w; x ++)
    {
      float v = im->pixels[((size_t)y * w + x) * im->channels + channel] + cur[x + 1];
      float q = v < 128.0f ? 0.0f : 255.0f;
      float e = v - q;

      out[(size_t)y * w + x] = q == 0.0f;
      cur[x + 2] += e * 7.0f / 16.0f;
      nxt[x]     += e * 3.0f / 16.0f;
      nxt[x + 1] += e * 5.0f / 16.0f;
      nxt[x + 2] += e * 1.0f / 16.0f;
    }
    float *t = cur; cur = nxt; nxt = t;
    memset(nxt, 0, sizeof(float) * ((size_t)w + 2));
  }
  free(cur); free(nxt);
  return out;
}


static px_swaths_t *
px_swaths_new(int capacity, size_t size, bool color)
{
  px_swaths_t *sw = calloc(1, sizeof(px_swaths_t));

  sw->size  = size;
  sw->color = color;
  sw->data  = calloc((size_t)capacity + 2, sizeof(unsigned char *));
  return sw;
}


void
px_swaths_free(px_swaths_t *sw)
{
  if (!sw)
    return;
  for (int i = 0; i < sw->count; i ++)
    free(sw->data[i]);
  free(sw->data);
  free(sw);
}


static void
px_drop_trailing_blank(px_swaths_t *sw)
{
  unsigned char *blank = malloc(sw->size);

  if (sw->color)
    px_blank_color(blank);
  else
    px_blank_mono(blank);
  while (sw->count > 1 && !memcmp(sw->data[sw->count - 1], blank, sw->size))
    free(sw->data[-- sw->count]);
  free(blank);
}


px_swaths_t *
px_image_to_mono(const px_image_t *im, double dpi, double width_mm)
{
  int cols = width_mm > 0 ? (int)lround(width_mm / 25.4 * PX_HDPI) : PX_NCOL;

  (void)dpi;
  if (cols > PX_NCOL) cols = PX_NCOL;
  if (cols < 1) cols = 1;
  int nrows = (int)lround((double)im->height * cols / im->width * PX_VDPI_MONO / PX_HDPI);
  if (nrows < 1) nrows = 1;

  px_image_t *gray = im->channels == 1 ? NULL : px_image_convert(im, 1);
  px_image_t *sc = px_image_scale(gray ? gray : im, cols, nrows);
  px_image_free(gray);
  if (!sc)
    return NULL;
  unsigned char *ink = px_dither(sc, 0);
  px_image_free(sc);
  if (!ink)
    return NULL;

  int nsw = (nrows + PX_ROWS - 1) / PX_ROWS;
  px_swaths_t *sw = px_swaths_new(nsw, PX_MONO_SIZE, false);
  unsigned char *rows = malloc(PX_ROWS * PX_NCOL);

  for (int s = 0; s < nsw; s ++)
  {
    bool flip = (s % 2 == 0);           // bidirectional: even swaths are mirrored
    memset(rows, 0, PX_ROWS * PX_NCOL);
    for (int r = 0; r < PX_ROWS; r ++)
    {
      int y = s * PX_ROWS + r;
      if (y >= nrows)
        break;
      for (int x = 0; x < cols; x ++)
        if (ink[(size_t)y * cols + x])
          rows[r * PX_NCOL + (flip ? PX_NCOL - 1 - x : x)] = 1;
    }
    sw->data[sw->count] = malloc(PX_MONO_SIZE);
    px_encode_mono(rows, sw->data[sw->count ++]);
  }
  free(rows);
  free(ink);
  px_drop_trailing_blank(sw);
  return sw;
}


px_swaths_t *
px_image_to_color(const px_image_t *im, double dpi, double width_mm)
{
  int cols = width_mm > 0 ? (int)lround(width_mm / 25.4 * PX_HDPI) : PX_CWIDTH;

  (void)dpi;
  if (cols > PX_CWIDTH) cols = PX_CWIDTH;
  if (cols < 1) cols = 1;
  int nrows = (int)lround((double)im->height * cols / im->width * PX_VDPI_COLOR / PX_HDPI);
  if (nrows < 1) nrows = 1;

  px_image_t *rgb = im->channels == 3 ? NULL : px_image_convert(im, 3);
  px_image_t *sc = px_image_scale(rgb ? rgb : im, cols, nrows);
  px_image_free(rgb);
  if (!sc)
    return NULL;

  // Y from blue, M from green, C from red (bits 0, 1, 2)
  unsigned char *ink[3] = { px_dither(sc, 2), px_dither(sc, 1), px_dither(sc, 0) };
  px_image_free(sc);

  int nsw = (nrows + PX_CROWS - 1) / PX_CROWS;
  px_swaths_t *sw = px_swaths_new(nsw + 1, PX_COLOR_SIZE, true);
  unsigned char *planes = malloc(3 * PX_CROWS * PX_CNCOL);
  static const int off[3] = { 0, 7, 14 };

  sw->data[sw->count] = malloc(PX_COLOR_SIZE);         // blank lead swath, like the app
  px_blank_color(sw->data[sw->count ++]);

  for (int s = 0; s < nsw; s ++)
  {
    memset(planes, 0, 3 * PX_CROWS * PX_CNCOL);
    for (int b = 0; b < 3; b ++)
      for (int r = 0; r < PX_CROWS; r ++)
      {
        int y = s * PX_CROWS + r;
        if (y >= nrows)
          break;
        unsigned char *dst = planes + ((size_t)b * PX_CROWS + r) * PX_CNCOL + PX_CLEAD + off[b];
        memcpy(dst, ink[b] + (size_t)y * cols, cols);
      }
    sw->data[sw->count] = malloc(PX_COLOR_SIZE);
    px_encode_color(planes, (s + 1) % 2 == 1, sw->data[sw->count ++]);
  }
  free(planes);
  for (int b = 0; b < 3; b ++)
    free(ink[b]);
  px_drop_trailing_blank(sw);
  return sw;
}


px_swaths_t *
px_image_to_kit(const px_image_t *im, double width_mm, int step)
{
  int cols = width_mm > 0 ? (int)lround(width_mm / 25.4 * PX_KIT_HDPI) : PX_NCOL;

  if (cols > PX_NCOL) cols = PX_NCOL;
  if (cols < 1) cols = 1;
  if (step < 1) step = 84;
  int nrows = (int)lround((double)im->height * cols / im->width * PX_KIT_VDPI / PX_KIT_HDPI);
  if (nrows < 1) nrows = 1;

  px_image_t *gray = im->channels == 1 ? NULL : px_image_convert(im, 1);
  px_image_t *sc = px_image_scale(gray ? gray : im, cols, nrows);
  px_image_free(gray);
  if (!sc)
    return NULL;
  unsigned char *ink = px_dither(sc, 0);
  px_image_free(sc);
  if (!ink)
    return NULL;

  int nsw = (nrows - 1) / step + 1;
  px_swaths_t *sw = px_swaths_new(nsw, PX_MONO_SIZE, false);
  unsigned char *rows = malloc(PX_ROWS * PX_NCOL);

  for (int s = 0; s < nsw; s ++)        // swath s holds raster rows s*step .. s*step+167
  {
    bool flip = (s % 2 == 0);
    memset(rows, 0, PX_ROWS * PX_NCOL);
    for (int r = 0; r < PX_ROWS; r ++)
    {
      int y = s * step + r;
      if (y >= nrows)
        break;
      for (int x = 0; x < cols; x ++)
        if (ink[(size_t)y * cols + x])
          rows[r * PX_NCOL + (flip ? PX_NCOL - 1 - x : x)] = 1;
    }
    sw->data[sw->count] = malloc(PX_MONO_SIZE);
    px_encode_mono(rows, sw->data[sw->count ++]);
  }
  free(rows);
  free(ink);
  return sw;
}


// ======================================================================= protocol

static double
px_now(void)
{
  struct timespec ts;
  timespec_get(&ts, TIME_UTC);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}


int
px_connect(const char *host, int port, double timeout)
{
  struct addrinfo hints, *res = NULL;
  char portstr[16];
  int fd = -1;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  snprintf(portstr, sizeof(portstr), "%d", port);
  if (getaddrinfo(host, portstr, &hints, &res) || !res)
    return -1;

  fd = (int)socket(res->ai_family, res->ai_socktype, 0);
  if (fd < 0)
  {
    freeaddrinfo(res);
    return -1;
  }

#ifndef _WIN32
  int fl = fcntl(fd, F_GETFL);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#else
  u_long nb = 1;
  ioctlsocket(fd, FIONBIO, &nb);
#endif
  int r = connect(fd, res->ai_addr, (int)res->ai_addrlen);
  freeaddrinfo(res);
  if (r < 0)
  {
    struct pollfd p = { fd, POLLOUT, 0 };
    int err = 0;
    socklen_t len = sizeof(err);

    if (poll(&p, 1, (int)(timeout * 1000)) != 1 ||
        getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&err, &len) || err)
    {
      px_close(fd);
      return -1;
    }
  }
#ifndef _WIN32
  fcntl(fd, F_SETFL, fl);
#else
  nb = 0;
  ioctlsocket(fd, FIONBIO, &nb);
#endif
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
  return fd;
}


static bool
px_send(int fd, const void *data, size_t len)
{
  const unsigned char *p = data;

  while (len > 0)
  {
    ssize_t n = send(fd, (const char *)p, (int)len, 0);
    if (n <= 0)
      return false;
    p += n;
    len -= (size_t)n;
  }
  return true;
}


static bool
px_cmd(int fd, unsigned char code, const unsigned char *extra, size_t elen)
{
  unsigned char b[32];

  memcpy(b, HDR, 3);
  b[3] = code;
  if (elen)
    memcpy(b + 4, extra, elen);
  return px_send(fd, b, 4 + elen);
}


// Pop one complete frame (bytes after the header) from the buffer.
static int
px_pop_frame(px_conn_t *c, unsigned char *frame, size_t *flen)
{
  size_t i;

  for (i = 0; i + 3 <= c->len; i ++)
    if (!memcmp(c->buf + i, HDR, 3))
      break;
  if (i + 3 > c->len)
  {
    if (c->len > 2)                    // keep a possible partial header
    {
      memmove(c->buf, c->buf + c->len - 2, 2);
      c->len = 2;
    }
    return 0;
  }

  size_t start = i + 3, end = c->len;
  for (size_t j = start; j + 3 <= c->len; j ++)
    if (!memcmp(c->buf + j, HDR, 3))
    {
      end = j;
      break;
    }

  size_t blen = end - start;
  if (end == c->len)                    // last frame: check that it's complete
  {
    if (blen < 1)
      return 0;
    unsigned char code = c->buf[start];
    if (code == 0x51 && c->buf[end - 1] != 0)
      return 0;
    if (code == 0x5e && blen < 9)
      return 0;
    if ((code == 0x4a || code == 0x54 || code == 0x14 || code == 0x18) && blen < 2)
      return 0;
  }
  if (blen > 255)
    blen = 255;
  memcpy(frame, c->buf + start, blen);
  *flen = blen;
  memmove(c->buf, c->buf + end, c->len - end);
  c->len -= end;
  return 1;
}


// Wait for a frame starting with `code`; send heartbeats while waiting if hb is set.
static bool
px_wait(px_conn_t *c, unsigned char code, double timeout, bool hb, unsigned char *frame, size_t *flen)
{
  double end = px_now() + timeout;
  unsigned char f[256];
  size_t fl;

  for (;;)
  {
    while (px_pop_frame(c, f, &fl))
    {
      if (f[0] == code && code != 0x51)
      {
        if (frame) { memcpy(frame, f, fl); *flen = fl; }
        return true;
      }
      if (f[0] == 0x51 && code == 0x51)
      {
        if (frame) { memcpy(frame, f, fl); *flen = fl; }
        return true;
      }
    }

    double now = px_now();
    if (now >= end)
      return false;
    if (hb && now - c->last_hb >= 1.5)
    {
      if (!px_cmd(c->fd, 0x51, NULL, 0))
        return false;
      c->last_hb = now;
    }

    struct pollfd p = { c->fd, POLLIN, 0 };
    double wait = fmin(end - now, 0.5);
    int r = poll(&p, 1, (int)(wait * 1000) + 1);
    if (r < 0)
      return false;
    if (r == 1)
    {
      if (c->len >= sizeof(c->buf) - 256)
        c->len = 0;
      ssize_t n = recv(c->fd, (char *)c->buf + c->len, (int)(sizeof(c->buf) - c->len), 0);
      if (n <= 0)
        return false;
      c->len += (size_t)n;
    }
  }
}


bool
px_hello(int fd, char *name, size_t namesize, double timeout)
{
  px_conn_t c = { fd, { 0 }, 0, 0 };
  unsigned char f[256];
  size_t fl = 0;

  if (!px_cmd(fd, 0x51, NULL, 0) || !px_wait(&c, 0x51, timeout, false, f, &fl))
    return false;
  if (name && namesize)
  {
    size_t n = fl > 1 ? fl - 1 : 0;
    if (n >= namesize)
      n = namesize - 1;
    memcpy(name, f + 1, n);
    name[n] = '\0';
    char *z = memchr(name, 0, n + 1);
    if (z) *z = '\0';
  }
  return true;
}


static void
px_logf(px_log_cb_t cb, void *ctx, const char *fmt, ...)
{
  char msg[256];
  va_list ap;

  if (!cb)
    return;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  cb(ctx, msg);
}


bool
px_print(int fd, px_swaths_t *sw, int extra, double pass_timeout, px_cancel_cb_t cancel_cb,
         px_log_cb_t log_cb, void *ctx)
{
  px_conn_t c = { fd, { 0 }, 0, px_now() };
  unsigned char *blank = NULL;

  if (sw->count < 1)
    return true;
  bool padded = sw->count == 1;
  int total = sw->count;
  if (padded)                           // a job must end with an A3 swath
  {
    sw->data[1] = malloc(sw->size);
    if (sw->color) px_blank_color(sw->data[1]); else px_blank_mono(sw->data[1]);
    sw->count = 2;
  }

  if (!px_cmd(fd, 0x5a, NULL, 0) || !px_wait(&c, 0x4a, 10, false, NULL, NULL))
  {
    px_logf(log_cb, ctx, "printer did not answer the ready check (5A)");
    return false;
  }

  int last = sw->count - 1;
  unsigned char mode = sw->color ? 0x00 : 0x01;

  for (int n = 0; n < sw->count; n ++)
  {
    const unsigned char *data = sw->data[n];
    bool cancelled = n > 0 && cancel_cb && cancel_cb(ctx);

    if (cancelled)
    {
      blank = malloc(sw->size);
      if (sw->color) px_blank_color(blank); else px_blank_mono(blank);
      data = blank;
    }

    unsigned char flag = n == 0 ? 0xa1 : (n == last || cancelled) ? 0xa3 : 0xa2;
    unsigned char ext[7] = { (unsigned char)(sw->size >> 24), (unsigned char)(sw->size >> 16),
                             (unsigned char)(sw->size >> 8), (unsigned char)sw->size, flag, mode,
                             (unsigned char)extra };

    px_logf(log_cb, ctx, cancelled ? "cancel: sending empty last swath" : "swath %d/%d", n + 1, sw->count);
    if (!px_cmd(fd, 0x54, ext, 7) || !px_wait(&c, 0x54, 10, false, NULL, NULL))
    {
      px_logf(log_cb, ctx, "printer did not accept swath %d", n + 1);
      free(blank);
      return false;
    }
    if (!px_send(fd, data, sw->size) || !px_wait(&c, 0x14, 60, false, NULL, NULL))
    {
      px_logf(log_cb, ctx, "transfer of swath %d failed", n + 1);
      free(blank);
      return false;
    }
    // the empty end-of-job swath needs no sweep and the printer doesn't confirm it
    bool is_pad = (padded && n == last) || cancelled;
    if (!is_pad)
      px_logf(log_cb, ctx, "PASS %d/%d", n + 1, total);   // waiting for the user to sweep
    c.last_hb = px_now();
    if (!px_wait(&c, 0x18, is_pad ? 3.0 : pass_timeout, true, NULL, NULL) && flag != 0xa3)
    {
      px_logf(log_cb, ctx, "no print pass for swath %d within %.0f s", n + 1, pass_timeout);
      free(blank);
      return false;
    }
    if (cancelled)
    {
      free(blank);
      return false;
    }
  }
  return true;
}
