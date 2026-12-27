#ifndef REPORT_H
#define REPORT_H
#include "udf.h"

/* How bad a finding is. */
typedef enum {
    SEV_COMPAT, /* data is intact; some players may still stumble */
    SEV_BROKEN, /* files read wrong data */
    SEV_LOST    /* data is missing from the image and cannot be restored */
} Severity;

typedef enum { PS_OK, PS_SKIPPED, PS_FIXABLE, PS_FAILED } PairState;

typedef enum { PK_CUT, PK_SSIF_CUT, PK_ENCRYPTED, PK_DAMAGED, PK_COPY, PK_LAYOUT, PK_COUNT } PairKind;

typedef struct {
    char stem[64], dstem[64];
    PairState state;
    PairKind kind;       /* if fixable */
    int severity;
    int main_movie;
    uint64_t bytes;      /* size of both views */
    uint64_t have, want; /* readable and expected size of an incomplete file */
    char reason[256];    /* if skipped or failed */
    char change[256];    /* what the repair does */
} PairStatus;

/* Something wrong with the image as a whole. */
typedef struct { char text[256]; int severity; } Finding;

typedef struct { char **items; size_t count, cap; } Names;

typedef struct {
    int problems; /* findings that keep the image from being repaired */
    int metadata_repaired;
    int anchors_missing; /* that can be restored */
    PairStatus *pairs; size_t pairs_count, pairs_cap;
    Finding *findings; size_t findings_count, findings_cap;
    Names fixed; /* files with a staged change */
    Names damaged, bad_2d, no_ssif;
    size_t decrypted; /* staged sectors that replace encrypted data */
} Report;

Report *report_create(void);
void report_free(Report *r);
PairStatus *report_pair(Report *r, const char *stem, const char *dstem, PairState state, int severity, const char *reason);
void report_finding(Report *r, int severity, const char *fmt, ...);
void names_add(Names *n, const char *name);
void names_cut(Names *n, size_t count);
#endif
