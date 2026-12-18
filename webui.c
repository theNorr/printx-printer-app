//
// webui.c - small web interface for the Print X printer application.
//
// Replaces PAPPL's generic admin pages with one page: status, the current job with its
// sweep progress, the printer settings (cartridge, margins, size) and recent jobs.
// Works behind Home Assistant ingress (relative URLs only).
//
// Settings and cancel are allowed from this computer and from Home Assistant ingress;
// everybody else gets a read-only view (set PRINTX_UI_ADMIN=any to allow all).
//
// Copyright (c) 2026 Nicklas Jonsson. MIT license.
//

#include "printx.h"
#include "webui.h"
#include "webui-html.h"
#include <pappl/pappl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef _WIN32
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

static pthread_mutex_t	ui_lock = PTHREAD_MUTEX_INITIALIZER;
static int		ui_job_id = 0, ui_pass = 0, ui_total = 0;
static time_t		ui_probe_time = 0;
static int		ui_reachable = -1;      // -1 unknown, 0 no, 1 yes
static char		ui_devname[64] = "";
static const char	*ui_version = "";


void
px_ui_progress(int job_id, int pass, int total)
{
  pthread_mutex_lock(&ui_lock);
  ui_job_id = job_id;
  ui_pass   = pass;
  ui_total  = total;
  if (job_id)
    ui_reachable = 1;
  pthread_mutex_unlock(&ui_lock);
}


// ---------------------------------------------------------------- JSON helpers

typedef struct
{
  char	*s;
  size_t len, cap;
} sbuf_t;

static void
sb_add(sbuf_t *b, const char *s, size_t n)
{
  if (b->len + n + 1 > b->cap)
  {
    b->cap = (b->len + n + 1) * 2 + 256;
    b->s   = realloc(b->s, b->cap);
  }
  memcpy(b->s + b->len, s, n);
  b->len += n;
  b->s[b->len] = '\0';
}

static void
sb_puts(sbuf_t *b, const char *s)
{
  sb_add(b, s, strlen(s));
}

static void
sb_printf(sbuf_t *b, const char *fmt, ...)
{
  char tmp[512];
  va_list ap;

  va_start(ap, fmt);
  int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  sb_add(b, tmp, n < 0 ? 0 : (size_t)n >= sizeof(tmp) ? sizeof(tmp) - 1 : (size_t)n);
}

static void
sb_json_str(sbuf_t *b, const char *s)
{
  sb_puts(b, "\"");
  for (; s && *s; s ++)
  {
    unsigned char c = (unsigned char)*s;
    if (c == '"' || c == '\\')
    {
      char e[2] = { '\\', (char)c };
      sb_add(b, e, 2);
    }
    else if (c < 0x20)
      sb_printf(b, "\\u%04x", c);
    else
      sb_add(b, (const char *)&c, 1);
  }
  sb_puts(b, "\"");
}


// ---------------------------------------------------------------- printer helpers

static void
first_printer_cb(pappl_printer_t *printer, void *data)
{
  pappl_printer_t **p = data;
  if (!*p)
    *p = printer;
}

static pappl_printer_t *
ui_printer(pappl_system_t *system)
{
  pappl_printer_t *p = papplSystemFindPrinter(system, NULL, papplSystemGetDefaultPrinterID(system), NULL);

  if (!p)
    papplSystemIteratePrinters(system, first_printer_cb, &p);
  return p;
}

static const char *
ui_setting(ipp_t *attrs, const char *name, const char *def, char *buf, size_t bufsize)
{
  char dname[128];
  ipp_attribute_t *a;

  snprintf(dname, sizeof(dname), "printx-%s-default", name);
  if (attrs && (a = ippFindAttribute(attrs, dname, IPP_TAG_ZERO)) != NULL && ippGetString(a, 0, NULL))
  {
    snprintf(buf, bufsize, "%s", ippGetString(a, 0, NULL));
    return buf;
  }
  return def;
}

static bool
ui_is_admin(pappl_client_t *client)
{
  const char *any = getenv("PRINTX_UI_ADMIN");
  char addr[256];

  if (any && !strcmp(any, "any"))
    return true;
  httpAddrString(httpGetAddress(papplClientGetHTTP(client)), addr, sizeof(addr));
  return !strcmp(addr, "127.0.0.1") || !strcmp(addr, "::1") || !strcmp(addr, "[v1.::1]") ||
         !strcmp(addr, "localhost") || addr[0] == '/' ||
         !strcmp(addr, "172.30.32.2");          // Home Assistant ingress (Supervisor)
}

// host part of printx://host[:port]
static void
ui_device_host(const char *uri, char *host, size_t hostsize, int *port)
{
  char scheme[32], userpass[64], resource[256];

  *port = 8266;
  host[0] = '\0';
  if (uri)
    httpSeparateURI(HTTP_URI_CODING_ALL, uri, scheme, sizeof(scheme), userpass, sizeof(userpass),
                    host, (int)hostsize, port, resource, sizeof(resource));
  if (*port <= 0)
    *port = 8266;
}

// Is the printer's host up? Connecting to the print port (8266) makes the Print X beep,
// so knock on a closed port instead: "connection refused" also means the host is there.
static bool
ui_host_up(const char *host)
{
#ifdef _WIN32
  (void)host;
  return true;
#else
  struct addrinfo hints, *res = NULL;
  bool up = false;

  memset(&hints, 0, sizeof(hints));
  hints.ai_family   = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  if (getaddrinfo(host, "9", &hints, &res) || !res)
    return false;

  int fd = socket(res->ai_family, res->ai_socktype, 0);
  if (fd >= 0)
  {
    fcntl(fd, F_SETFL, O_NONBLOCK);
    if (connect(fd, res->ai_addr, res->ai_addrlen) == 0)
      up = true;
    else if (errno == ECONNREFUSED)
      up = true;
    else if (errno == EINPROGRESS)
    {
      struct pollfd p = { fd, POLLOUT, 0 };
      int err = 0;
      socklen_t len = sizeof(err);

      if (poll(&p, 1, 1500) == 1 && !getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len))
        up = (err == 0 || err == ECONNREFUSED);
    }
    close(fd);
  }
  freeaddrinfo(res);
  return up;
#endif
}


static void
ui_probe(pappl_printer_t *printer)
{
  time_t now = time(NULL);
  char host[256];
  int port;

  pthread_mutex_lock(&ui_lock);
  bool due = !ui_job_id && now - ui_probe_time >= 30;
  if (due)
    ui_probe_time = now;
  pthread_mutex_unlock(&ui_lock);
  if (!due || papplPrinterGetState(printer) == IPP_PSTATE_PROCESSING)
    return;

  ui_device_host(papplPrinterGetDeviceURI(printer), host, sizeof(host), &port);
  bool ok = ui_host_up(host);
  pthread_mutex_lock(&ui_lock);
  ui_reachable = ok ? 1 : 0;
  pthread_mutex_unlock(&ui_lock);
}


// ---------------------------------------------------------------- /api/state

typedef struct
{
  sbuf_t	*b;
  int		count;
  pappl_job_t	*active;
} jobs_ctx_t;

static const char *
job_state_name(ipp_jstate_t s)
{
  switch (s)
  {
    case IPP_JSTATE_PENDING :    return "pending";
    case IPP_JSTATE_HELD :       return "held";
    case IPP_JSTATE_PROCESSING : return "printing";
    case IPP_JSTATE_STOPPED :    return "stopped";
    case IPP_JSTATE_CANCELED :   return "canceled";
    case IPP_JSTATE_ABORTED :    return "aborted";
    default :                    return "completed";
  }
}

static void
job_cb(pappl_job_t *job, void *data)
{
  jobs_ctx_t *ctx = data;
  ipp_jstate_t st = papplJobGetState(job);

  if (st == IPP_JSTATE_PROCESSING && !ctx->active)
    ctx->active = job;
  sb_puts(ctx->b, ctx->count ++ ? ",{" : "{");
  sb_printf(ctx->b, "\"id\":%d,\"name\":", papplJobGetID(job));
  sb_json_str(ctx->b, papplJobGetName(job) ? papplJobGetName(job) : "Untitled");
  sb_puts(ctx->b, ",\"user\":");
  sb_json_str(ctx->b, papplJobGetUsername(job) ? papplJobGetUsername(job) : "");
  sb_printf(ctx->b, ",\"time\":%ld,\"state\":\"%s\"}", (long)papplJobGetTimeCreated(job), job_state_name(st));
}

static bool
ui_state_cb(pappl_client_t *client, void *data)
{
  pappl_system_t *system = papplClientGetSystem(client);
  pappl_printer_t *printer = ui_printer(system);
  sbuf_t b = { NULL, 0, 0 };
  (void)data;

  sb_printf(&b, "{\"version\":\"%s\",\"admin\":%s", ui_version, ui_is_admin(client) ? "true" : "false");
  if (!printer)
  {
    sb_puts(&b, ",\"printer\":null,\"jobs\":[]}");
  }
  else
  {
    char buf[5][64], host[256], path[256], uri[1024];
    ipp_t *attrs = papplPrinterGetDriverAttributes(printer);

    ui_probe(printer);

    sb_puts(&b, ",\"printer\":");
    sb_json_str(&b, papplPrinterGetName(printer));
    papplSystemGetHostName(system, host, sizeof(host));
    papplPrinterGetPath(printer, NULL, path, sizeof(path));
    snprintf(uri, sizeof(uri), "ipp://%s:%d/ipp/print%s", host, papplSystemGetHostPort(system),
             !strncmp(path, "/ipp/print", 10) ? path + 10 : path);
    sb_puts(&b, ",\"uri\":");
    sb_json_str(&b, uri);
    sb_puts(&b, ",\"device\":");
    sb_json_str(&b, papplPrinterGetDeviceURI(printer));

    pthread_mutex_lock(&ui_lock);
    sb_printf(&b, ",\"reachable\":%s,\"devname\":", ui_reachable < 0 ? "null" : ui_reachable ? "true" : "false");
    sb_json_str(&b, ui_devname);
    int jid = ui_job_id, pass = ui_pass, total = ui_total;
    pthread_mutex_unlock(&ui_lock);

    sb_puts(&b, ",\"settings\":{\"cartridge\":");
    sb_json_str(&b, ui_setting(attrs, "cartridge", "black", buf[0], sizeof(buf[0])));
    sb_puts(&b, ",\"margins\":");
    sb_json_str(&b, ui_setting(attrs, "margins", "trim", buf[1], sizeof(buf[1])));
    sb_puts(&b, ",\"size\":");
    sb_json_str(&b, ui_setting(attrs, "size", "actual", buf[2], sizeof(buf[2])));
    sb_puts(&b, ",\"mode\":");
    sb_json_str(&b, ui_setting(attrs, "mode", "handheld", buf[3], sizeof(buf[3])));
    sb_puts(&b, ",\"density\":");
    sb_json_str(&b, ui_setting(attrs, "density", "high", buf[4], sizeof(buf[4])));
    sb_puts(&b, "}");
    ippDelete(attrs);

    jobs_ctx_t ctx = { &b, 0, NULL };
    sb_puts(&b, ",\"jobs\":[");
    papplPrinterIterateAllJobs(printer, job_cb, &ctx, 1, 10);
    sb_puts(&b, "]");

    if (ctx.active)
    {
      int id = papplJobGetID(ctx.active);
      sb_printf(&b, ",\"active\":{\"id\":%d,\"name\":", id);
      sb_json_str(&b, papplJobGetName(ctx.active) ? papplJobGetName(ctx.active) : "Untitled");
      sb_printf(&b, ",\"pass\":%d,\"total\":%d}", id == jid ? pass : 0, id == jid ? total : 0);
    }
    else
      sb_puts(&b, ",\"active\":null");
    sb_puts(&b, "}");
  }

  papplClientRespond(client, HTTP_STATUS_OK, NULL, "application/json", 0, b.len);
  httpWrite2(papplClientGetHTTP(client), b.s, b.len);
  free(b.s);
  return true;
}


// ---------------------------------------------------------------- POST helpers

static bool
ui_read_post(pappl_client_t *client, char *body, size_t bodysize)
{
  http_t *http = papplClientGetHTTP(client);
  const char *ctype = httpGetField(http, HTTP_FIELD_CONTENT_TYPE);

  if (papplClientGetMethod(client) != HTTP_STATE_POST || !ctype || strncmp(ctype, "application/x-printx", 20))
    return false;   // HTML forms can't send this type, so no cross-site requests

  size_t len = 0;
  ssize_t n;
  while (len < bodysize - 1 && (n = httpRead2(http, body + len, bodysize - 1 - len)) > 0)
    len += (size_t)n;
  body[len] = '\0';
  return true;
}

static bool
ui_reply(pappl_client_t *client, http_status_t code, const char *msg)
{
  papplClientRespond(client, code, NULL, "text/plain", 0, strlen(msg));
  httpWrite2(papplClientGetHTTP(client), msg, strlen(msg));
  return true;
}

static bool
ui_settings_cb(pappl_client_t *client, void *data)
{
  char body[256];
  (void)data;

  if (!ui_read_post(client, body, sizeof(body)))
    return ui_reply(client, HTTP_STATUS_BAD_REQUEST, "bad request");
  if (!ui_is_admin(client))
    return ui_reply(client, HTTP_STATUS_FORBIDDEN, "read-only");

  pappl_printer_t *printer = ui_printer(papplClientGetSystem(client));
  if (!printer)
    return ui_reply(client, HTTP_STATUS_NOT_FOUND, "no printer");

  char *eq = strchr(body, '=');
  if (!eq)
    return ui_reply(client, HTTP_STATUS_BAD_REQUEST, "bad request");
  *eq = '\0';
  const char *key = body, *val = eq + 1;
  static const char *allowed[][3] = { { "cartridge", "black", "color" }, { "margins", "trim", "keep" },
                                      { "size", "actual", "fit" }, { "mode", "handheld", "a4kit" },
                                      { "density", "high", "low" } };
  bool ok = false;
  for (size_t i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i ++)
    if (!strcmp(key, allowed[i][0]) && (!strcmp(val, allowed[i][1]) || !strcmp(val, allowed[i][2])))
      ok = true;
  if (!ok)
    return ui_reply(client, HTTP_STATUS_BAD_REQUEST, "unknown setting");

  if (!px_set_printer_option(printer, key, val))
    return ui_reply(client, HTTP_STATUS_SERVER_ERROR, "could not save");
  return ui_reply(client, HTTP_STATUS_OK, "ok");
}

static bool
ui_cancel_cb(pappl_client_t *client, void *data)
{
  char body[64];
  (void)data;

  if (!ui_read_post(client, body, sizeof(body)))
    return ui_reply(client, HTTP_STATUS_BAD_REQUEST, "bad request");
  if (!ui_is_admin(client))
    return ui_reply(client, HTTP_STATUS_FORBIDDEN, "read-only");

  pappl_printer_t *printer = ui_printer(papplClientGetSystem(client));
  pappl_job_t *job = printer && !strncmp(body, "job=", 4) ? papplPrinterFindJob(printer, atoi(body + 4)) : NULL;
  if (!job)
    return ui_reply(client, HTTP_STATUS_NOT_FOUND, "no such job");
  papplJobCancel(job);
  return ui_reply(client, HTTP_STATUS_OK, "ok");
}


void
px_ui_register(pappl_system_t *system, const char *version)
{
  ui_version = version;
  papplSystemAddResourceString(system, "/", "text/html", webui_html);
  papplSystemAddResourceCallback(system, "/api/state", "application/json", ui_state_cb, NULL);
  papplSystemAddResourceCallback(system, "/api/settings", "text/plain", ui_settings_cb, NULL);
  papplSystemAddResourceCallback(system, "/api/cancel", "text/plain", ui_cancel_cb, NULL);
}
