#include "check.h"
#include "stream.h"
#include <stdlib.h>
#include <string.h>
#include <io.h>

#define PROBES 128
#define CONTENT_PROBES 16
#define MAX_FILES 200000

static void *grow(void *p, size_t count, size_t *cap, size_t size) {
    if (count < *cap) return p;
    *cap = *cap ? *cap*2 : 64;
    p = realloc(p, *cap*size);
    if (!p) udf_error("Out of memory.");
    return p;
}

/* ------------------------------------------------------------------ */
/* Image checks                                                        */
/* ------------------------------------------------------------------ */

typedef struct { uint64_t sec; size_t file; UnitState state; } Probe;
typedef struct { char name[64]; RunList runs; uint64_t units, start; int hits; } Stream;

static int probe_cmp(const void *a, const void *b) {
    uint64_t x=((const Probe*)a)->sec, y=((const Probe*)b)->sec;
    return (x>y)-(x<y);
}

static const char *const damage_text[]={NULL,
    "of the stream data is still encrypted",
    "of the stream data is missing (filled with zeros)",
    "of the stream data is not a valid transport stream"};

static void read_all(Image *img, Stream *st, size_t count, uint64_t total, Report *rep) {
    enum { BATCH = 256 };
    unsigned char *b = malloc(BATCH*UNIT_BYTES);
    if (!b) udf_error("Out of memory.");
    uint64_t bad[UNIT_BAD+1]={0}, done=0;
    int show=_isatty(_fileno(stderr)), last=-1;
    for (size_t f=0;f<count;f++) {
        for (uint64_t at=0;at<st[f].units;at+=BATCH) {
            uint64_t n=st[f].units-at<BATCH ? st[f].units-at : BATCH;
            if (!runs_read(img,&st[f].runs,at*UNIT_SECTORS,n*UNIT_SECTORS,b)) udf_error("%s cannot be read.",st[f].name);
            for (uint64_t i=0;i<n;i++) {
                UnitState s=unit_state(b+i*UNIT_BYTES,UNIT_BYTES);
                bad[s]++;
                if (s!=UNIT_CLEAR) st[f].hits=1;
            }
            done+=n;
            if (show && (int)(done*100/total)!=last) fprintf(stderr,"\rReading all stream data: %d%% ",last=(int)(done*100/total));
        }
    }
    if (show) fprintf(stderr,"\r%40s\r","");
    for (int k=UNIT_ENCRYPTED;k<=UNIT_BAD;k++) {
        double size=(double)bad[k]*UNIT_BYTES;
        if (bad[k]) report_finding(rep,SEV_LOST,"%.2f %s (%.3g%%) %s",size>=1<<30?size/(1<<30):size>=1<<20?size/(1<<20):size/1024,
                                   size>=1<<30?"GiB":size>=1<<20?"MiB":"KiB",100.0*(double)bad[k]/(double)total,damage_text[k]);
    }
    free(b);
}

static void sample(Image *img, Stream *st, size_t count, uint64_t total, Report *rep) {
    Probe p[PROBES]; size_t np=0, f=0;
    int bad[UNIT_BAD+1]={0};
    size_t want = total<PROBES ? (size_t)total : PROBES;
    for (size_t i=0;i<want;i++) {
        uint64_t unit = (uint64_t)(((double)i+0.5)*(double)total/(double)want);
        while (f+1<count && st[f+1].start<=unit) f++;
        uint64_t off=(unit-st[f].start)*UNIT_SECTORS;
        p[np].file=f; p[np].sec=off; np++;
    }
    /* `sec` holds the file offset so far; read in disc order. */
    uint64_t offs[PROBES];
    for (size_t i=0;i<np;i++) {
        uint64_t off=p[i].sec, sec=0;
        runs_sector(&st[p[i].file].runs,off,&sec);
        offs[i]=off; p[i].sec=sec; p[i].state=(UnitState)i; /* keep the slot */
    }
    qsort(p,np,sizeof(Probe),probe_cmp);
    for (size_t i=0;i<np;i++) {
        unsigned char b[UNIT_BYTES];
        size_t slot=(size_t)p[i].state;
        p[i].state = runs_read(img,&st[p[i].file].runs,offs[slot],UNIT_SECTORS,b) ? unit_state(b,UNIT_BYTES) : UNIT_BAD;
        bad[p[i].state]++;
        if (p[i].state!=UNIT_CLEAR) st[p[i].file].hits++;
    }
    for (int k=UNIT_ENCRYPTED;k<=UNIT_BAD;k++)
        if (bad[k]) report_finding(rep,SEV_LOST,"About %d%% %s",(int)((100*bad[k]+np/2)/np)?(int)((100*bad[k]+np/2)/np):1,damage_text[k]);
}

static void check_streams(Udf *u, DirList *dir, int all, Report *rep) {
    Stream *st=NULL; size_t count=0, cap=0; uint64_t total=0;
    for (size_t i=0;i<dir->count;i++) {
        const char *dot = strrchr(dir->items[i].name,'.');
        if (dir->items[i].isdir || !dot || strcasecmp(dot,".M2TS")) continue;
        Node *n = udf_load(u, dir->items[i].ref, dir->items[i].lbn, dir->items[i].name);
        RunList r;
        if (n->ftype != UDF_FT_REALTIME) rep->plain_streams++;
        if (n->info >= UNIT_BYTES && runs_of(u,n,&r)) {
            st = grow(st,count,&cap,sizeof(Stream));
            Stream *s=&st[count++];
            memset(s,0,sizeof(*s));
            snprintf(s->name,sizeof(s->name),"%.63s",n->name);
            s->runs=r; s->units=n->info/UNIT_BYTES; s->start=total;
            total += s->units;
        }
        node_free(n);
    }
    if (total && all) read_all(u->img,st,count,total,rep);
    else sample(u->img,st,count,total,rep);
    for (size_t i=0;i<count;i++) {
        if (st[i].hits) report_say(rep,"   Damaged stream file: %s",st[i].name);
        runs_free(&st[i].runs);
    }
    free(st);
}

void check_image(Udf *u, DirList *streams, ReadLevel level, Report *rep) {
    uint64_t n = u->img->size/BS;
    for (int i=0;i<16;i++)
        if (u->pd_valid[i] && (uint64_t)u->pd_start[i]+u->pd_length[i] > n)
            report_finding(rep,SEV_LOST,"The image is cut off: %llu sectors are missing at the end",
                           (unsigned long long)((uint64_t)u->pd_start[i]+u->pd_length[i]-n));
    int anchors = 0;
    uint64_t at[3] = {256, n>=257?n-257:0, n?n-1:0};
    for (int i=0;i<3;i++) {
        unsigned char *b=image_sector(u->img,at[i]);
        if (tag_id(b)==2 && u32(b,12)==at[i]) anchors++;
        free(b);
    }
    if (anchors < 2)
        report_finding(rep,SEV_COMPAT,"Only one volume anchor is left; some players need the one at the end of the image");
    if (level!=READ_NONE) check_streams(u,streams,level==READ_ALL,rep);
}

/* ------------------------------------------------------------------ */
/* Independent verification                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    uint64_t info;
    int readable, isdir;
    Extent *ex; size_t ex_count;   /* NULL if embedded or not fully recorded */
    unsigned char *data; size_t data_len; /* raw descriptors of all other files */
} FileRec;
struct FileMap { FileRec *items; size_t count, cap; };

static Node *try_load(Udf *u, const DirEntry *e) {
    ErrCtx *saved=g_err, local; Node *volatile n=NULL;
    g_err=&local;
    if (!setjmp(local.jb)) n=udf_load(u,e->ref,e->lbn,e->name);
    g_err=saved;
    return n;
}

static void walk(Udf *u, Node *dir, const char *prefix, int depth, FileMap *m) {
    if (depth>32) udf_error("Directory tree is too deep.");
    DirList l=udf_listdir(u,dir);
    for (size_t i=0;i<l.count;i++) {
        if (m->count>=MAX_FILES) udf_error("Too many files.");
        size_t len=strlen(prefix)+strlen(l.items[i].name)+2;
        char *path=malloc(len);
        if (!path) udf_error("Out of memory.");
        snprintf(path,len,"%s/%s",prefix,l.items[i].name);
        Node *n=try_load(u,&l.items[i]);
        m->items=grow(m->items,m->count,&m->cap,sizeof(FileRec));
        FileRec *r=&m->items[m->count++];
        memset(r,0,sizeof(*r));
        r->path=path; r->isdir=l.items[i].isdir; r->readable=n!=NULL;
        if (!n) continue;
        r->info=n->info;
        if (n->alloc<=1) r->ex=extents_of(u,n,&r->ex_count);
        if (!r->ex || n->alloc>1) {
            r->data=malloc(n->adbytes_len?n->adbytes_len:1);
            if (!r->data) udf_error("Out of memory.");
            memcpy(r->data,n->adbytes,n->adbytes_len); r->data_len=n->adbytes_len;
        }
        if (r->isdir) walk(u,n,path,depth+1,m);
        node_free(n);
    }
    free(l.items);
}

static int rec_cmp(const void *a, const void *b) { return strcmp(((const FileRec*)a)->path,((const FileRec*)b)->path); }

FileMap *filemap_create(Udf *u) {
    FileMap *m=calloc(1,sizeof(FileMap));
    if (!m) udf_error("Out of memory.");
    Node *root=udf_load(u,u->root_ref,u->root_lbn,"/");
    walk(u,root,"",0,m);
    node_free(root);
    qsort(m->items,m->count,sizeof(FileRec),rec_cmp);
    return m;
}

void filemap_free(FileMap *m) {
    if (!m) return;
    for (size_t i=0;i<m->count;i++) { free(m->items[i].path); free(m->items[i].ex); free(m->items[i].data); }
    free(m->items); free(m);
}

static int rec_equal(const FileRec *a, const FileRec *b) {
    if (a->info!=b->info || a->readable!=b->readable || a->isdir!=b->isdir ||
        a->ex_count!=b->ex_count || !a->ex!=!b->ex || a->data_len!=b->data_len) return 0;
    for (size_t i=0;i<a->ex_count;i++)
        if (a->ex[i].ref!=b->ex[i].ref || a->ex[i].lbn!=b->ex[i].lbn || a->ex[i].len!=b->ex[i].len) return 0;
    return !a->data_len || memcmp(a->data,b->data,a->data_len)==0;
}

int filemap_equal(const FileMap *a, const FileMap *b, char *why, size_t whysize) {
    if (a->count!=b->count) { snprintf(why,whysize,"the number of files differs"); return 0; }
    for (size_t i=0;i<a->count;i++)
        if (strcmp(a->items[i].path,b->items[i].path) || !rec_equal(&a->items[i],&b->items[i])) {
            snprintf(why,whysize,"%s differs",b->items[i].path); return 0;
        }
    return 1;
}

static RunList rec_runs(Udf *u, const FileRec *r, int *ok) {
    RunList l; memset(&l,0,sizeof(l)); *ok=r->ex!=NULL;
    for (size_t i=0;*ok && i<r->ex_count;i++) {
        uint64_t sec=udf_sector_of(u,r->ex[i].ref,r->ex[i].lbn,0), n=(r->ex[i].len+BS-1)/BS;
        if ((sec+n)*BS > u->img->size) *ok=0;
        else runs_push(&l,sec,n);
    }
    return l;
}

/* Everything readable in the old file must still be there in the new one. */
static void check_content(Image *before, Udf *ub, const FileRec *old, Udf *ua, const FileRec *new, int full) {
    int okb, oka;
    if (new->info < old->info) udf_error("Verification failed: %s would lose data.",old->path);
    RunList a=rec_runs(ub,old,&okb), b=rec_runs(ua,new,&oka);
    if (!oka || runs_total(&b)!=(new->info+BS-1)/BS)
        udf_error("Verification failed: %s would not be readable.",new->path);
    uint64_t units=okb ? old->info/UNIT_BYTES : 0;
    enum { BATCH = 128 };
    uint64_t batch=full ? BATCH : 1;
    uint64_t steps=full ? (units+BATCH-1)/BATCH : units<CONTENT_PROBES ? units : CONTENT_PROBES;
    unsigned char *x=malloc((size_t)batch*UNIT_BYTES), *y=malloc((size_t)batch*UNIT_BYTES);
    if (!x || !y) udf_error("Out of memory.");
    for (uint64_t i=0;i<steps;i++) {
        uint64_t at=full ? i*BATCH : steps>1 ? i*(units-1)/(steps-1) : 0;
        uint64_t n=units-at<batch ? units-at : batch;
        if (!runs_read(before,&a,at*UNIT_SECTORS,n*UNIT_SECTORS,x)) continue;
        int same=runs_read(ua->img,&b,at*UNIT_SECTORS,n*UNIT_SECTORS,y);
        for (uint64_t k=0;k<n;k++) {
            if (same && !memcmp(x+k*UNIT_BYTES,y+k*UNIT_BYTES,UNIT_BYTES)) continue;
            if (unit_state(x+k*UNIT_BYTES,UNIT_BYTES)==UNIT_CLEAR)
                udf_error("Verification failed: %s would change readable data at sector %llu of the file.",new->path,(unsigned long long)(at+k)*UNIT_SECTORS);
        }
    }
    free(x); free(y);
    runs_free(&a); runs_free(&b);
}

static int run_cmp(const void *a, const void *b) {
    uint64_t x=((const Run*)a)->sec, y=((const Run*)b)->sec;
    return (x>y)-(x<y);
}

void check_staged(const char *path, Udf *staged, const FileMap *after, int full, Report *rep) {
    Image *before=image_open(path);
    Udf *ub=udf_create(before);
    FileMap *m=filemap_create(ub);
    if (m->count!=after->count) udf_error("Verification failed: the directory tree would change.");
    RunList used; memset(&used,0,sizeof(used));
    for (size_t i=0;i<m->count;i++) {
        const FileRec *o=&m->items[i], *n=&after->items[i];
        if (strcmp(o->path,n->path)) udf_error("Verification failed: the directory tree would change.");
        if (!o->isdir) {
            int ok; RunList r=rec_runs(ub,o,&ok);
            for (size_t k=0;ok && k<r.count;k++) {
                /* not runs_push: these must stay separate intervals */
                used.items=grow(used.items,used.count,&used.cap,sizeof(Run));
                used.items[used.count++]=r.items[k];
            }
            runs_free(&r);
        }
        if (rec_equal(o,n)) continue;
        const char *base=strrchr(o->path,'/')+1;
        int expected=0;
        for (size_t k=0;k<rep->fixed_count;k++) if (!strcasecmp(rep->fixed[k],base)) expected=1;
        if (!expected) udf_error("Verification failed: %s is not part of the repair but would change.",o->path);
        check_content(before,ub,o,staged,n,full);
    }
    /* Merge the intervals, then look for staged sectors that hit file data. */
    if (used.count) qsort(used.items,used.count,sizeof(Run),run_cmp);
    size_t w=0;
    for (size_t i=0;i<used.count;i++) {
        Run r=used.items[i];
        if (w && r.sec<=used.items[w-1].sec+used.items[w-1].n) {
            uint64_t end=r.sec+r.n, last=used.items[w-1].sec+used.items[w-1].n;
            if (end>last) used.items[w-1].n=end-used.items[w-1].sec;
        } else used.items[w++]=r;
    }
    for (size_t i=0;i<staged->img->pending_count;i++) {
        uint64_t sec=staged->img->pending[i].sec;
        size_t lo=0, hi=w;
        while (lo<hi) { size_t mid=(lo+hi)/2; if (used.items[mid].sec<=sec) lo=mid+1; else hi=mid; }
        if (!lo || sec>=used.items[lo-1].sec+used.items[lo-1].n) continue;
        /* Only encrypted data may be replaced, never a readable stream sector. */
        unsigned char *b=image_sector(before,sec);
        int clear=0;
        for (int first=4;first<PKT;first+=64) { /* packet phase of the sector within its unit */
            int o=first;
            while (o<BS && b[o]==0x47) o+=PKT;
            if (o>=BS) clear=1;
        }
        free(b);
        if (!rep->decrypted || clear)
            udf_error("Verification failed: sector %llu holds file data and would be overwritten.",(unsigned long long)sec);
    }
    runs_free(&used); filemap_free(m); udf_destroy(ub); image_close(before);
}
