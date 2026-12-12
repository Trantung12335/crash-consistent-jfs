/* Reference model: an in-memory file system kept as a flat list of full paths.
 * It shares no code with the real FS, so it is an independent oracle for the expected state.
 * Error codes follow the same rules as fs_ops.c (checked by the differential test). */
#ifndef MODEL_H
#define MODEL_H
#include <stdint.h>
#include "workload.h"

struct mnode { char path[OP_PATH * 2]; int type; uint32_t size; uint8_t *data; };
struct model { struct mnode *n; int count, cap; };

struct model *model_new(void);
struct model *model_clone(const struct model *m);
void model_free(struct model *m);
int model_apply(struct model *m, const struct op *o);    /* 0 or -errno, same as fs_apply */
const struct mnode *model_find(const struct model *m, const char *path);

#endif
