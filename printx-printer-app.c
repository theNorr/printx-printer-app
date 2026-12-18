//
// printx-printer-app.c - PAPPL printer application for the Evebot Print X.
//
// Makes the handheld Print X look like an IPP Everywhere / AirPrint / Mopria printer to
// Windows, macOS, Linux, Android and iOS. PAPPL does IPP, discovery, spooling and the web
// interface; this file is the "driver": it collects the raster pages, trims and stacks
// them, encodes swaths and streams them to the printer while the user sweeps it.
//
// Copyright (c) 2026 Nicklas Jonsson. MIT license.
//

#include "printx.h"
#include "webui.h"
#include <pappl/pappl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#  include <ifaddrs.h>
#  include <net/if.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <poll.h>
#  include <fcntl.h>
#  include <unistd.h>
#  include <sys/socket.h>
#endif

#define VERSION        "0.3.0"
#define PX_PORT        8266
#define PX_DPI         300

static const char *footer_html =
  "Print X Printer App " VERSION " - "
  "<a href=\"https://github.com/theNorr/printx-liberated\">printx-liberated</a>. "
  "Not affiliated with Evebot.";

static pappl_pr_driver_t px_drivers[] =
{
  { "printx", "Evebot Print X", NULL, NULL }
};

// vendor (job/printer default) options
static const char *cartridge_values[] = { "black", "color" };
static const char *margins_values[]   = { "trim", "keep" };
static const char *size_values[]      = { "actual", "fit" };
static const char *mode_values[]      = { "handheld", "a4kit" };
static const char *density_values[]   = { "high", "low" };

typedef struct px_job_s
{
  px_image_t	**pages;
  int		num_pages, alloc_pages;
  px_image_t	*cur;                  // page being received
  int		channels;              // channels of incoming raster
  pappl_job_t	*job;
} px_job_t;

typedef struct px_dev_s
{
  int		fd;
} px_dev_t;


// ======================================================================= device "printx://host[:port]"

static bool
px_dev_open(pappl_device_t *device, const char *device_uri, const char *name)
{
  char scheme[32], userpass[64], host[256], resource[256];
  int port = PX_PORT;

  (void)name;
  if (httpSeparateURI(HTTP_URI_CODING_ALL, device_uri, scheme, sizeof(scheme), userpass,
                      sizeof(userpass), host, sizeof(host), &port, resource, sizeof(resource)) < HTTP_URI_STATUS_OK)
  {
    papplDeviceError(device, "Bad device URI '%s'.", device_uri);
    return false;
  }
  if (port <= 0)
    port = PX_PORT;

  int fd = px_connect(host, port, 5.0);
  if (fd < 0)
  {
    char where[300];
    snprintf(where, sizeof(where), "%s:%d", host, port);
    papplDeviceError(device, "Unable to connect to Print X at %s - is it on and reachable?", where);
    return false;
  }
  px_dev_t *d = calloc(1, sizeof(px_dev_t));
  d->fd = fd;
  papplDeviceSetData(device, d);
  return true;
}


static void
px_dev_close(pappl_device_t *device)
{
  px_dev_t *d = papplDeviceGetData(device);

  if (d)
  {
#ifdef _WIN32
    closesocket(d->fd);
#else
    close(d->fd);
#endif
    free(d);
  }
}


static ssize_t
px_dev_read(pappl_device_t *device, void *buffer, size_t bytes)
{
  px_dev_t *d = papplDeviceGetData(device);
  return d ? recv(d->fd, buffer, bytes, 0) : -1;
}


static ssize_t
px_dev_write(pappl_device_t *device, const void *buffer, size_t bytes)
{
  px_dev_t *d = papplDeviceGetData(device);
  return d ? send(d->fd, buffer, bytes, 0) : -1;
}


static pappl_preason_t
px_dev_status(pappl_device_t *device)
{
  (void)device;
  return PAPPL_PREASON_NONE;
}


static char *
px_dev_id(pappl_device_t *device, char *buffer, size_t bufsize)
{
  (void)device;
  snprintf(buffer, bufsize, "%s", "MFG:Evebot;MDL:Print X;CMD:PRINTX;");
  return buffer;
}


// Probe one host: connect to 8266 and ask for the name (EVEBOT_xxxx).
static bool
px_probe(const char *ip, char *name, size_t namesize)
{
  int fd = px_connect(ip, PX_PORT, 0.6);
  bool ok = false;

  if (fd < 0)
    return false;
  if (px_hello(fd, name, namesize, 1.0) && !strncmp(name, "EVEBOT", 6))
    ok = true;
#ifdef _WIN32
  closesocket(fd);
#else
  close(fd);
#endif
  return ok;
}


// List printers: the printer's own AP address plus a scan of the local /24 networks.
static bool
px_dev_list(pappl_device_cb_t cb, void *data, pappl_deverror_cb_t err_cb, void *err_data)
{
  char name[64], uri[128], info[160];
  bool ret = false;

  (void)err_cb; (void)err_data;

  const char *env = getenv("PRINTX_HOSTS");     // comma-separated list to probe first
  if (env && *env)
  {
    char *list = strdup(env), *save = NULL;
    for (char *h = strtok_r(list, ", ", &save); h && !ret; h = strtok_r(NULL, ", ", &save))
      if (px_probe(h, name, sizeof(name)))
      {
        snprintf(uri, sizeof(uri), "printx://%s", h);
        snprintf(info, sizeof(info), "Evebot Print X (%s at %s)", name, h);
        ret = cb(info, uri, "MFG:Evebot;MDL:Print X;CMD:PRINTX;", data);
      }
    free(list);
    if (ret)
      return true;
  }

#ifndef _WIN32
  struct ifaddrs *ifa = NULL;
  if (getifaddrs(&ifa))
    return false;

  enum { MAXH = 1024 };
  struct { struct sockaddr_in sa; int fd; } *hosts = calloc(MAXH, sizeof(*hosts));
  int nh = 0;

  // always try the printer's own access point
  hosts[nh].sa.sin_family = AF_INET;
  inet_pton(AF_INET, "192.168.4.1", &hosts[nh].sa.sin_addr);
  nh ++;

  for (struct ifaddrs *i = ifa; i; i = i->ifa_next)
  {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask || (i->ifa_flags & IFF_LOOPBACK))
      continue;
    uint32_t addr = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
    uint32_t mask = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
    if (mask < 0xffffff00u)            // scan at most a /24 around our own address
      mask = 0xffffff00u;
    uint32_t net = addr & mask, bcast = net | ~mask;
    for (uint32_t a = net + 1; a < bcast && nh < MAXH; a ++)
    {
      if (a == addr)
        continue;
      hosts[nh].sa.sin_family = AF_INET;
      hosts[nh].sa.sin_addr.s_addr = htonl(a);
      nh ++;
    }
  }
  freeifaddrs(ifa);

  // non-blocking connects to everybody at once
  struct pollfd *p = calloc((size_t)nh, sizeof(struct pollfd));
  for (int k = 0; k < nh; k ++)
  {
    hosts[k].sa.sin_port = htons(PX_PORT);
    hosts[k].fd = socket(AF_INET, SOCK_STREAM, 0);
    if (hosts[k].fd < 0)
      continue;
    fcntl(hosts[k].fd, F_SETFL, O_NONBLOCK);
    connect(hosts[k].fd, (struct sockaddr *)&hosts[k].sa, sizeof(hosts[k].sa));
    p[k].fd = hosts[k].fd;
    p[k].events = POLLOUT;
  }
  poll(p, (nfds_t)nh, 1500);
  for (int k = 0; k < nh && !ret; k ++)
  {
    int err = 1;
    socklen_t len = sizeof(err);

    if (hosts[k].fd >= 0 && (p[k].revents & POLLOUT) &&
        !getsockopt(hosts[k].fd, SOL_SOCKET, SO_ERROR, &err, &len) && !err)
    {
      char ip[INET_ADDRSTRLEN];
      inet_ntop(AF_INET, &hosts[k].sa.sin_addr, ip, sizeof(ip));
      if (px_probe(ip, name, sizeof(name)))
      {
        snprintf(uri, sizeof(uri), "printx://%s", ip);
        snprintf(info, sizeof(info), "Evebot Print X (%s at %s)", name, ip);
        ret = cb(info, uri, "MFG:Evebot;MDL:Print X;CMD:PRINTX;", data);
      }
    }
  }
  for (int k = 0; k < nh; k ++)
    if (hosts[k].fd >= 0)
      close(hosts[k].fd);
  free(p);
  free(hosts);
#endif
  return ret;
}


// ======================================================================= driver

// Value of a vendor option: from the job, else the printer's xxx-default, else def.
static const char *
px_vendor(pappl_job_t *job, pappl_pr_options_t *options, const char *name, char *buf, size_t bufsize, const char *def)
{
  const char *v = cupsGetOption(name, options->num_vendor, options->vendor);

  if (v)
    return v;

  char dname[128];
  ipp_t *attrs = papplPrinterGetDriverAttributes(papplJobGetPrinter(job));
  ipp_attribute_t *attr;

  snprintf(dname, sizeof(dname), "%s-default", name);
  if (attrs && (attr = ippFindAttribute(attrs, dname, IPP_TAG_ZERO)) != NULL && ippGetString(attr, 0, NULL))
  {
    snprintf(buf, bufsize, "%s", ippGetString(attr, 0, NULL));
    v = buf;
  }
  ippDelete(attrs);
  return v ? v : def;
}


static void
px_job_free(px_job_t *pj)
{
  if (!pj)
    return;
  for (int i = 0; i < pj->num_pages; i ++)
    px_image_free(pj->pages[i]);
  free(pj->pages);
  px_image_free(pj->cur);
  free(pj);
}


static bool
px_rstartjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  (void)options; (void)device;
  px_job_t *pj = calloc(1, sizeof(px_job_t));
  pj->job = job;
  papplJobSetData(job, pj);
  return true;
}


static bool
px_rstartpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  px_job_t *pj = papplJobGetData(job);
  (void)device; (void)page;

  pj->channels = options->header.cupsBitsPerPixel == 24 ? 3 : 1;
  if (options->header.cupsBitsPerColor != 8)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Unsupported raster bit depth.");
    return false;
  }
  pj->cur = px_image_new((int)options->header.cupsWidth, (int)options->header.cupsHeight, pj->channels);
  return pj->cur != NULL;
}


static bool
px_rwriteline(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned y, const unsigned char *line)
{
  px_job_t *pj = papplJobGetData(job);
  (void)device;

  if (y < (unsigned)pj->cur->height)
    memcpy(pj->cur->pixels + (size_t)y * pj->cur->width * pj->channels, line,
           (size_t)pj->cur->width * pj->channels < options->header.cupsBytesPerLine
             ? (size_t)pj->cur->width * pj->channels : options->header.cupsBytesPerLine);
  return true;
}


static bool
px_rendpage(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device, unsigned page)
{
  px_job_t *pj = papplJobGetData(job);
  px_image_t *im = pj->cur;
  (void)device; (void)page;

  pj->cur = NULL;
  char vbuf[64];
  if (!strcmp(px_vendor(job, options, "printx-margins", vbuf, sizeof(vbuf), "trim"), "trim"))
  {
    px_image_t *t = px_image_trim(im, 245);
    px_image_free(im);
    if (!t)
      return true;                     // empty page
    im = t;
  }
  if (pj->num_pages == pj->alloc_pages)
  {
    pj->alloc_pages = pj->alloc_pages ? pj->alloc_pages * 2 : 4;
    pj->pages = realloc(pj->pages, sizeof(px_image_t *) * (size_t)pj->alloc_pages);
  }
  pj->pages[pj->num_pages ++] = im;
  return true;
}


static void
px_job_log(void *ctx, const char *msg)
{
  px_job_t *pj = ctx;

  if (!strncmp(msg, "PASS ", 5))
  {
    int pass = 0, total = 0;
    sscanf(msg + 5, "%d/%d", &pass, &total);
    px_ui_progress(papplJobGetID(pj->job), pass, total);
    papplJobSetMessage(pj->job, "Sweep the printer over the paper: pass %s", msg + 5);
  }
  else
    papplLogJob(pj->job, PAPPL_LOGLEVEL_INFO, "%s", msg);
}


static bool
px_job_cancelled(void *ctx)
{
  return papplJobIsCanceled(((px_job_t *)ctx)->job);
}


static bool
px_rendjob(pappl_job_t *job, pappl_pr_options_t *options, pappl_device_t *device)
{
  px_job_t *pj = papplJobGetData(job);
  px_dev_t *d = papplDeviceGetData(device);
  bool ok = true;

  if (!pj->num_pages)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_INFO, "Nothing to print (empty pages).");
    goto done;
  }

  char vbuf[64];
  bool color = !strcmp(px_vendor(job, options, "printx-cartridge", vbuf, sizeof(vbuf), "black"), "color");
  bool fit   = !strcmp(px_vendor(job, options, "printx-size", vbuf, sizeof(vbuf), "actual"), "fit");
  bool kit   = !strcmp(px_vendor(job, options, "printx-mode", vbuf, sizeof(vbuf), "handheld"), "a4kit");
  bool high  = !strcmp(px_vendor(job, options, "printx-density", vbuf, sizeof(vbuf), "high"), "high");
  if (kit)
    color = false;                     // the A4 kit prints mono only (colour format not captured yet)
  int dpi    = options->header.HWResolution[0] ? (int)options->header.HWResolution[0] : PX_DPI;

  // same channel count for all pages, then one long strip
  int ch = color ? 3 : 1;
  for (int i = 0; i < pj->num_pages; i ++)
    if (pj->pages[i]->channels != ch)
    {
      px_image_t *c = px_image_convert(pj->pages[i], ch);
      px_image_free(pj->pages[i]);
      pj->pages[i] = c;
    }
  px_image_t *strip = px_image_stack(pj->pages, pj->num_pages, (int)lround(5.0 / 25.4 * dpi));
  double width_mm = strip->width * 25.4 / dpi;

  if (fit || width_mm > PX_MAX_MM)
    width_mm = PX_MAX_MM;

  px_swaths_t *sw = kit ? px_image_to_kit(strip, width_mm, high ? 84 : 168)
                   : color ? px_image_to_color(strip, dpi, width_mm) : px_image_to_mono(strip, dpi, width_mm);
  px_image_free(strip);
  if (!sw)
  {
    papplLogJob(job, PAPPL_LOGLEVEL_ERROR, "Out of memory while encoding.");
    ok = false;
    goto done;
  }

  char msg[256];                       // format ourselves: PAPPL's logger is picky about %d
  snprintf(msg, sizeof(msg), "%d page(s), %.0f mm wide, %s, %s -> %d swaths.",
           pj->num_pages, width_mm, color ? "color" : "black",
           kit ? (high ? "A4 kit high density" : "A4 kit low density") : "by hand", sw->count);
  papplLogJob(job, PAPPL_LOGLEVEL_INFO, "%s", msg);
  snprintf(msg, sizeof(msg), kit ? "A4 kit: printing %d strips" : "Hold the Print X on the paper and sweep: %d passes",
           sw->count);
  papplJobSetMessage(job, "%s", msg);

  double pass_timeout = 300.0;
  const char *pt = getenv("PRINTX_PASS_TIMEOUT");
  if (pt && atof(pt) > 0)
    pass_timeout = atof(pt);

  px_ui_progress(papplJobGetID(job), 1, sw->count);  // total corrected by the first PASS message
  ok = px_print(d->fd, sw, kit && high ? 1 : 0, pass_timeout, px_job_cancelled, px_job_log, pj);
  px_ui_progress(0, 0, 0);
  if (!ok && papplJobIsCanceled(job))
    ok = true;                         // cancelled cleanly, not an error
  px_swaths_free(sw);

done:
  px_job_free(pj);
  papplJobSetData(job, NULL);
  return ok;
}


static void
px_identify(pappl_printer_t *printer, pappl_identify_actions_t actions, const char *message)
{
  (void)actions; (void)message;
  papplLog(papplPrinterGetSystem(printer), PAPPL_LOGLEVEL_INFO,
           "Identify-Printer: the Print X has no light or sound to show.");
}


static bool
px_status(pappl_printer_t *printer)
{
  (void)printer;
  return true;
}



// Colour capabilities follow the installed cartridge, so phones and PCs only offer colour
// when a tri-color cartridge is in.
static void
px_set_color_caps(pappl_pr_driver_data_t *data, bool color)
{
  data->color_supported = color ? PAPPL_COLOR_MODE_AUTO | PAPPL_COLOR_MODE_COLOR | PAPPL_COLOR_MODE_MONOCHROME
                                : PAPPL_COLOR_MODE_AUTO | PAPPL_COLOR_MODE_MONOCHROME;
  data->color_default   = color ? PAPPL_COLOR_MODE_AUTO : PAPPL_COLOR_MODE_MONOCHROME;
  data->raster_types    = color ? PAPPL_PWG_RASTER_TYPE_SGRAY_8 | PAPPL_PWG_RASTER_TYPE_SRGB_8
                                : PAPPL_PWG_RASTER_TYPE_SGRAY_8;
  data->ppm_color       = color ? 1 : 0;
}


// Driver attributes: our vendor options plus IPP Everywhere attributes that older PAPPL
// versions don't provide.
static void
px_build_attrs(ipp_t **attrs, const char *cartridge, const char *margins, const char *size,
               const char *mode, const char *density)
{
  static const char *overrides[] = { "document-number", "pages" };
  static const char *intents[] = { "auto", "perceptual" };
  static const char supply[] = "index=1;class=supplyThatIsConsumed;type=inkCartridge;unit=percent;"
                               "maxcapacity=100;level=-2;colorantname=unknown;";

  if (!*attrs)
    *attrs = ippNew();
  ippAddBoolean(*attrs, IPP_TAG_PRINTER, "preferred-attributes-supported", 0);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "overrides-supported", 2, NULL, overrides);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "print-rendering-intent-supported", 2, NULL, intents);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "print-rendering-intent-default", NULL, "auto");
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "pwg-raster-document-sheet-back", NULL, "normal");
  ippAddOctetString(*attrs, IPP_TAG_PRINTER, "printer-supply", supply, (int)strlen(supply));
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_TEXT, "printer-supply-description", NULL,
               "HP 302 / 803 / 63 ink cartridge");

  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-cartridge-supported", 2, NULL, cartridge_values);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-cartridge-default", NULL, cartridge);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-margins-supported", 2, NULL, margins_values);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-margins-default", NULL, margins);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-size-supported", 2, NULL, size_values);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-size-default", NULL, size);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-mode-supported", 2, NULL, mode_values);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-mode-default", NULL, mode);
  ippAddStrings(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-density-supported", 2, NULL, density_values);
  ippAddString(*attrs, IPP_TAG_PRINTER, IPP_TAG_KEYWORD, "printx-density-default", NULL, density);
}


static const char *
px_attr_default(ipp_t *attrs, const char *name, const char *def)
{
  char dname[128];
  ipp_attribute_t *a;

  snprintf(dname, sizeof(dname), "printx-%s-default", name);
  if (attrs && (a = ippFindAttribute(attrs, dname, IPP_TAG_ZERO)) != NULL && ippGetString(a, 0, NULL))
    return ippGetString(a, 0, NULL);
  return def;
}


// Change one printer setting (cartridge, margins or size) and save it.
bool
px_set_printer_option(pappl_printer_t *printer, const char *key, const char *value)
{
  pappl_pr_driver_data_t data;
  ipp_t *old = papplPrinterGetDriverAttributes(printer);
  char cart[32], marg[32], size[32], mode[32], dens[32];

  snprintf(cart, sizeof(cart), "%s", px_attr_default(old, "cartridge", "black"));
  snprintf(marg, sizeof(marg), "%s", px_attr_default(old, "margins", "trim"));
  snprintf(size, sizeof(size), "%s", px_attr_default(old, "size", "actual"));
  snprintf(mode, sizeof(mode), "%s", px_attr_default(old, "mode", "handheld"));
  snprintf(dens, sizeof(dens), "%s", px_attr_default(old, "density", "high"));
  ippDelete(old);

  if (!strcmp(key, "cartridge"))
    snprintf(cart, sizeof(cart), "%s", value);
  else if (!strcmp(key, "margins"))
    snprintf(marg, sizeof(marg), "%s", value);
  else if (!strcmp(key, "size"))
    snprintf(size, sizeof(size), "%s", value);
  else if (!strcmp(key, "mode"))
    snprintf(mode, sizeof(mode), "%s", value);
  else if (!strcmp(key, "density"))
    snprintf(dens, sizeof(dens), "%s", value);
  else
    return false;

  papplPrinterGetDriverData(printer, &data);
  // colour only with a tri-color cartridge, and not in the A4 kit (mono only for now)
  px_set_color_caps(&data, !strcmp(cart, "color") && strcmp(mode, "a4kit"));

  ipp_t *attrs = NULL;
  px_build_attrs(&attrs, cart, marg, size, mode, dens);
  bool ok = papplPrinterSetDriverData(printer, &data, attrs);
  ippDelete(attrs);

  cups_option_t *vendor = NULL;
  int nv = 0;
  nv = cupsAddOption("printx-cartridge", cart, nv, &vendor);
  nv = cupsAddOption("printx-margins", marg, nv, &vendor);
  nv = cupsAddOption("printx-size", size, nv, &vendor);
  nv = cupsAddOption("printx-mode", mode, nv, &vendor);
  nv = cupsAddOption("printx-density", dens, nv, &vendor);
  ok = papplPrinterSetDriverDefaults(printer, &data, nv, vendor) && ok;
  cupsFreeOptions(nv, vendor);
  return ok;
}


static void
px_sync_printer(pappl_printer_t *printer, void *data)
{
  (void)data;
  ipp_t *attrs = papplPrinterGetDriverAttributes(printer);
  char cart[32];

  snprintf(cart, sizeof(cart), "%s", px_attr_default(attrs, "cartridge", "black"));
  ippDelete(attrs);
  px_set_printer_option(printer, "cartridge", cart);
}


static bool
px_driver_cb(pappl_system_t *system, const char *driver_name, const char *device_uri,
             const char *device_id, pappl_pr_driver_data_t *data, ipp_t **attrs, void *cbdata)
{
  (void)system; (void)device_uri; (void)device_id; (void)cbdata;

  if (strcmp(driver_name, "printx"))
    return false;

  data->identify_cb   = px_identify;
  data->rendjob_cb    = px_rendjob;
  data->rendpage_cb   = px_rendpage;
  data->rstartjob_cb  = px_rstartjob;
  data->rstartpage_cb = px_rstartpage;
  data->rwriteline_cb = px_rwriteline;
  data->status_cb     = px_status;
  data->format        = NULL;           // no raw format: everything goes through raster

  snprintf(data->make_and_model, sizeof(data->make_and_model), "%s", "Evebot Print X");
  data->ppm       = 1;
  data->ppm_color = 1;
  data->kind      = PAPPL_KIND_DOCUMENT | PAPPL_KIND_PHOTO | PAPPL_KIND_LABEL;

  data->content_default = PAPPL_CONTENT_AUTO;
  data->quality_default = IPP_QUALITY_NORMAL;
  data->scaling_default = PAPPL_SCALING_AUTO;
  data->sides_supported = PAPPL_SIDES_ONE_SIDED;
  data->sides_default   = PAPPL_SIDES_ONE_SIDED;
  data->orient_default  = IPP_ORIENT_PORTRAIT;
  data->output_face_up  = true;

  data->num_resolution  = 1;
  data->x_resolution[0] = data->y_resolution[0] = PX_DPI;
  data->x_default = data->y_default = PX_DPI;

  data->borderless = true;
  data->left_right = 0;
  data->bottom_top = 0;

  data->num_media = 5;
  data->media[0]  = "iso_a4_210x297mm";
  data->media[1]  = "na_letter_8.5x11in";
  data->media[2]  = "iso_a5_148x210mm";
  data->media[3]  = "iso_a6_105x148mm";
  data->media[4]  = "om_printx-strip_180x297mm";

  data->num_source = 1;
  data->source[0]  = "main";
  data->num_type   = 3;
  data->type[0]    = "stationery";
  data->type[1]    = "labels";
  data->type[2]    = "photographic";

  snprintf(data->media_default.size_name, sizeof(data->media_default.size_name), "%s", "iso_a4_210x297mm");
  data->media_default.size_width  = 21000;
  data->media_default.size_length = 29700;
  snprintf(data->media_default.source, sizeof(data->media_default.source), "%s", "main");
  snprintf(data->media_default.type, sizeof(data->media_default.type), "%s", "stationery");
  data->media_ready[0] = data->media_default;

  data->identify_supported = PAPPL_IDENTIFY_ACTIONS_DISPLAY;
  data->identify_default   = PAPPL_IDENTIFY_ACTIONS_DISPLAY;

  // vendor options, editable as printer defaults in the web interface
  data->num_vendor = 5;
  data->vendor[0]  = "printx-cartridge";
  data->vendor[1]  = "printx-margins";
  data->vendor[2]  = "printx-size";
  data->vendor[3]  = "printx-mode";
  data->vendor[4]  = "printx-density";

  if (!*attrs)
    *attrs = ippNew();
  px_set_color_caps(data, false);
  px_build_attrs(attrs, "black", "trim", "actual", "handheld", "high");
  return true;
}


static const char *
px_autoadd(const char *device_info, const char *device_uri, const char *device_id, void *data)
{
  (void)device_info; (void)data;
  if ((device_uri && !strncmp(device_uri, "printx://", 9)) || (device_id && strstr(device_id, "MFG:Evebot;")))
    return "printx";
  return NULL;
}


// ======================================================================= system

static pappl_system_t *
px_system_cb(int num_options, cups_option_t *options, void *data)
{
  pappl_soptions_t soptions = PAPPL_SOPTIONS_MULTI_QUEUE;
  if (getenv("PRINTX_PAPPL_WEB"))      // PAPPL's own admin pages, for debugging
    soptions |= PAPPL_SOPTIONS_WEB_INTERFACE | PAPPL_SOPTIONS_WEB_LOG | PAPPL_SOPTIONS_WEB_SECURITY |
                PAPPL_SOPTIONS_WEB_REMOTE;
  const char *val;
  int port = 8631;
  pappl_loglevel_t loglevel = PAPPL_LOGLEVEL_INFO;
  static pappl_version_t versions[1] = { { "Print X Printer App", "", VERSION, { 0, 3, 0, 0 } } };
  (void)data;

  if ((val = cupsGetOption("server-port", num_options, options)) != NULL && atoi(val) > 0)
    port = atoi(val);
  if ((val = cupsGetOption("log-level", num_options, options)) != NULL)
  {
    if (!strcmp(val, "debug")) loglevel = PAPPL_LOGLEVEL_DEBUG;
    else if (!strcmp(val, "warn")) loglevel = PAPPL_LOGLEVEL_WARN;
    else if (!strcmp(val, "error")) loglevel = PAPPL_LOGLEVEL_ERROR;
  }

  pappl_system_t *system = papplSystemCreate(
      soptions, cupsGetOption("system-name", num_options, options) ? cupsGetOption("system-name", num_options, options) : "Print X Printer App",
      port, "_print,_universal", cupsGetOption("spool-directory", num_options, options),
      cupsGetOption("log-file", num_options, options) ? cupsGetOption("log-file", num_options, options) : "-",
      loglevel, cupsGetOption("auth-service", num_options, options), false);
  if (!system)
    return NULL;

  papplSystemAddListeners(system, cupsGetOption("listen-hostname", num_options, options));
  papplSystemSetPrinterDrivers(system, (int)(sizeof(px_drivers) / sizeof(px_drivers[0])), px_drivers,
                               px_autoadd, NULL, px_driver_cb, NULL);
  papplSystemSetFooterHTML(system, footer_html);
  papplSystemSetVersions(system, 1, versions);

  const char *state = cupsGetOption("state-file", num_options, options);
  static char statebuf[1024];
  if (!state)
  {
    const char *home = getenv("PRINTX_STATE_DIR");
#ifdef _WIN32
    if (!home) home = getenv("LOCALAPPDATA");
#else
    if (!home) home = getenv("HOME");
#endif
    snprintf(statebuf, sizeof(statebuf), "%s/.printx-printer-app.state", home ? home : ".");
    state = statebuf;
  }
  papplSystemSetSaveCallback(system, (pappl_save_cb_t)papplSystemSaveState, (void *)state);
  papplSystemLoadState(system, state);
  papplSystemIteratePrinters(system, px_sync_printer, NULL);
  if (!getenv("PRINTX_PAPPL_WEB"))
    px_ui_register(system, VERSION);
  return system;
}


int
main(int argc, char *argv[])
{
  papplDeviceAddScheme("printx", PAPPL_DEVTYPE_CUSTOM_NETWORK, px_dev_list, px_dev_open, px_dev_close,
                       px_dev_read, px_dev_write, px_dev_status, px_dev_id);

  return papplMainloop(argc, argv, VERSION, footer_html,
                       (int)(sizeof(px_drivers) / sizeof(px_drivers[0])), px_drivers,
                       px_autoadd, px_driver_cb, NULL, NULL, px_system_cb, NULL, NULL);
}
