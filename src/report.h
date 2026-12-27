#ifndef REPORT_H
#define REPORT_H
#include "udf.h"

/* How bad a finding is. */
typedef enum {
    SEV_COMPAT, /* data is intact; some players may still stumble */
    SEV_BROKEN, /* files read wrong data */
    SEV_LOST    /* data is missing from the image and cannot be restored */
} Severity;

typedef struct { char stem[64]; char dstem[64]; char status[160]; int severity; } PairStatus;

typedef struct {
    char name[128];
    uint64_t old_size, new_size;
    size_t n_extents, n_aed;
} ChangeRec;

typedef struct { char stem[64]; char label[128]; } RepairKindRec;

/* Something wrong with the image as a whole. */
typedef struct { char text[160]; int severity; } Finding;

struct Report {
    int chatty;
    int problems;
    int metadata_repaired;
    int metadata_fragmented;
    int anchors_repaired;
    PairStatus *pairs; size_t pairs_count, pairs_cap;
    ChangeRec *changes; size_t changes_count, changes_cap;
    char **fixed; size_t fixed_count, fixed_cap;
    char **realigned; size_t realigned_count, realigned_cap;
    char **errors; size_t errors_count, errors_cap;
    RepairKindRec *rk; size_t rk_count, rk_cap;
    size_t clips_scanned, playlists_scanned;
    size_t plain_streams; /* stream files without the RealtimeFile type */
    size_t decrypted; /* staged sectors that replace encrypted data */
    Finding *findings; size_t findings_count, findings_cap;
};

Report *report_create(int chatty);
void report_free(Report *r);
void report_say(Report *r, const char *fmt, ...);
void report_pair_status(Report *r, const char *stem, const char *dstem, const char *status, int severity);
void report_pair_set_status(Report *r, const char *stem, const char *status);
void report_change(Report *r, const char *name, uint64_t old_size, uint64_t new_size, size_t n_extents, size_t n_aed);
void report_repair_kind(Report *r, const char *stem, const char *label);
const char *report_repair_kind_get(Report *r, const char *stem);
void report_finding(Report *r, int severity, const char *fmt, ...);
void report_mark_fixed(Report *r, const char *name);
void report_mark_realigned(Report *r, const char *stem);
int report_is_realigned(Report *r, const char *stem);
void report_add_error(Report *r, const char *fmt, ...);
int report_issue_count(Report *r);
int report_blocking_count(Report *r);
int report_pair_is_issue(const PairStatus *p);
int report_pair_is_blocking(const PairStatus *p);
/* Format "label: count<sep>label: count" in label order, for one severity. */
void report_format_repair_counts(Report *r, int severity, const char *sep, char *buf, size_t bufsize);
#endif
