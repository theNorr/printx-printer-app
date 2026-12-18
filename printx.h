//
// printx.h - Evebot Print X protocol, swath encoders and image pipeline.
//
// Format and protocol are documented in
// https://github.com/theNorr/printx-liberated (docs/protocol.md, docs/image-format.md).
// The encoders are ports of printx.py and produce byte-identical swaths.
//
// Copyright (c) 2026 Nicklas Jonsson. MIT license.
//

#ifndef PRINTX_H
#  define PRINTX_H
#  include <stddef.h>
#  include <stdbool.h>
#  include <stdint.h>

// ---- mono swath: 21700 blocks of 9 bytes
#  define PX_NCOL      1549            // printable columns
#  define PX_ROWS      168             // nozzle rows (12.5 mm)
#  define PX_BLOCKS    21700
#  define PX_MONO_SIZE (PX_BLOCKS * 9) // 195300 bytes

// ---- color swath: 1564 columns x 14 blocks of 9 bytes
#  define PX_CNCOL     1564
#  define PX_CROWS     98              // nozzle rows per color
#  define PX_CLEAD     16
#  define PX_CWIDTH    1520            // printable columns in color
#  define PX_COLOR_SIZE (PX_CNCOL * 14 * 9) // 197064 bytes

#  define PX_HDPI       214.0          // columns per inch along the sweep
#  define PX_VDPI_MONO  341.4          // nozzle rows per inch, mono
#  define PX_VDPI_COLOR 305.0          // nozzle rows per inch, color
#  define PX_MAX_MM     180.0          // widest sweep we use

// A4 kit (captured from the PrinterX app): rows at the nozzle pitch (1/300"), ~218 columns
// per inch; one paper feed = 168 rows (low density) or half a feed = 84 rows (high).
#  define PX_KIT_HDPI   218.0
#  define PX_KIT_VDPI   300.0

// An 8-bit image, 1 (gray) or 3 (RGB) channels, white = 255.
typedef struct px_image_s
{
  int		width, height, channels;
  unsigned char	*pixels;
} px_image_t;

typedef struct px_swaths_s
{
  int		count;
  size_t	size;                  // bytes per swath
  bool		color;
  unsigned char	**data;
} px_swaths_t;

// encoders (rows/planes: 1 = ink)
void		px_encode_mono(const unsigned char *rows, unsigned char *out);
                                       // rows: PX_ROWS x PX_NCOL bytes
void		px_encode_color(const unsigned char *planes, bool forward, unsigned char *out);
                                       // planes: 3 x PX_CROWS x PX_CNCOL (Y, M, C)
void		px_blank_mono(unsigned char *out);
void		px_blank_color(unsigned char *out);

// image helpers
px_image_t	*px_image_new(int width, int height, int channels);
void		px_image_free(px_image_t *im);
px_image_t	*px_image_convert(const px_image_t *im, int channels);
px_image_t	*px_image_trim(const px_image_t *im, int threshold);   // NULL if blank
px_image_t	*px_image_scale(const px_image_t *im, int width, int height);
px_image_t	*px_image_stack(px_image_t **pages, int count, int gap);

// image -> swaths. width_mm <= 0 means full width.
px_swaths_t	*px_image_to_mono(const px_image_t *im, double dpi, double width_mm);
px_swaths_t	*px_image_to_color(const px_image_t *im, double dpi, double width_mm);
px_swaths_t	*px_image_to_kit(const px_image_t *im, double width_mm, int step);  // step 84 or 168
void		px_swaths_free(px_swaths_t *sw);

// protocol over a connected TCP socket
typedef void	(*px_log_cb_t)(void *ctx, const char *message);
typedef bool	(*px_cancel_cb_t)(void *ctx);

typedef struct px_conn_s
{
  int		fd;
  unsigned char	buf[4096];
  size_t	len;
  double	last_hb;
} px_conn_t;

int		px_connect(const char *host, int port, double timeout);
bool		px_hello(int fd, char *name, size_t namesize, double timeout);
bool		px_print(int fd, px_swaths_t *sw, int extra, double pass_timeout,
		         px_cancel_cb_t cancel_cb, px_log_cb_t log_cb, void *ctx);
                                       // extra: last header byte (A4 kit: 1 = high density)

#endif // !PRINTX_H
