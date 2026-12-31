// MSVC build of the wimlib raw LZMS decoder. See README.md and COPYING.
#include <malloc.h>
#include <assert.h>
#define ALIGNED_MALLOC _aligned_malloc
#define ALIGNED_FREE _aligned_free
#define WIMLIB_ERR_INVALID_PARAM 1
#define WIMLIB_ERR_NOMEM 2
#define wimlib_assert assert
#include "compress_common.c"
#include "decompress_common.c"
#include "lzms_common.c"
#include "lzms_decompress.c"

// C ABI used by the patcher. One context per download worker.
int mw4_lzms_block(void **context, const void *src, size_t len, void *dst, size_t size)
{
    if (!*context && lzms_create_decompressor(LZMS_MAX_BUFFER_SIZE, context))
        return -1;
    return lzms_decompress(src, len, dst, size, *context);
}

void mw4_lzms_free(void *context)
{
    if (context)
        lzms_free_decompressor(context);
}
