/* Reader for model.safetensors: an 8-byte little-endian header length, a
 * JSON header (name → dtype, shape, data_offsets), then the raw tensors.
 * The file is memory-mapped read-only; tensors point into the mapping.
 *
 * Ownership: st_open fills a SafeTensors that owns the mapping and the
 * tensor table; st_close frees both. Callers copy or convert tensor data
 * (st_to_f32) before closing. */
#ifndef MINIDB_SAFETENSORS_H
#define MINIDB_SAFETENSORS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { ST_F32, ST_F16, ST_BF16, ST_I64, ST_OTHER } StDtype;

typedef struct StTensor {
    char *name;
    StDtype dtype;
    int ndim;
    int64_t shape[4];
    int64_t count;          /* number of elements */
    const uint8_t *data;    /* inside the mapping */
    size_t nbytes;
} StTensor;

typedef struct SafeTensors {
    void *map;
    size_t size;
    StTensor *t;
    size_t n;
} SafeTensors;

/* Maps the file and reads its header. On failure returns false with a
 * message in err. */
bool st_open(SafeTensors *st, const char *path, char *err, size_t errlen);
void st_close(SafeTensors *st);
const StTensor *st_find(const SafeTensors *st, const char *name);
/* Maps the pages of data[0 … nbytes) now (one call instead of a page fault
 * per 16 pages later); nothing happens if it is not in the mapping, or where
 * the kernel cannot. */
void st_prefault(const SafeTensors *st, const void *data, size_t nbytes);
/* Converts a F32/F16/BF16 tensor to count floats; false for other types. */
bool st_to_f32(const StTensor *t, float *out);
float f16_to_f32(uint16_t h);
float bf16_to_f32(uint16_t h);

#endif
