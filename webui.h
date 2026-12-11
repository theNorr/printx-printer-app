//
// webui.h - web interface of the Print X printer application.
//
#ifndef WEBUI_H
#  define WEBUI_H
#  include <pappl/pappl.h>

void	px_ui_register(pappl_system_t *system, const char *version);
void	px_ui_progress(int job_id, int pass, int total);   // job_id 0 = idle
bool	px_set_printer_option(pappl_printer_t *printer, const char *key, const char *value);
                                                    // key: cartridge, margins, size
#endif
