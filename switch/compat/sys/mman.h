#pragma once
// Horizon has no mmap: what FFmpeg's av_file_map, XenonUtils' MemoryMappedFile and the GPU
// write-watch (gpu/xenia_memory.cpp) include, failing at run time. None of them is on the
// headless boot path; guest memory has its own backend (kernel/memory_switch.cpp).
#include <errno.h>
#include <stddef.h>
#include <sys/types.h>

#define PROT_NONE 0
#define PROT_READ 1
#define PROT_WRITE 2
#define PROT_EXEC 4
#define MAP_SHARED 1
#define MAP_PRIVATE 2
#define MAP_FAILED ((void*)-1)

#ifdef __cplusplus
extern "C" {
#endif
static inline void* mmap(void* a, size_t n, int p, int f, int fd, off_t o) { errno = ENOSYS; return MAP_FAILED; }
static inline int munmap(void* a, size_t n) { errno = ENOSYS; return -1; }
static inline int mprotect(void* a, size_t n, int p) { errno = ENOSYS; return -1; }
#ifdef __cplusplus
}
#endif
