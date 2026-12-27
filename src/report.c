#include "report.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

Report *report_create(void) {
    Report *r = calloc(1,sizeof(Report));
    if (!r) udf_error("Out of memory.");
    return r;
}

void names_add(Names *n, const char *name) {
    if (n->count==n->cap) {
        n->cap = n->cap ? n->cap*2 : 16;
        n->items = realloc(n->items,n->cap*sizeof(char*));
        if (!n->items) udf_error("Out of memory.");
    }
    if (!(n->items[n->count++]=strdup(name))) udf_error("Out of memory.");
}

void names_cut(Names *n, size_t count) {
    while (n->count>count) free(n->items[--n->count]);
}

static void names_free(Names *n) { names_cut(n,0); free(n->items); }

void report_free(Report *r) {
    if (!r) return;
    names_free(&r->fixed); names_free(&r->damaged); names_free(&r->bad_2d); names_free(&r->no_ssif);
    free(r->pairs); free(r->findings); free(r);
}

PairStatus *report_pair(Report *r, const char *stem, const char *dstem, PairState state, int severity, const char *reason) {
    if (r->pairs_count==r->pairs_cap) {
        r->pairs_cap = r->pairs_cap ? r->pairs_cap*2 : 16;
        r->pairs = realloc(r->pairs,r->pairs_cap*sizeof(PairStatus));
        if (!r->pairs) udf_error("Out of memory.");
    }
    PairStatus *p = &r->pairs[r->pairs_count++];
    memset(p,0,sizeof(*p));
    snprintf(p->stem,sizeof(p->stem),"%s",stem);
    snprintf(p->dstem,sizeof(p->dstem),"%s",dstem?dstem:"");
    snprintf(p->reason,sizeof(p->reason),"%s",reason?reason:"");
    p->state = state;
    p->severity = severity;
    if (state==PS_FAILED && severity!=SEV_COMPAT) r->problems++;
    return p;
}

void report_finding(Report *r, int severity, const char *fmt, ...) {
    if (r->findings_count==r->findings_cap) {
        r->findings_cap = r->findings_cap ? r->findings_cap*2 : 8;
        r->findings = realloc(r->findings,r->findings_cap*sizeof(Finding));
        if (!r->findings) udf_error("Out of memory.");
    }
    Finding *f = &r->findings[r->findings_count++];
    va_list ap; va_start(ap,fmt); vsnprintf(f->text,sizeof(f->text),fmt,ap); va_end(ap);
    f->severity = severity;
    if (severity>=SEV_BROKEN) r->problems++;
}
