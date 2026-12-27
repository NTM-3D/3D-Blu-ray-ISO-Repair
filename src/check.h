#ifndef CHECK_H
#define CHECK_H
#include "udf.h"
#include "report.h"

/* Image-wide checks: truncation, volume anchors, and samples of the stream data.
   Sees staged repairs. */
typedef enum { READ_NONE, READ_SAMPLES, READ_ALL } ReadLevel;
void check_image(Udf *u, DirList *streams, ReadLevel level, Report *rep);

/* Independent of the repair logic: a list of every file and where it is stored. */
typedef struct FileMap FileMap;
FileMap *filemap_create(Udf *u);
void filemap_free(FileMap *m);
int filemap_equal(const FileMap *a, const FileMap *b, char *why, size_t whysize);

/* Compares the staged repair with the image on disk. Raises an error if any file
   outside the repaired ones changed, a repaired file lost data it had before,
   or stream data that was fine would be overwritten. `full` compares the whole
   content of repaired files instead of samples. */
void check_staged(const char *path, Udf *staged, const FileMap *after, int full, Report *rep);
#endif
