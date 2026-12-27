#ifndef CHECK_H
#define CHECK_H
#include "udf.h"
#include "report.h"

/* Image-wide checks: truncation, volume anchors, and samples of the stream data.
   Sees staged repairs. */
void check_image(Udf *u, DirList *streams, int read_data, Report *rep);

/* Independent of the repair logic: a list of every file and where it is stored. */
typedef struct FileMap FileMap;
FileMap *filemap_create(Udf *u);
void filemap_free(FileMap *m);
int filemap_equal(const FileMap *a, const FileMap *b, char *why, size_t whysize);

/* Compares the staged repair with the image on disk. Raises an error if any file
   outside the repaired ones changed, a repaired file lost data it had before,
   or stream data that was fine would be overwritten. */
void check_staged(const char *path, Udf *staged, const FileMap *after, Report *rep);
#endif
