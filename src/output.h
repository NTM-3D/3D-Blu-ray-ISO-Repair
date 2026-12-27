#ifndef OUTPUT_H
#define OUTPUT_H
#include "repair.h"

/* The word at the start of a line. Problems are ordered from worst to least. */
typedef enum { L_RERIP, L_ERROR, L_REPAIR, L_OPTIONAL, L_NOTE, L_OK, L_FIXED, L_FAILED, L_SKIPPED, L_COUNT } Label;

typedef struct { Label label; int count; int is_optional; char text[320], detail[160]; } Item; /* no detail in folder mode */
typedef struct { Item *items; size_t count, cap; } Items;

/* Everything there is to say about an image, worst first. `done` words the
   repairs as finished. */
Items items_build(Report *rep, Options *opt, int done);
void items_add(Items *l, Label label, int count, const char *fmt, ...);
void items_free(Items *l);

/* Terminal. Colours, the live line and shortened names are only used on a
   console; redirected output is plain. */
void ui_init(void);
void ui_live(const char *fmt, ...);
void ui_percent(int percent);
void ui_clear(void);
void ui_label(Label label);
/* Prints a name padded, and on a console shortened, to `width` columns. */
void ui_name(const char *name, int width);
int ui_name_width(char **names, size_t count);

void fmt_size(uint64_t n, char *buf, size_t bufsize);
const char *plural(uint64_t n);
void print_items(const Items *l);
void print_clip_table(Report *rep, int done, int optional);
#endif
