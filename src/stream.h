#ifndef STREAM_H
#define STREAM_H
#include "udf.h"

/* Physical view of file data: runs of image sectors in file order. */
typedef struct { uint64_t sec, n; } Run;
typedef struct { Run *items; size_t count, cap; } RunList;

void runs_push(RunList *l, uint64_t sec, uint64_t n); /* merges adjacent runs */
void runs_free(RunList *l);
int runs_of(Udf *u, Node *n, RunList *out);           /* 0 if not fully recorded inside the image */
RunList runs_slice(const RunList *l, uint64_t off, uint64_t n);
uint64_t runs_total(const RunList *l);
int runs_equal(const RunList *a, const RunList *b);
int runs_sector(const RunList *l, uint64_t off, uint64_t *sec);
int runs_read(Image *img, const RunList *l, uint64_t off, uint64_t n, unsigned char *out);

/* Blu-ray aligned unit: 32 source packets, the granularity of AACS. */
#define UNIT_SECTORS 3
#define UNIT_BYTES (UNIT_SECTORS*BS)
typedef enum { UNIT_CLEAR, UNIT_ENCRYPTED, UNIT_ZERO, UNIT_BAD } UnitState;
UnitState unit_state(const unsigned char *b, size_t len);
/* Same unit, once encrypted and once decrypted: AACS leaves 16 bytes readable. */
int unit_same_seed(const unsigned char *a, const unsigned char *b);

/* Which 3D view the stream data at `off` belongs to: 'B', 'D' or 0 if unknown. */
char stream_view_at(Image *img, const RunList *l, uint64_t off, uint64_t n);

/* What differs between a chunk in the SSIF and the same chunk in a view file.
   Compares samples, or everything if `full` is set. */
typedef enum { CHUNK_SAME, CHUNK_SSIF_ENCRYPTED, CHUNK_VIEW_ENCRYPTED,
               CHUNK_SSIF_BAD, CHUNK_VIEW_BAD, CHUNK_BOTH_BAD, CHUNK_CONFLICT } ChunkState;
ChunkState chunk_compare(Image *img, const RunList *s, uint64_t spos, const RunList *v, uint64_t vpos, uint64_t n, int full);
/* Stage the decrypted copy over the encrypted one. Returns replaced sectors. */
size_t chunk_decrypt(Image *img, const RunList *enc, uint64_t epos, const RunList *clear, uint64_t cpos, uint64_t n);
#endif
