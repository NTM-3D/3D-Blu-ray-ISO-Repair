#include "udf.h"

#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <io.h>
#include <errno.h>
#include <fcntl.h>
#include <share.h>
#include <sys/stat.h>

ErrCtx *g_err = NULL;
static void udf_setup_meta(Udf *u);

static void *xmalloc(size_t n) {
    void *volatile p = malloc(n ? n : 1);
    if (!p) { udf_error("Out of memory."); }
    return (void *)p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { udf_error("Out of memory."); }
    return q;
}

void udf_error(const char *fmt, ...) {
    va_list ap;
    if (g_err) {
        va_start(ap, fmt);
        vsnprintf(g_err->msg, sizeof(g_err->msg), fmt, ap);
        va_end(ap);
        longjmp(g_err->jb, 1);
    }
    va_start(ap, fmt);
    va_end(ap);
    exit(1);
}

/* endian helpers */
uint16_t u16(const unsigned char *b, size_t o){ return (uint16_t)(b[o] | (b[o+1]<<8)); }
uint32_t u32(const unsigned char *b, size_t o){ return (uint32_t)(b[o] | (b[o+1]<<8) | (b[o+2]<<16) | (b[o+3]<<24)); }
uint64_t u64(const unsigned char *b, size_t o){ uint64_t v=0; for(int i=7;i>=0;i--) v=(v<<8)|b[o+i]; return v; }
uint16_t b16(const unsigned char *b, size_t o){ return (uint16_t)((b[o]<<8)|b[o+1]); }
uint32_t b32(const unsigned char *b, size_t o){ return (uint32_t)((b[o]<<24)|(b[o+1]<<16)|(b[o+2]<<8)|b[o+3]); }

void seal(unsigned char *buf, size_t crclen) {
    /* crc_hqx */
    uint16_t crc = 0;
    for (size_t i=0;i<crclen;i++) {
        crc ^= (uint16_t)(buf[16+i] << 8);
        for (int k=0;k<8;k++) {
            if (crc & 0x8000) crc = (uint16_t)((crc<<1)^0x1021);
            else crc = (uint16_t)(crc<<1);
        }
    }
    buf[8] = (unsigned char)(crc & 0xFF);
    buf[9] = (unsigned char)(crc >> 8);
    /* crc length at 10 */
    buf[10] = (unsigned char)(crclen & 0xFF);
    buf[11] = (unsigned char)(crclen >> 8);
    buf[4]=0;
    uint8_t chk=0;
    for (int i=0;i<4;i++) chk += buf[i];
    for (int i=5;i<16;i++) chk += buf[i];
    buf[4]=chk;
}

/* Image */
static Image *g_images;
Image *image_open(const char *path) {
    Image *img = xmalloc(sizeof(Image));
    memset(img,0,sizeof(Image));
    img->path = strdup(path);
    img->f = fopen(path, "rb");
    img->next = g_images;
    g_images = img;
    if (!img->f) { udf_error("Cannot open %s", path); }
    if (_fseeki64(img->f, 0, SEEK_END) != 0) udf_error("Cannot determine image size.");
    long long length = _ftelli64(img->f);
    if (length < 0) udf_error("Cannot determine image size.");
    img->orig_size = (uint64_t)length;
    img->size = img->orig_size;
    return img;
}

void image_close(Image *img) {
    if (!img) return;
    Image **p = &g_images;
    while (*p && *p != img) p = &(*p)->next;
    if (*p) *p = img->next;
    if (img->f) fclose(img->f);
    free(img->pending);
    free(img->index);
    free(img->cache);
    free(img->cache_tag);
    free(img->path);
    free(img);
}

void image_close_all(void) {
    while (g_images) image_close(g_images);
}

void image_grow(Image *img, uint64_t new_size) {
    if (new_size > img->size) img->size = new_size;
}

static size_t index_slot(const Image *img, uint64_t sec) {
    size_t mask = img->index_cap - 1;
    size_t h = (size_t)((sec * 0x9E3779B97F4A7C15ULL) >> 20) & mask;
    while (img->index[h] && img->pending[img->index[h]-1].sec != sec) h = (h+1) & mask;
    return h;
}

static void index_rebuild(Image *img) {
    size_t cap = 256;
    while (cap < img->pending_count * 4) cap *= 2;
    free(img->index);
    img->index = NULL;
    img->index = xmalloc(cap*sizeof(uint32_t));
    memset(img->index,0,cap*sizeof(uint32_t));
    img->index_cap = cap;
    for (size_t i=0;i<img->pending_count;i++)
        img->index[index_slot(img, img->pending[i].sec)] = (uint32_t)i+1;
}

static PendingSec *find_pending(Image *img, uint64_t sec) {
    if (!img->pending_count) return NULL;
    uint32_t v = img->index[index_slot(img, sec)];
    return v ? &img->pending[v-1] : NULL;
}

unsigned char *image_read(Image *img, uint64_t off, size_t n) {
    unsigned char *d = xmalloc(n);
    size_t expected = off < img->orig_size
        ? (size_t)((img->orig_size - off < n) ? img->orig_size - off : n) : 0;
    if (expected && (_fseeki64(img->f, (long long)off, SEEK_SET) != 0 ||
                     fread(d,1,expected,img->f) != expected)) {
        free(d);
        udf_error("Cannot read image at byte offset %llu.", (unsigned long long)off);
    }
    if (expected < n) memset(d+expected,0,n-expected);
    if (img->pending_count) {
        uint64_t first = off / BS;
        uint64_t last = (off + (n?n:1) - 1) / BS;
        for (uint64_t sec=first; sec<=last; sec++) {
            PendingSec *p = find_pending(img, sec);
            if (p) {
                uint64_t s = (sec*BS > off) ? sec*BS : off;
                uint64_t e = ((sec+1)*BS < off+n) ? (sec+1)*BS : (off+n);
                if (s < e) memcpy(d + (s-off), p->data + (s - sec*BS), (size_t)(e-s));
            }
        }
    }
    return d;
}

#define CACHE_LINES 256
#define CACHE_BYTES (32*BS)

/* Metadata is read one sector at a time, so fetch it in larger pieces. */
unsigned char *image_sector(Image *img, uint64_t sec) {
    uint64_t line = sec / (CACHE_BYTES/BS);
    if (find_pending(img, sec) || (line+1)*CACHE_BYTES > img->orig_size)
        return image_read(img, sec*BS, BS);
    if (!img->cache) {
        img->cache = xmalloc((size_t)CACHE_LINES*CACHE_BYTES);
        img->cache_tag = xmalloc(CACHE_LINES*sizeof(uint64_t));
        memset(img->cache_tag,0,CACHE_LINES*sizeof(uint64_t));
    }
    size_t slot = (size_t)(line % CACHE_LINES);
    unsigned char *data = img->cache + slot*CACHE_BYTES;
    if (img->cache_tag[slot] != line+1) {
        img->cache_tag[slot] = 0;
        if (_fseeki64(img->f, (long long)(line*CACHE_BYTES), SEEK_SET) != 0 ||
            fread(data,1,CACHE_BYTES,img->f) != CACHE_BYTES)
            return image_read(img, sec*BS, BS);
        img->cache_tag[slot] = line+1;
    }
    unsigned char *out = xmalloc(BS);
    memcpy(out, data + (sec % (CACHE_BYTES/BS))*BS, BS);
    return out;
}

void image_put(Image *img, uint64_t sec, const unsigned char *data) {
    if ((sec+1)*BS > img->size) img->size = (sec+1)*BS;
    PendingSec *p = find_pending(img, sec);
    if (!p) {
        if (img->pending_count == img->pending_cap) {
            img->pending_cap = img->pending_cap ? img->pending_cap*2 : 64;
            img->pending = xrealloc(img->pending, img->pending_cap*sizeof(PendingSec));
        }
        p = &img->pending[img->pending_count++];
        p->sec = sec;
        if (img->pending_count*2 > img->index_cap) index_rebuild(img);
        else img->index[index_slot(img, sec)] = (uint32_t)img->pending_count;
    }
    memcpy(p->data, data, BS);
}

void image_snapshot(Image *img, ImageSnap *snap) {
    snap->pending_count = img->pending_count;
    snap->pending_cap = img->pending_count;
    snap->size = img->size;
    snap->pending = NULL;
    if (img->pending_count) {
        snap->pending = xmalloc(img->pending_count*sizeof(PendingSec));
        memcpy(snap->pending, img->pending, img->pending_count*sizeof(PendingSec));
    }
}

void image_restore(Image *img, ImageSnap *snap) {
    free(img->pending);
    img->pending = snap->pending;
    img->pending_count = snap->pending_count;
    img->pending_cap = snap->pending_cap;
    img->size = snap->size;
    snap->pending = NULL;
    snap->pending_count = snap->pending_cap = 0;
    index_rebuild(img);
}

static int pending_cmp(const void *a, const void *b) {
    uint64_t x = ((const PendingSec*)a)->sec, y = ((const PendingSec*)b)->sec;
    return (x>y) - (x<y);
}

static uint64_t sector_hash(const unsigned char *data) { /* FNV-1a */
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i=0;i<BS;i++) h = (h ^ data[i]) * 0x100000001B3ULL;
    return h;
}

/* Reads a sector of a file; anything beyond `size` reads as zero. */
static int read_original(FILE *f, uint64_t size, uint64_t sec, unsigned char *out) {
    memset(out,0,BS);
    if (sec > UINT64_MAX/BS || sec*BS >= size) return 1;
    size_t want = size - sec*BS < BS ? (size_t)(size - sec*BS) : BS;
    return _fseeki64(f, (long long)(sec*BS), SEEK_SET) == 0 && fread(out,1,want,f) == want;
}

int image_apply(Image *img) {
    char jpath[4096];
    int path_len = snprintf(jpath, sizeof(jpath), "%s.udffix-undo", img->path);
    if (path_len < 0 || (size_t)path_len >= sizeof(jpath) || img->pending_count > UINT32_MAX)
        udf_error("Cannot create undo journal: path or sector count is too large.");
    FILE *rw = fopen(img->path, "r+b");
    if (!rw) udf_error("Cannot open %s for writing.", img->path);
    fclose(img->f);
    img->f = rw;
    int fd = -1;
    if (_sopen_s(&fd, jpath, _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                 _SH_DENYRW, _S_IREAD | _S_IWRITE) != 0)
        udf_error("Cannot create undo journal (%s); it may already exist.", jpath);
    FILE *j = _fdopen(fd, "wb");
    if (!j) { _close(fd); remove(jpath); udf_error("Cannot open undo journal."); }
    qsort(img->pending, img->pending_count, sizeof(PendingSec), pending_cmp);
    index_rebuild(img);
    /* magic, original size (8), repaired size (8), count (4), then per sector:
       number (8), hash of the repaired content (8), original content */
    uint32_t cnt = (uint32_t)img->pending_count;
    int ok = fwrite(JOURNAL_MAGIC,1,8,j) == 8 && fwrite(&img->orig_size,1,8,j) == 8 &&
             fwrite(&img->size,1,8,j) == 8 && fwrite(&cnt,1,4,j) == 4;
    for (size_t i=0; ok && i<img->pending_count; i++) {
        uint64_t sec = img->pending[i].sec, hash = sector_hash(img->pending[i].data);
        unsigned char old[BS];
        ok = read_original(img->f, img->orig_size, sec, old) &&
             fwrite(&sec,1,8,j) == 8 && fwrite(&hash,1,8,j) == 8 && fwrite(old,1,BS,j) == BS;
    }
    if (ok) ok = fflush(j) == 0 && _commit(_fileno(j)) == 0;
    if (fclose(j) != 0) ok = 0;
    if (!ok) {
        /* The image is still untouched, so an incomplete journal has no use. */
        remove(jpath);
        udf_error("Cannot write the undo journal; the image was not changed.");
    }
    /* write pending */
    for (size_t i=0;i<img->pending_count;i++) {
        if (_fseeki64(img->f, (long long)(img->pending[i].sec*BS), SEEK_SET) != 0 ||
            fwrite(img->pending[i].data,1,BS,img->f) != BS)
            udf_error("Cannot write image sector %llu; the undo journal has been retained.",
                      (unsigned long long)img->pending[i].sec);
    }
    if (fflush(img->f) != 0 || _commit(_fileno(img->f)) != 0) {
        udf_error("Cannot flush repaired image to disk.");
    }
    int n = (int)img->pending_count;
    img->pending_count = 0;
    if (img->cache_tag) memset(img->cache_tag,0,CACHE_LINES*sizeof(uint64_t));
    return n;
}

int image_undo(const char *path) {
    char jpath[4096];
    char done[4096];
    int jl = snprintf(jpath, sizeof(jpath), "%s.udffix-undo", path);
    int dl = snprintf(done, sizeof(done), "%s.udffix-undo.done", path);
    if (jl < 0 || dl < 0 || (size_t)jl >= sizeof(jpath) || (size_t)dl >= sizeof(done))
        udf_error("Cannot undo: journal path is too long.");
    struct _stat64 st;
    if (_stat64(done, &st) == 0)
        udf_error("Previous undo journal exists (%s); archive it before undoing.", done);
    if (errno != ENOENT) udf_error("Cannot check previous undo journal (%s).", done);
    FILE *j = fopen(jpath, "rb");
    if (!j) { udf_error("No undo journal found (%s).", jpath); }
    char magic[8];
    int v1 = 0;
    if (fread(magic,1,8,j)!=8 || (memcmp(magic,JOURNAL_MAGIC,8)!=0 &&
                                  !(v1 = memcmp(magic,JOURNAL_MAGIC_V1,8)==0))) {
        fclose(j); udf_error("Journal has invalid magic signature.");
    }
    uint64_t orig_size, new_size = 0; uint32_t n;
    if (fread(&orig_size,1,8,j)!=8 || (!v1 && fread(&new_size,1,8,j)!=8) || fread(&n,1,4,j)!=4) {
        fclose(j);
        udf_error("Journal is truncated.");
    }
    typedef struct { uint64_t sec, hash; unsigned char data[BS]; } Rec;
    long long jpos = _ftelli64(j);
    _fseeki64(j, 0, SEEK_END);
    long long jend = _ftelli64(j);
    _fseeki64(j, jpos, SEEK_SET);
    if (jend < jpos || (uint64_t)n > (uint64_t)(jend-jpos)/((v1?8:16)+BS)) {
        fclose(j);
        udf_error("Journal is truncated.");
    }
    Rec *recs = xmalloc((size_t)n*sizeof(Rec));
    for (uint32_t i=0;i<n;i++) {
        recs[i].hash = 0;
        if (fread(&recs[i].sec,1,8,j)!=8 || (!v1 && fread(&recs[i].hash,1,8,j)!=8) ||
            fread(recs[i].data,1,BS,j)!=BS) { fclose(j); udf_error("Journal is truncated."); }
    }
    fclose(j);
    FILE *f = fopen(path, "r+b");
    if (!f) { udf_error("Cannot open ISO."); }
    /* Every journaled sector must hold either the repaired or, after an
       interrupted run, still the original content. Otherwise the journal
       belongs to a different image. */
    _fseeki64(f, 0, SEEK_END);
    uint64_t cur_size = (uint64_t)_ftelli64(f);
    int match = cur_size >= orig_size && (v1 || cur_size <= new_size);
    for (uint32_t i=0; match && !v1 && i<n; i++) {
        unsigned char cur[BS];
        match = read_original(f, cur_size, recs[i].sec, cur) &&
                (sector_hash(cur) == recs[i].hash || memcmp(cur,recs[i].data,BS) == 0);
    }
    if (!match) {
        fclose(f);
        udf_error("The undo journal does not belong to this image, or the image was changed since. Nothing was restored.");
    }
    if (v1) printf("Note: this journal was written by an older version and cannot be matched to the image.\n");
    for (uint32_t i=0;i<n;i++) {
        if (recs[i].sec <= UINT64_MAX / BS && recs[i].sec*BS < orig_size) {
            if (_fseeki64(f, (long long)(recs[i].sec*BS), SEEK_SET) != 0 ||
                fwrite(recs[i].data,1,BS,f) != BS) {
                fclose(f);
                udf_error("Cannot restore image sector %llu; the undo journal has been retained.",
                          (unsigned long long)recs[i].sec);
            }
        }
    }
    if (fflush(f) != 0) { fclose(f); udf_error("Cannot flush restored image to disk."); }
    if (_chsize_s(_fileno(f), (long long)orig_size) != 0) { fclose(f); udf_error("Cannot restore image size."); }
    if (_commit(_fileno(f)) != 0) { fclose(f); udf_error("Cannot flush restored image to disk."); }
    fclose(f);
    free(recs);
    /* rename journal to .done */
    if (rename(jpath, done) != 0) {
        udf_error("Image restored, but the undo journal could not be renamed; it has been retained.");
    }
    return (int)n;
}

/* UDF creation */
static void add_pd_sector(Udf *u, uint64_t sec) {
    if (u->pd_sectors_count == u->pd_sectors_cap) {
        u->pd_sectors_cap = u->pd_sectors_cap ? u->pd_sectors_cap*2 : 64;
        u->pd_sectors = xrealloc(u->pd_sectors, u->pd_sectors_cap*sizeof(uint64_t));
    }
    u->pd_sectors[u->pd_sectors_count++] = sec;
}

int tag_id(const unsigned char *b) {
    if (!b) return 0;
    /* need at least 16 */
    uint8_t chk = 0;
    for (int i=0;i<4;i++) chk += b[i];
    for (int i=5;i<16;i++) chk += b[i];
    if (chk != b[4]) return 0;
    uint16_t tid = u16(b,0);
    return tid ? tid : 0;
}

Udf *udf_create(Image *img) {
    Udf *u = xmalloc(sizeof(Udf));
    memset(u,0,sizeof(Udf));
    u->img = img;
    u->learned_aed_ref = -1;
    /* parse VDS */
    uint64_t n = img->size / BS;
    unsigned char *avdp = NULL;
    for (int s_idx=0; s_idx<3; s_idx++) {
        uint64_t s = (s_idx==0)?256 : (s_idx==1)? (n>=257? n-257:0) : (n? n-1:0);
        if (s < n) {
            unsigned char *b = image_sector(img, s);
            if (tag_id(b)==2 && u32(b,12)==s) { avdp=b; break; }
            free(b);
        }
    }
    if (!avdp) udf_error("No UDF anchor volume descriptor found. Is this a valid 3D Blu-ray ISO?");
    uint32_t mlen = u32(avdp,16);
    uint32_t mloc = u32(avdp,20);
    /* parse VDS at mloc */
    unsigned char *lvd = NULL;
    for (uint32_t i=0;i<(mlen+BS-1)/BS;i++) {
        unsigned char *b = image_sector(img, mloc+i);
        int tid = tag_id(b);
        if (tid==5) {
            int part = u16(b,22);
            if (part < 16) {
                u->pd_valid[part]=1;
                u->pd_start[part]=u32(b,188);
                u->pd_length[part]=u32(b,192);
            }
            add_pd_sector(u, mloc+i);
        } else if (tid==6) {
            lvd = b; /* keep */
        } else if (tid==8) {
            free(b);
            break;
        }
        if (tid!=6) free(b);
    }
    if (!lvd) udf_error("Volume descriptor sequence incomplete.");
    int any_pd = 0;
    for (int pi=0; pi<16; pi++) if (u->pd_valid[pi]) any_pd = 1;
    if (!any_pd) udf_error("Volume descriptor sequence incomplete.");
    /* reserve VDS */
    uint32_t rlen = u32(avdp,24);
    uint32_t rloc = u32(avdp,28);
    if (rlen && rloc) {
        for (uint32_t i=0;i<(rlen+BS-1)/BS;i++) {
            unsigned char *b = image_sector(img, rloc+i);
            if (tag_id(b)==5) add_pd_sector(u, rloc+i);
            free(b);
        }
    }
    /* check bs */
    if (u32(lvd,212) != BS) udf_error("Logical block size is not 2048.");
    u->integrity_len = u32(lvd,432);
    u->integrity_loc = u32(lvd,436);
    /* partition maps */
    /* parse at offset 440, count u32(lvd,268) */
    int nmaps = (int)u32(lvd,268);
    /* ensure maps array */
    u->maps_cap = nmaps+4;
    u->maps = xmalloc(u->maps_cap*sizeof(PartMap));
    memset(u->maps,0,u->maps_cap*sizeof(PartMap));
    u->maps_count=0;
    size_t off = 440;
    for (int mi=0; mi<nmaps; mi++) {
        if (off + 52 > BS) udf_error("Unsupported partition map (type %d).", (off < BS) ? lvd[off] : 0);
        int t = lvd[off];
        int l = lvd[off+1];
        if (t==1) {
            PartMap *m = &u->maps[u->maps_count++];
            memset(m,0,sizeof(PartMap));
            m->kind=0;
            m->part = u16(lvd, off+4);
        } else if (t==2 && l >= 64 && off + 64 <= BS && memcmp(lvd+off+5, "*UDF Metadata Partition", 23)==0) {
            PartMap *m = &u->maps[u->maps_count++];
            memset(m,0,sizeof(PartMap));
            m->kind=1;
            m->part = u16(lvd, off+38);
            m->meta = u32(lvd, off+40);
            m->mirror = u32(lvd, off+44);
            m->bitmap = u32(lvd, off+48);
            m->alloc_unit = u32(lvd, off+52);
            m->align_unit = u16(lvd, off+56);
            m->blocks=0;
            m->has_mirror_ext=0;
            m->phys_ref=-1;
        } else {
            udf_error("Unsupported partition map (type %d).", t);
        }
        if (l <= 0) udf_error("Unsupported partition map (type %d).", t);
        off += l;
    }
    free(avdp);
    /* setup meta */
    for (size_t i=0;i<u->maps_count;i++) {
        PartMap *m = &u->maps[i];
        if (m->kind!=1) continue;
        /* phys ref */
        int pref=-1;
        for (size_t j=0;j<u->maps_count;j++) {
            if (u->maps[j].kind==0 && u->maps[j].part==m->part) { pref=(int)j; break; }
        }
        if (pref<0) udf_error("Metadata partition refers to unknown partition %d.", m->part);
        m->phys_ref=pref;
        /* load meta file node */
        /* need udf_load, but udf_load uses u. We'll implement load after. For now store meta lbn; load later? */
        /* We'll load now by calling a helper after function definitions? Forward declare. */
    }
    /* We need parse fsd etc. But udf_load not yet defined. We'll define udf_load below and call setup in a second pass. */
    /* For simplicity, store and do setup after returning? Can't. We'll implement setup inline by duplicating load logic? */
    /* Instead, move _setup_meta to after udf_load definition: call a function. */
    /* We'll call udf_setup_meta(u) declared below. */
    udf_setup_meta(u);
    /* parse fsd */
    /* root_ref/lbn from LVD: u16(lvd,256), u32(lvd,252) */
    int ref = u16(lvd,256);
    uint32_t lbn = u32(lvd,252);
    uint64_t sec = udf_sector_of(u, ref, lbn, 0);
    int found=0;
    for (int i=0;i<8;i++) {
        unsigned char *b = image_sector(img, sec+i);
        if (tag_id(b)==256) {
            u->root_ref = u16(b,408);
            u->root_lbn = u32(b,404);
            found=1;
            free(b);
            break;
        }
        free(b);
    }
    if (!found) udf_error("File set descriptor not found.");
    free(lvd);
    return u;
}

/* Forward declarations for functions defined later in same file */
/* sector_of */
uint64_t udf_sector_of(Udf *u, int ref, uint32_t lbn, int mirror) {
    if (ref < 0 || (size_t)ref >= u->maps_count) udf_error("Partition reference %d does not exist.", ref);
    PartMap *m = &u->maps[ref];
    if (m->kind==0) {
        if (m->part >= 16 || !u->pd_valid[m->part]) udf_error("Bad physical partition.");
        return (uint64_t)u->pd_start[m->part] + lbn;
    }
    MetaExtentList *ext = mirror ? &m->mirror_ext : &m->ext;
    if (ext->count==0) udf_error("Metadata mirror not available.");
    uint32_t off = lbn;
    for (size_t i=0;i<ext->count;i++) {
        if (off < ext->nb[i]) {
            if (m->part >= 16 || !u->pd_valid[m->part]) udf_error("Bad partition.");
            return (uint64_t)u->pd_start[m->part] + ext->lbn[i] + off;
        }
        off -= ext->nb[i];
    }
    udf_error("Metadata block %u is outside the metadata partition.", lbn);
    return 0;
}

static void extent_list_from_node(Udf *u, Node *node, MetaExtentList *out) {
    (void)u;
    /* node already loaded; node.ads contains descriptors */
    /* Build extent list: for each ad type 0/1, (data_ref, lbn, len) but MetaExtentList here stores lbn,nb for metadata file extents (physical lbn,nb) */
    /* For metadata partition extent list, parse ads as (lbn, nb) in same partition */
    /* We'll handle in _setup_meta by reading node and using its ads: type 0/1 -> lbn, nb */
    /* This function assumes node->ads populated */
    out->count=0;
    for (size_t i=0;i<node->ads.count;i++) {
        Ad *ad = &node->ads.items[i];
        if (ad->type==0 || ad->type==1) {
            if (out->count == out->cap) {
                out->cap = out->cap ? out->cap*2 : 16;
                out->lbn = xrealloc(out->lbn, out->cap*sizeof(uint32_t));
                out->nb = xrealloc(out->nb, out->cap*sizeof(uint32_t));
            }
            out->lbn[out->count]=ad->lbn;
            out->nb[out->count]=(ad->len + BS -1)/BS;
            out->count++;
        }
    }
}

static Node *load_node(Udf *u, int ref, uint32_t lbn, const char *name);

static void udf_setup_meta(Udf *u) {
    for (size_t volatile i=0;i<u->maps_count;i++) {
        PartMap *m = &u->maps[i];
        if (m->kind!=1) continue;
        int pref=-1;
        for (size_t j=0;j<u->maps_count;j++) if (u->maps[j].kind==0 && u->maps[j].part==m->part) { pref=(int)j; break; }
        if (pref<0) udf_error("Metadata partition refers to unknown partition %d.", m->part);
        m->phys_ref=pref;
        /* load meta node */
        /* temporarily set name */
        Node *volatile node = load_node(u, pref, m->meta, "metadata");
        extent_list_from_node(u, node, &m->ext);
        m->blocks=0;
        for (size_t k=0;k<m->ext.count;k++) m->blocks += m->ext.nb[k];
        if (m->mirror != 0xFFFFFFFF) {
            ErrCtx *saved = g_err;
            ErrCtx local;
            Node *volatile mnode = NULL;
            int volatile loaded = 0;
            if (saved) {
                g_err = &local;
                if (setjmp(local.jb)==0) {
                    mnode = load_node(u, pref, m->mirror, "metadata-mirror");
                    loaded = 1;
                }
                g_err = saved;
            } else {
                mnode = load_node(u, pref, m->mirror, "metadata-mirror");
                loaded = 1;
            }
            if (loaded) {
                extent_list_from_node(u, mnode, &m->mirror_ext);
                m->has_mirror_ext=1;
                node_free(mnode);
            } else {
                m->has_mirror_ext=0;
            }
        } else {
            m->has_mirror_ext=0;
        }
        node_free(node);
    }
}

/* Need implement load_node before use; but called via udf_load public. We'll define udf_load below and make load_node alias. */
Node *udf_load(Udf *u, int ref, uint32_t lbn, const char *name) {
    return load_node(u, ref, lbn, name);
}
void node_free(Node *n) {
    if (!n) return;
    free(n->adbytes);
    free(n->ads.items);
    free(n->chain.items);
    free(n);
}

/* extents_of */
Extent *extents_of(Udf *u, Node *n, size_t *out_count) {
    if (!n) { *out_count=0; return NULL; }
    for (size_t i=0;i<n->ads.count;i++) if (n->ads.items[i].type != 0) { *out_count=0; return NULL; }
    Extent *e = xmalloc((n->ads.count?n->ads.count:1)*sizeof(Extent));
    for (size_t i=0;i<n->ads.count;i++) {
        int ref = n->ads.items[i].pref;
        if (ref == -1) {
            PartMap *m = &u->maps[n->ref];
            if (m->kind==1) ref = (n->ftype==4) ? n->ref : m->phys_ref;
            else ref = n->ref;
        }
        e[i].ref = ref;
        e[i].lbn = n->ads.items[i].lbn;
        e[i].len = n->ads.items[i].len;
    }
    *out_count = n->ads.count;
    return e;
}

void udf_destroy(Udf *u) {
    if (!u) return;
    for (size_t i=0;i<u->maps_count;i++) {
        free(u->maps[i].ext.lbn); free(u->maps[i].ext.nb);
        free(u->maps[i].mirror_ext.lbn); free(u->maps[i].mirror_ext.nb);
        free(u->maps[i].used);
    }
    free(u->maps);
    free(u->pd_sectors);
    free(u);
}

void udf_refresh(Udf *u) {
    Udf *fresh = udf_create(u->img);
    Udf old = *u;
    *u = *fresh;
    *fresh = old;
    udf_destroy(fresh);
}

unsigned char *udf_read_blocks(Udf *u, int ref, uint32_t lbn, size_t count) {
    size_t n = count*BS;
    unsigned char *out = xmalloc(n);
    for (size_t i=0;i<count;i++) {
        uint64_t sec = udf_sector_of(u, ref, lbn+i, 0);
        if ((sec+1)*BS > u->img->size) {
            free(out);
            udf_error("Block lies beyond end of image.");
        }
        unsigned char *s = image_sector(u->img, sec);
        memcpy(out + i*BS, s, BS);
        free(s);
    }
    return out;
}

int udf_sync_ok(Udf *u, int ref, uint32_t lbn) {
    unsigned char *b = udf_read_blocks(u, ref, lbn, 1);
    int ok = 1;
    for (int k=0;k<10;k++) if (b[4 + PKT*k] != 0x47) { ok=0; break; }
    free(b);
    return ok;
}

/* Rippers patch single descriptors in the primary metadata only. Such a mirror
   block is still sound: it holds a valid descriptor of the same type and place. */
int udf_mirror_block_ok(const unsigned char *primary, const unsigned char *mirror) {
    if (memcmp(primary, mirror, BS) == 0) return 1;
    int id = tag_id(primary);
    return id && tag_id(mirror) == id && u32(primary,12) == u32(mirror,12);
}

void udf_put_block(Udf *u, int ref, uint32_t lbn, const unsigned char *data) {
    PartMap *m = &u->maps[ref];
    uint64_t sec = udf_sector_of(u, ref, lbn, 0);
    unsigned char *old = image_sector(u->img, sec);
    image_put(u->img, sec, data);
    if (m->kind==1 && m->has_mirror_ext) {
        ErrCtx *saved = g_err;
        ErrCtx local;
        int ok = 1;
        uint64_t msec = 0;
        if (saved) {
            g_err = &local;
            if (setjmp(local.jb)!=0) ok = 0;
            else msec = udf_sector_of(u, ref, lbn, 1);
            g_err = saved;
        } else {
            msec = udf_sector_of(u, ref, lbn, 1);
        }
        if (ok) {
            unsigned char *mold = image_sector(u->img, msec);
            if (!udf_mirror_block_ok(old, mold))
                udf_error("The metadata mirror is damaged at block %u.", lbn);
            image_put(u->img, msec, data);
            free(mold);
        }
    }
    free(old);
}


#include "udf.h"
#include <stdlib.h>
#include <string.h>

static void *xm(size_t n){ void*p=malloc(n?n:1); if(!p) udf_error("OOM"); return p; }

unsigned char *udf_read_file(Udf *u, Node *n, size_t *out_len) {
    if (n->alloc==3) {
        /* Python returns data[:n.info]; data is the embedded allocation bytes. */
        size_t len = n->lad;
        size_t info = (size_t)n->info;
        size_t outlen = info < len ? info : len;
        unsigned char *out = xm(outlen?outlen:1);
        if (outlen) memcpy(out, n->adbytes, outlen);
        *out_len = outlen;
        return out;
    }
    /* recorded extents */
    size_t total_blocks=0;
    for (size_t i=0;i<n->ads.count;i++) total_blocks += (n->ads.items[i].len + BS -1)/BS;
    size_t raw_len = total_blocks*BS;
    unsigned char *raw = xm(raw_len?raw_len:1);
    size_t pos=0;
    for (size_t i=0;i<n->ads.count;i++) {
        Ad *ad=&n->ads.items[i];
        size_t nb=(ad->len+BS-1)/BS;
        if (ad->type==0) {
            int ref = ad->pref;
            if (ref==-1) {
                PartMap *m=&u->maps[n->ref];
                if (m->kind==1) ref = (n->ftype==4)? n->ref : m->phys_ref;
                else ref = n->ref;
            }
            unsigned char *blk = udf_read_blocks(u, ref, ad->lbn, nb);
            memcpy(raw+pos, blk, nb*BS);
            free(blk);
        } else {
            memset(raw+pos,0,nb*BS);
        }
        pos += nb*BS;
    }
    size_t info = (size_t)n->info;
    size_t outlen = info < raw_len ? info : raw_len;
    unsigned char *out = xm(outlen?outlen:1);
    if (outlen) memcpy(out, raw, outlen);
    free(raw);
    *out_len = outlen;
    return out;
}

static size_t utf8_put(char *dst, size_t cap, uint32_t cp) {
    if (cp < 0x80) {
        if (cap < 1) return 0;
        dst[0]=(char)cp; return 1;
    }
    if (cp < 0x800) {
        if (cap < 2) return 0;
        dst[0]=(char)(0xC0|(cp>>6));
        dst[1]=(char)(0x80|(cp&0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        if (cap < 3) return 0;
        dst[0]=(char)(0xE0|(cp>>12));
        dst[1]=(char)(0x80|((cp>>6)&0x3F));
        dst[2]=(char)(0x80|(cp&0x3F));
        return 3;
    }
    if (cap < 4) return 0;
    dst[0]=(char)(0xF0|(cp>>18));
    dst[1]=(char)(0x80|((cp>>12)&0x3F));
    dst[2]=(char)(0x80|((cp>>6)&0x3F));
    dst[3]=(char)(0x80|(cp&0x3F));
    return 4;
}

DirList udf_listdir(Udf *u, Node *dir) {
    DirList dl; memset(&dl,0,sizeof(dl));
    size_t len;
    unsigned char *data = udf_read_file(u, dir, &len);
    size_t o=0;
    while (o + 38 <= len) {
        if (tag_id(data+o)!=257) break;
        unsigned char chars = data[o+18];
        unsigned char lfi = data[o+19];
        uint16_t liu = u16(data+o,36);
        if (o + 38 + (size_t)liu + (size_t)lfi > len) break;
        uint32_t ln = (38 + liu + lfi + 3) & ~3u;
        if (!(chars & 0x0C) && lfi) {
            /* name */
            unsigned char *raw = data + o + 38 + liu;
            char name[256]; memset(name,0,sizeof(name));
            if (raw[0]==8) {
                size_t nn = lfi-1;
                if (nn >= sizeof(name)) nn=sizeof(name)-1;
                memcpy(name, raw+1, nn);
            } else if (raw[0]==16) {
                /* utf-16-be, matching Python's decode('utf-16-be', 'replace') */
                size_t nn=0;
                for (size_t i=1;i<lfi;) {
                    uint32_t cp;
                    if (i+1 >= lfi) { cp=0xFFFD; i+=1; }
                    else {
                        cp=((uint32_t)raw[i]<<8)|raw[i+1]; i+=2;
                        if (cp>=0xD800 && cp<=0xDBFF && i+1<lfi) {
                            uint32_t lo=((uint32_t)raw[i]<<8)|raw[i+1];
                            if (lo>=0xDC00 && lo<=0xDFFF) {
                                cp=0x10000+((cp-0xD800)<<10)+(lo-0xDC00);
                                i+=2;
                            } else cp=0xFFFD;
                        } else if (cp>=0xD800 && cp<=0xDFFF) cp=0xFFFD;
                    }
                    size_t got=utf8_put(name+nn,sizeof(name)-1-nn,cp);
                    if (!got) break;
                    nn+=got;
                }
            }
            /* add entry */
            if (dl.count==dl.cap) { dl.cap=dl.cap?dl.cap*2:64; dl.items=realloc(dl.items,dl.cap*sizeof(DirEntry)); if(!dl.items) udf_error("OOM"); }
            DirEntry *e=&dl.items[dl.count++];
            memset(e,0,sizeof(*e));
            strcpy(e->name, name);
            e->isdir = (chars & 2) ? 1 : 0;
            e->ref = u16(data+o,28);
            e->lbn = u32(data+o,24);
        }
        o += ln;
    }
    free(data);
    return dl;
}

Node *udf_lookup_path(Udf *u, const char *path) {
    Node *n = udf_load(u, u->root_ref, u->root_lbn, "/");
    /* split path by / */
    char buf[1024]; strncpy(buf,path,sizeof(buf)-1); buf[sizeof(buf)-1]=0;
    char *tok = strtok(buf, "/");
    while (tok) {
        DirList dl = udf_listdir(u, n);
        int found=0;
        for (size_t i=0;i<dl.count;i++) {
            if (strcasecmp(dl.items[i].name, tok)==0) {
                Node *child = udf_load(u, dl.items[i].ref, dl.items[i].lbn, dl.items[i].name);
                node_free(n);
                n=child;
                found=1;
                break;
            }
        }
        /* free dl */
        free(dl.items);
        if (!found) { node_free(n); return NULL; }
        tok = strtok(NULL, "/");
    }
    return n;
}

static Node *load_node(Udf *u, int ref, uint32_t lbn, const char *name) {
    uint64_t sec = udf_sector_of(u, ref, lbn, 0);
    Node *n = xmalloc(sizeof(Node));
    memset(n,0,sizeof(Node));
    n->ref=ref;
    n->lbn=lbn;
    n->sec=sec;
    unsigned char *buf = image_sector(u->img, sec);
    memcpy(n->buf, buf, BS);
    free(buf);
    n->tag = tag_id(n->buf);
    if (n->tag != 261 && n->tag != 266) udf_error("%s: ICB at partition %d block %u is not a file entry (tag %d).", (name && name[0])?name:"?", ref, lbn, n->tag);
    n->hdr = (n->tag==261)?176:216;
    n->ea = u32(n->buf, (n->tag==261)?168:208);
    n->lad = u32(n->buf, (n->tag==261)?172:212);
    n->info = u64(n->buf, 56);
    n->lbr = u64(n->buf, (n->tag==261)?64:72);
    n->ftype = n->buf[27];
    n->alloc = u16(n->buf,34) & 7;
    if ((uint64_t)n->hdr + n->ea + n->lad > BS) udf_error("%s: File entry larger than one block.", name?name:"?");
    n->adbytes_len = n->lad;
    n->adbytes = xmalloc(n->lad ? n->lad : 1);
    if (n->lad) memcpy(n->adbytes, n->buf + n->hdr + n->ea, n->lad);
    if (name) { strncpy(n->name, name, sizeof(n->name)-1); }
    n->ads.items=NULL; n->ads.count=0; n->ads.cap=0;
    n->chain.items=NULL; n->chain.count=0; n->chain.cap=0;

    if (n->alloc==0 || n->alloc==1) {
        unsigned char *cur = n->adbytes;
        size_t curlen = n->adbytes_len;
        int guard=0;
        for (;;) {
            if (guard++ >= 100000) udf_error("%s: Allocation chain too long.", n->name);
            int size = (n->alloc==0)?8:16;
            int cont_found=0;
            Ad cont; memset(&cont,0,sizeof(cont));
            for (size_t o=0; o + (size_t)size <= curlen; o += size) {
                uint32_t w = u32(cur,o);
                Ad ad;
                ad.type = w >> 30;
                ad.len = w & 0x3FFFFFFF;
                ad.lbn = u32(cur,o+4);
                if (n->alloc==1) ad.pref = u16(cur,o+8); else ad.pref = -1;
                if (ad.len==0) break; /* a zero length ends the descriptor list */
                if (ad.type==3) { cont=ad; cont_found=1; break; }
                if (n->ads.count==n->ads.cap) { n->ads.cap = n->ads.cap? n->ads.cap*2:64; n->ads.items=xrealloc(n->ads.items,n->ads.cap*sizeof(Ad)); }
                n->ads.items[n->ads.count++]=ad;
            }
            if (!cont_found) break;
            /* find AED */
            if (cont.pref != -1) {
                /* explicit reference */
            }
            /* candidates */
            int cands[16]; int ncand=0;
            if (cont.pref != -1) cands[ncand++]=cont.pref;
            else {
                if (u->learned_aed_ref != -1) cands[ncand++]=u->learned_aed_ref;
                cands[ncand++]=n->ref;
                for (size_t r=0;r<u->maps_count;r++) {
                    int dup=0; for (int k=0;k<ncand;k++) if (cands[k]==(int)r) dup=1;
                    if (!dup && ncand<16) cands[ncand++]=(int)r;
                }
            }
            unsigned char *volatile blk=NULL;
            int volatile foundaed=0;
            for (int volatile ci=0; ci<ncand; ci++) {
                int r = cands[ci];
                ErrCtx *saved = g_err;
                ErrCtx local; g_err=&local;
                if (setjmp(local.jb)==0) {
                    uint64_t sec2 = udf_sector_of(u, r, cont.lbn, 0);
                    unsigned char *b = image_sector(u->img, sec2);
                    if (tag_id(b)==258) { blk=b; 
                        if (n->chain.count==n->chain.cap) { n->chain.cap=n->chain.cap?n->chain.cap*2:16; n->chain.items=xrealloc(n->chain.items,n->chain.cap*sizeof(ChainItem)); }
                        n->chain.items[n->chain.count].ref=r;
                        n->chain.items[n->chain.count].lbn=cont.lbn;
                        n->chain.count++;
                        u->learned_aed_ref=r;
                        foundaed=1;
                    } else free(b);
                } else {
                    /* ignore */
                }
                g_err = saved;
                if (foundaed) break;
            }
            if (!blk) udf_error("%s: Allocation extent descriptor not found.", n->name);
            uint32_t adlen = u32(blk,20);
            if (adlen > BS-24) {
                free(blk);
                udf_error("%s: Allocation extent descriptor has an invalid length (%u).", n->name, adlen);
            }
            unsigned char *newcur = xmalloc(adlen ? adlen : 1);
            memcpy(newcur, blk+24, adlen);
            if (cur != n->adbytes) free(cur);
            cur = newcur;
            curlen = adlen;
            free(blk);
        }
        if (cur != n->adbytes) free(cur);
    }
    return n;
}
