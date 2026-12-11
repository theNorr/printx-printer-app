//
// test-encode.c - unit tests for the Print X encoders and image pipeline.
//
//   tests/test-encode                     run self tests
//   tests/test-encode in.pnm out.pgm      render in.pnm (P5/P6) through the mono pipeline
//                                         and decode the swaths back into a preview
//
#include "printx.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); failures ++; } else printf("ok:   %s\n", msg); } while (0)

static const int ORDER[12] = { 0, 3, 1, 4, 2, 5, 6, 9, 7, 10, 8, 11 };
static const int GBYTE[4] = { 0, 1, 4, 5 };

// decode one mono swath back to PX_ROWS x PX_NCOL (1 = ink)
static void
decode_mono(const unsigned char *sw, unsigned char *rows)
{
  memset(rows, 0, PX_ROWS * PX_NCOL);
  for (int c = 0; c < PX_NCOL; c ++)
    for (int k = 0; k < 14; k ++)
    {
      const unsigned char *b = sw + (1 + c * 14 + (13 - k)) * 9;
      for (int n = 0; n < 12; n ++)
      {
        int j = ORDER[n], g = j / 3, bit = j % 3;
        if (!((b[GBYTE[g]] >> bit) & 1))
          rows[(n * 14 + k) * PX_NCOL + c] = 1;
      }
    }
}

static px_image_t *
read_pnm(const char *path)
{
  FILE *f = fopen(path, "rb");
  char magic[3] = "";
  int w, h, maxv;
  if (!f || fscanf(f, "%2s %d %d %d", magic, &w, &h, &maxv) != 4)
    return NULL;
  fgetc(f);
  int ch = !strcmp(magic, "P6") ? 3 : 1;
  px_image_t *im = px_image_new(w, h, ch);
  if (fread(im->pixels, 1, (size_t)w * h * ch, f) != (size_t)w * h * ch)
  {
    px_image_free(im);
    im = NULL;
  }
  fclose(f);
  return im;
}

int
main(int argc, char *argv[])
{
  if (argc == 3)
  {
    px_image_t *im = read_pnm(argv[1]);
    if (!im) { fprintf(stderr, "cannot read %s\n", argv[1]); return 1; }
    px_image_t *t = px_image_trim(im, 245);
    px_swaths_t *sw = px_image_to_mono(t, 300, 180);
    unsigned char *rows = malloc(PX_ROWS * PX_NCOL);
    FILE *f = fopen(argv[2], "wb");
    fprintf(f, "P5 %d %d 255\n", PX_NCOL, PX_ROWS * sw->count);
    for (int s = 0; s < sw->count; s ++)
    {
      decode_mono(sw->data[s], rows);
      for (int r = 0; r < PX_ROWS; r ++)
        for (int c = 0; c < PX_NCOL; c ++)
        {
          int x = (s % 2 == 0) ? PX_NCOL - 1 - c : c;   // undo bidirectional mirroring
          fputc(rows[r * PX_NCOL + x] ? 0 : 255, f);
        }
    }
    fclose(f);
    printf("%d swaths\n", sw->count);
    return 0;
  }

  // blank and black block constants from app traffic
  unsigned char *out = malloc(PX_MONO_SIZE), *rows = calloc(PX_ROWS * PX_NCOL, 1), *back = malloc(PX_ROWS * PX_NCOL);
  static const unsigned char blank[9] = { 7, 7, 7, 7, 7, 7, 7, 7, 0 };
  static const unsigned char black[9] = { 0, 0, 7, 7, 0, 8, 0x0f, 0x0f, 0x10 };

  px_encode_mono(rows, out);
  CHECK(!memcmp(out, blank, 9) && !memcmp(out + 9 * 1000, blank, 9), "empty swath is all blank blocks");
  memset(rows, 1, PX_ROWS * PX_NCOL);
  px_encode_mono(rows, out);
  CHECK(!memcmp(out + 9, black, 9) && !memcmp(out, blank, 9), "full swath gives the app's black block");

  srand(1);
  for (int i = 0; i < PX_ROWS * PX_NCOL; i ++)
    rows[i] = (rand() % 3) == 0;
  px_encode_mono(rows, out);
  decode_mono(out, back);
  CHECK(!memcmp(rows, back, PX_ROWS * PX_NCOL), "mono encode/decode round trip");

  px_image_t *im = px_image_new(300, 600, 1);
  CHECK(px_image_trim(im, 245) == NULL, "trim of a white page is empty");
  for (int y = 100; y < 200; y ++)
    memset(im->pixels + y * 300 + 50, 0, 100);
  px_image_t *t = px_image_trim(im, 245);
  CHECK(t && t->width == 100 && t->height == 100, "trim finds the content box");
  px_swaths_t *sw = px_image_to_mono(t, 300, 0);
  CHECK(sw && sw->count >= 1 && sw->size == PX_MONO_SIZE, "mono pipeline produces swaths");
  px_swaths_free(sw);
  sw = px_image_to_color(t, 300, 0);
  CHECK(sw && sw->count >= 2 && sw->size == PX_COLOR_SIZE, "color pipeline produces lead + swaths");
  px_swaths_free(sw);

  printf(failures ? "\n%d FAILED\n" : "\nall tests passed\n", failures);
  return failures ? 1 : 0;
}
