#include "stream.h"
#include <stdlib.h>
#include <string.h>

#define PID_BASE 0x1011 /* AVC base view, fixed by the Blu-ray 3D format */
#define PID_DEP  0x1012 /* MVC dependent view */
#define VIEW_SCAN_UNITS 32
#define COMPARE_UNITS 8

void runs_push(RunList *l, uint64_t sec, uint64_t n) {
    if (!n) return;
    if (l->count && l->items[l->count-1].sec + l->items[l->count-1].n == sec) {
        l->items[l->count-1].n += n;
        return;
    }
    if (l->count == l->cap) {
        l->cap = l->cap ? l->cap*2 : 16;
        Run *p = realloc(l->items, l->cap*sizeof(Run));
        if (!p) udf_error("Out of memory.");
        l->items = p;
    }
    l->items[l->count].sec = sec;
    l->items[l->count++].n = n;
}

void runs_free(RunList *l) { free(l->items); memset(l,0,sizeof(*l)); }

int runs_of(Udf *u, Node *n, RunList *out) {
    memset(out,0,sizeof(*out));
    size_t count;
    Extent *ex = extents_of(u, n, &count);
    if (!ex) return 0;
    int ok = 1;
    for (size_t i=0; ok && i<count; i++) {
        uint64_t sec = udf_sector_of(u, ex[i].ref, ex[i].lbn, 0);
        if (sec*BS + ex[i].len > u->img->size || (i+1<count && ex[i].len % BS)) ok = 0;
        else runs_push(out, sec, (ex[i].len + BS-1)/BS);
    }
    free(ex);
    if (!ok) runs_free(out);
    return ok;
}

RunList runs_slice(const RunList *l, uint64_t off, uint64_t n) {
    RunList out; memset(&out,0,sizeof(out));
    uint64_t pos = 0, end = off+n;
    for (size_t i=0; i<l->count && pos<end; i++) {
        uint64_t s = off>pos ? off : pos;
        uint64_t e = end<pos+l->items[i].n ? end : pos+l->items[i].n;
        if (s<e) runs_push(&out, l->items[i].sec + (s-pos), e-s);
        pos += l->items[i].n;
    }
    return out;
}

uint64_t runs_total(const RunList *l) {
    uint64_t t = 0;
    for (size_t i=0;i<l->count;i++) t += l->items[i].n;
    return t;
}

int runs_equal(const RunList *a, const RunList *b) {
    if (a->count != b->count) return 0;
    for (size_t i=0;i<a->count;i++)
        if (a->items[i].sec != b->items[i].sec || a->items[i].n != b->items[i].n) return 0;
    return 1;
}

int runs_sector(const RunList *l, uint64_t off, uint64_t *sec) {
    for (size_t i=0;i<l->count;i++) {
        if (off < l->items[i].n) { *sec = l->items[i].sec + off; return 1; }
        off -= l->items[i].n;
    }
    return 0;
}

int runs_read(Image *img, const RunList *l, uint64_t off, uint64_t n, unsigned char *out) {
    RunList part = runs_slice(l, off, n);
    int ok = runs_total(&part) == n;
    for (size_t i=0; ok && i<part.count; i++) {
        size_t bytes = (size_t)part.items[i].n*BS;
        unsigned char *d = image_read(img, part.items[i].sec*BS, bytes);
        memcpy(out, d, bytes);
        free(d);
        out += bytes;
    }
    runs_free(&part);
    return ok;
}

UnitState unit_state(const unsigned char *b, size_t len) {
    size_t packets = len/PKT, sync = 0;
    for (size_t i=0;i<packets;i++) if (b[i*PKT+4] == 0x47) sync++;
    if (packets && sync == packets) return UNIT_CLEAR;
    size_t i = 0;
    while (i<len && !b[i]) i++;
    if (i == len) return UNIT_ZERO;
    if (b[4] == 0x47 && (b[0]>>6) == 3) return UNIT_ENCRYPTED;
    return UNIT_BAD;
}

int unit_same_seed(const unsigned char *a, const unsigned char *b) {
    return !((a[0]^b[0]) & 0x3F) && memcmp(a+1,b+1,15) == 0;
}

char stream_view_at(Image *img, const RunList *l, uint64_t off, uint64_t n) {
    unsigned char b[UNIT_BYTES];
    for (uint64_t k=0; k<VIEW_SCAN_UNITS && (k+1)*UNIT_SECTORS <= n; k++) {
        if (!runs_read(img, l, off+k*UNIT_SECTORS, UNIT_SECTORS, b)) return 0;
        if (unit_state(b,UNIT_BYTES) != UNIT_CLEAR) return 0;
        for (size_t p=0; p<UNIT_BYTES; p+=PKT) {
            int pid = ((b[p+5]&0x1F)<<8) | b[p+6];
            if (pid == PID_BASE) return 'B';
            if (pid == PID_DEP) return 'D';
        }
    }
    return 0;
}

ChunkState chunk_compare(Image *img, const RunList *s, uint64_t spos, const RunList *v, uint64_t vpos, uint64_t n, int full) {
    enum { BATCH = 128 };
    uint64_t units = n/UNIT_SECTORS;
    int senc=0, venc=0, sbad=0, vbad=0, conflict=0;
    if (!units || n%UNIT_SECTORS) return CHUNK_CONFLICT; /* not whole aligned units: cannot judge */
    uint64_t batch = full ? BATCH : 1;
    uint64_t steps = full ? (units+BATCH-1)/BATCH : units<COMPARE_UNITS ? units : COMPARE_UNITS;
    unsigned char *a = malloc((size_t)batch*UNIT_BYTES), *b = malloc((size_t)batch*UNIT_BYTES);
    if (!a || !b) udf_error("Out of memory.");
    for (uint64_t k=0;k<steps;k++) {
        uint64_t unit = full ? k*BATCH : steps>1 ? k*(units-1)/(steps-1) : 0;
        uint64_t count = units-unit<batch ? units-unit : batch;
        int ra=runs_read(img,s,spos+unit*UNIT_SECTORS,count*UNIT_SECTORS,a);
        int rb=runs_read(img,v,vpos+unit*UNIT_SECTORS,count*UNIT_SECTORS,b);
        if (!ra || !rb) { sbad|=!ra; vbad|=!rb; continue; }
        for (uint64_t i=0;i<count;i++) {
            const unsigned char *x=a+i*UNIT_BYTES, *y=b+i*UNIT_BYTES;
            UnitState sx=unit_state(x,UNIT_BYTES), sy=unit_state(y,UNIT_BYTES);
            if (sx != UNIT_CLEAR && sy != UNIT_CLEAR) sbad=vbad=1;
            else if (sx == UNIT_CLEAR && sy == UNIT_CLEAR) { if (memcmp(x,y,UNIT_BYTES)) conflict=1; }
            else if (sx == UNIT_ENCRYPTED && unit_same_seed(x,y)) senc=1;
            else if (sy == UNIT_ENCRYPTED && unit_same_seed(x,y)) venc=1;
            else if (sx != UNIT_CLEAR) sbad=1;
            else vbad=1;
        }
    }
    free(a); free(b);
    if (conflict) return CHUNK_CONFLICT;
    if ((sbad||senc) && (vbad||venc)) return CHUNK_BOTH_BAD;
    if (sbad) return CHUNK_SSIF_BAD;
    if (vbad) return CHUNK_VIEW_BAD;
    if (senc) return CHUNK_SSIF_ENCRYPTED;
    if (venc) return CHUNK_VIEW_ENCRYPTED;
    return CHUNK_SAME;
}

size_t chunk_decrypt(Image *img, const RunList *enc, uint64_t epos, const RunList *clear, uint64_t cpos, uint64_t n) {
    enum { BATCH = 64 };
    size_t replaced = 0;
    if (n % UNIT_SECTORS) udf_error("Encrypted block is not aligned to 6144 bytes.");
    unsigned char *a = malloc(BATCH*UNIT_BYTES), *b = malloc(BATCH*UNIT_BYTES);
    if (!a || !b) udf_error("Out of memory.");
    for (uint64_t at=0; at<n; at+=BATCH*UNIT_SECTORS) {
        uint64_t len = n-at < BATCH*UNIT_SECTORS ? n-at : BATCH*UNIT_SECTORS;
        if (!runs_read(img,enc,epos+at,len,a) || !runs_read(img,clear,cpos+at,len,b))
            udf_error("Encrypted block cannot be read.");
        for (uint64_t k=0;k<len;k+=UNIT_SECTORS) {
            unsigned char *x=a+k*BS, *y=b+k*BS;
            if (!memcmp(x,y,UNIT_BYTES)) continue;
            if (unit_state(x,UNIT_BYTES)!=UNIT_ENCRYPTED || unit_state(y,UNIT_BYTES)!=UNIT_CLEAR || !unit_same_seed(x,y))
                udf_error("The decrypted copy does not match the encrypted block.");
            for (int i=0;i<UNIT_SECTORS;i++) {
                uint64_t sec = 0;
                if (!runs_sector(enc,epos+at+k+i,&sec)) udf_error("Encrypted block cannot be located.");
                image_put(img,sec,y+i*BS);
                replaced++;
            }
        }
    }
    free(a); free(b);
    return replaced;
}
