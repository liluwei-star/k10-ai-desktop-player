// Helix 解码器内存分配适配：优先 PSRAM
// K10 内部 SRAM 仅 320KB，AAC 解码器状态 + SBR 缓冲约需 100KB+，
// 放内部堆会挤爆 TLS 握手。全部走 PSRAM（MALLOC_CAP_SPIRAM）。
#include <stdlib.h>
#include "esp_heap_caps.h"
#include "helix_memory.h"

extern "C" {

void *helix_malloc(int size) {
    void *p = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = heap_caps_malloc((size_t)size, MALLOC_CAP_8BIT);
    return p;
}

void helix_free(void *ptr) {
    heap_caps_free(ptr);
}

}
