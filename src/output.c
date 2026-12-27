#include "output.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <io.h>
#include <windows.h>

void fmt_size(uint64_t n, char *buf, size_t bufsize) {
    if (n >= (1ULL<<30)) snprintf(buf,bufsize,"%.2f GiB",(double)n/(1024.0*1024*1024));
    else if (n >= (1ULL<<20)) snprintf(buf,bufsize,"%.2f MiB",(double)n/(1024.0*1024));
    else if (n >= 1024) snprintf(buf,bufsize,"%.2f KiB",(double)n/1024.0);
    else snprintf(buf,bufsize,"%llu B",(unsigned long long)n);
}

const char *plural(uint64_t n) { return n==1 ? "" : "s"; }

/* ------------------------------------------------------------------ */
/* Terminal                                                            */
/* ------------------------------------------------------------------ */

static const struct { const char *text, *color; } labels[L_COUNT] = {
    [L_RERIP]={"RE-RIP","91"}, [L_ERROR]={"ERROR","91"}, [L_REPAIR]={"REPAIR","93"},
    [L_OPTIONAL]={"OPTIONAL","96"}, [L_NOTE]={"NOTE","90"}, [L_OK]={"OK","92"},
    [L_FIXED]={"FIXED","92"}, [L_FAILED]={"FAILED","91"}, [L_SKIPPED]={"SKIPPED","90"},
};
enum { LABEL_WIDTH = 10 };

static int use_color, live_width, out_width;
static char live[512];
static int live_shown;
static struct { HANDLE h; DWORD mode; } saved[2];

/* Turns on escape sequences; returns the width of the console, or 0. */
static int console_width(int i, DWORD id, FILE *f) {
    HANDLE h = GetStdHandle(id);
    CONSOLE_SCREEN_BUFFER_INFO info;
    DWORD mode;
    if (!_isatty(_fileno(f)) || !GetConsoleMode(h,&mode) || !GetConsoleScreenBufferInfo(h,&info)) return 0;
    if (!SetConsoleMode(h, mode|ENABLE_PROCESSED_OUTPUT|ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return 0;
    saved[i].h = h; saved[i].mode = mode;
    return info.srWindow.Right-info.srWindow.Left+1;
}

static void restore_console(void) {
    ui_clear();
    fflush(stdout);
    for (int i=1;i>=0;i--) if (saved[i].h) SetConsoleMode(saved[i].h,saved[i].mode);
}

void ui_init(void) {
    out_width = console_width(0,STD_OUTPUT_HANDLE,stdout);
    live_width = console_width(1,STD_ERROR_HANDLE,stderr);
    use_color = out_width && !getenv("NO_COLOR");
    atexit(restore_console);
}

/* Reads one UTF-8 character and returns the columns it takes. */
static int next_char(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    int n = *p<0x80 ? 1 : *p<0xE0 ? 2 : *p<0xF0 ? 3 : 4;
    unsigned c = n==1 ? *p : *p & (0x7Fu>>n);
    int i = 1;
    for (;i<n && (p[i]&0xC0)==0x80;i++) c = c<<6 | (p[i]&0x3F);
    *s += i;
    if (c>=0x300 && c<=0x36F) return 0;
    return (c>=0x1100&&c<=0x115F) || (c>=0x2E80&&c<=0xA4CF) || (c>=0xAC00&&c<=0xD7A3) ||
           (c>=0xF900&&c<=0xFAFF) || (c>=0xFE30&&c<=0xFE6F) || (c>=0xFF00&&c<=0xFF60) ||
           (c>=0xFFE0&&c<=0xFFE6) || (c>=0x1F300&&c<=0x1FAFF) || (c>=0x20000&&c<=0x3FFFD) ? 2 : 1;
}

static int text_width(const char *s) {
    int w = 0;
    while (*s) w += next_char(&s);
    return w;
}

/* Bytes of `s` that fit in `width` columns, leaving room for "…" if cut. */
static int fit(const char *s, int width) {
    if (text_width(s) <= width) return (int)strlen(s);
    const char *p = s;
    int w = 0;
    for (;;) {
        const char *q = p;
        w += next_char(&q);
        if (w > width-1) return (int)(p-s);
        p = q;
    }
}

void ui_clear(void) {
    if (!live_shown) return;
    fprintf(stderr,"\r\x1b[K");
    fflush(stderr);
    live_shown = 0;
}

void ui_percent(int percent) {
    if (!live_width || !live[0]) return;
    int n = fit(live,live_width-6);
    fflush(stdout);
    fprintf(stderr,"\r\x1b[K%.*s%s",n,live,live[n]?"…":"");
    if (percent>=0) fprintf(stderr," %d%%",percent);
    fflush(stderr);
    live_shown = 1;
}

void ui_live(const char *fmt, ...) {
    va_list ap; va_start(ap,fmt); vsnprintf(live,sizeof(live),fmt,ap); va_end(ap);
    ui_percent(-1);
}

void ui_label(Label l) {
    int pad = LABEL_WIDTH-(int)strlen(labels[l].text);
    if (use_color) printf("\x1b[%sm%s\x1b[0m%*s",labels[l].color,labels[l].text,pad,"");
    else printf("%s%*s",labels[l].text,pad,"");
}

int ui_name_width(char **names, size_t count) {
    enum { TEXT = 48, NAME_MIN = 20, NAME_MAX = 40 };
    int width = 0, most = out_width ? out_width-LABEL_WIDTH-2-TEXT : NAME_MAX;
    if (most < NAME_MIN) most = NAME_MIN;
    for (size_t i=0;i<count;i++) { int w = text_width(names[i]); if (w > width) width = w; }
    return width < most ? width : most;
}

void ui_name(const char *name, int width) {
    int n = out_width ? fit(name,width) : (int)strlen(name);
    const char *more = name[n] ? "…" : "";
    char cut[1024];
    snprintf(cut,sizeof(cut),"%.*s%s",n,name,more);
    int w = text_width(cut);
    printf("%s%*s",cut,w<width?width-w:0,"");
}

/* ------------------------------------------------------------------ */
/* What was found                                                      */
/* ------------------------------------------------------------------ */

static Item *item_new(Items *l, Label label, int count) {
    if (l->count==l->cap) {
        l->cap = l->cap ? l->cap*2 : 8;
        l->items = realloc(l->items,l->cap*sizeof(Item));
        if (!l->items) udf_error("Out of memory.");
    }
    Item *it = &l->items[l->count++];
    memset(it,0,sizeof(*it));
    it->label = label; it->count = count;
    return it;
}

void items_add(Items *l, Label label, int count, const char *fmt, ...) {
    Item *it = item_new(l,label,count);
    va_list ap; va_start(ap,fmt); vsnprintf(it->text,sizeof(it->text),fmt,ap); va_end(ap);
}

void items_free(Items *l) { free(l->items); memset(l,0,sizeof(*l)); }

static const struct { const char *found, *fixed, *table; } problems[PK_COUNT] = {
    [PK_CUT]       = {"cut short","restored","Cut short"},
    [PK_SSIF_CUT]  = {"with an incomplete SSIF","restored","Incomplete SSIF"},
    [PK_ENCRYPTED] = {"partly encrypted","decrypted","Partly encrypted"},
    [PK_DAMAGED]   = {"partly damaged","restored","Partly damaged"},
    [PK_COPY]      = {"stored separately from the SSIF","linked to the SSIF","Separate copy"},
    [PK_LAYOUT]    = {"split at odd points; 3D may stutter on some players","with corrected split points","Odd split points"},
};

/* "Main movie", "3 clips" or "Main movie and 2 other clips". */
static void subject(char *buf, size_t size, int count, int main_movie) {
    if (!main_movie) snprintf(buf,size,"%d clip%s",count,plural(count));
    else if (count==1) snprintf(buf,size,"Main movie");
    else snprintf(buf,size,"Main movie and %d other clip%s",count-1,plural(count-1));
}

/* Pairs that can be repaired, one line for each kind of problem. */
static void add_fixable(Items *l, Report *rep, int severity, int done) {
    for (int k=0;k<PK_COUNT;k++) {
        int n=0, main_movie=0;
        PairStatus *last=NULL;
        for (size_t i=0;i<rep->pairs_count;i++) {
            PairStatus *p=&rep->pairs[i];
            if (p->state!=PS_FIXABLE || p->severity!=severity || (int)p->kind!=k) continue;
            n++; last=p; main_movie|=p->main_movie;
        }
        if (!n) continue;
        char who[64];
        subject(who,sizeof(who),n,main_movie);
        Item *it=item_new(l,done?L_FIXED:severity==SEV_COMPAT?L_OPTIONAL:L_REPAIR,n);
        it->is_optional = severity==SEV_COMPAT;
        snprintf(it->text,sizeof(it->text),"%s %s",who,done?problems[k].fixed:problems[k].found);
        if (n>1) continue;
        if (!done && last->have<last->want) {
            char have[32], want[32];
            fmt_size(last->have,have,sizeof(have)); fmt_size(last->want,want,sizeof(want));
            snprintf(it->detail,sizeof(it->detail),": %s of %s readable (%s)",have,want,last->stem);
        } else snprintf(it->detail,sizeof(it->detail)," (%s)",last->stem);
    }
}

/* Pairs that cannot be repaired, one line for each reason. */
static void add_failed(Items *l, Report *rep, int severity, Label label, const char *what) {
    for (size_t i=0;i<rep->pairs_count;i++) {
        PairStatus *p=&rep->pairs[i];
        int n=0, main_movie=0, seen=0;
        if (p->state!=PS_FAILED || p->severity!=severity) continue;
        for (size_t k=0;k<rep->pairs_count;k++) {
            PairStatus *q=&rep->pairs[k];
            if (q->state!=PS_FAILED || q->severity!=severity || strcmp(q->reason,p->reason)) continue;
            if (k<i) { seen=1; break; }
            n++; main_movie|=q->main_movie;
        }
        if (seen) continue;
        char who[64];
        subject(who,sizeof(who),n,main_movie);
        items_add(l,label,n,"%s cannot be %s: %s",who,what,p->reason);
    }
}

Items items_build(Report *rep, Options *opt, int done) {
    Items l; memset(&l,0,sizeof(l));
    int opt_done = done && opt->optional;
    for (size_t i=0;i<rep->findings_count;i++)
        if (rep->findings[i].severity==SEV_LOST) items_add(&l,L_RERIP,1,"%s",rep->findings[i].text);
    add_failed(&l,rep,SEV_LOST,L_RERIP,"repaired");
    add_failed(&l,rep,SEV_BROKEN,L_ERROR,"repaired");
    if (rep->metadata_repaired)
        items_add(&l,done?L_FIXED:L_REPAIR,1,done?"File system metadata restored":"File system metadata overlaps the end of the image");
    add_fixable(&l,rep,SEV_BROKEN,done);
    add_fixable(&l,rep,SEV_COMPAT,opt_done);
    if (rep->anchors_missing) {
        items_add(&l,opt_done?L_FIXED:L_OPTIONAL,1,opt_done?"End anchors restored":"End anchors missing");
        l.items[l.count-1].is_optional=1;
    }
    for (size_t i=0;i<rep->findings_count;i++)
        if (rep->findings[i].severity!=SEV_LOST) items_add(&l,L_NOTE,1,"%s",rep->findings[i].text);
    add_failed(&l,rep,SEV_COMPAT,L_NOTE,"changed");
    return l;
}

void print_items(const Items *l) {
    for (size_t i=0;i<l->count;i++) {
        ui_label(l->items[i].label);
        printf("%s%s\n",l->items[i].text,l->items[i].detail);
    }
}

static void print_names(const char *title, const Names *n) {
    enum { MOST = 8 };
    if (!n->count) return;
    printf("%s: ",title);
    for (size_t i=0;i<n->count && i<MOST;i++) printf("%s%s",i?", ":"",n->items[i]);
    if (n->count>MOST) printf(" and %zu more",n->count-MOST);
    printf("\n");
}

/* One line for each clip with a problem; the others are only counted. */
void print_clip_table(Report *rep, int done, int optional) {
    size_t ok=0, rows=0;
    for (size_t i=0;i<rep->pairs_count;i++) {
        PairStatus *p=&rep->pairs[i];
        if (p->state==PS_OK) { ok++; continue; }
        if (!rows++) printf("\n%-13s%-*s%-18s%s\n","CLIP",LABEL_WIDTH,"STATUS","PROBLEM","CHANGE");
        char clip[132];
        snprintf(clip,sizeof(clip),"%s%s%s",p->stem,p->dstem[0]?"/":"",p->dstem);
        printf("%-13s",clip);
        int compat = p->severity==SEV_COMPAT;
        if (p->state==PS_SKIPPED) ui_label(L_SKIPPED);
        else if (p->state==PS_FAILED) ui_label(p->severity==SEV_LOST?L_RERIP:compat?L_NOTE:L_ERROR);
        else ui_label(done && (!compat || optional) ? L_FIXED : compat ? L_OPTIONAL : L_REPAIR);
        if (p->state==PS_FIXABLE) printf("%-18s%s\n",problems[p->kind].table,p->change);
        else printf("%s\n",p->reason);
    }
    if (rows && ok) printf("%zu other clip%s OK\n",ok,plural(ok));
    if (rep->damaged.count || rep->bad_2d.count || rep->no_ssif.count) printf("\n");
    print_names("Damaged files",&rep->damaged);
    print_names("Incomplete 2D clips",&rep->bad_2d);
    print_names("Missing SSIF files",&rep->no_ssif);
}
