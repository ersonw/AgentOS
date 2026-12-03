#ifndef TUI_H
#define TUI_H
#include "agentos.h"
#include "ui.h"
typedef void (*tui_submit_fn)(ui_state_t *s, fb_t *fb, text_t *tx, int have_font);
int  tui_server_start(void);
void tui_server_poll(ui_state_t *s, fb_t *fb, text_t *tx, int have_font, tui_submit_fn submit);
#endif
