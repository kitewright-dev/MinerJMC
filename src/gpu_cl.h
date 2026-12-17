/* MinerJMC - OpenCL SHA-256d backend (runtime-loaded, no SDK needed to build) */
#ifndef GPU_CL_H
#define GPU_CL_H
#include "sha256.h"
typedef struct gpu_dev gpu_dev;

typedef struct { char platform[96]; char name[128]; unsigned cus; } gpu_info;

/* Lists devices into out (max entries); returns count, or -1 if no OpenCL runtime. */
int  gpu_list(gpu_info *out, int max, bool any_type);
gpu_dev *gpu_open(int index, bool any_type, unsigned batch_log2, char *err, size_t errlen);
uint32_t gpu_batch(const gpu_dev *g);
const char *gpu_name(const gpu_dev *g);
/* Scan [start,start+count); up to maxc candidate nonces (top-word filter only)
 * are written to cands. Returns number of candidates or -1 on error. */
int  gpu_scan(gpu_dev *g, const work_t *w, uint32_t start, uint32_t count, uint32_t *cands, int maxc);
void gpu_close(gpu_dev *g);
#endif
