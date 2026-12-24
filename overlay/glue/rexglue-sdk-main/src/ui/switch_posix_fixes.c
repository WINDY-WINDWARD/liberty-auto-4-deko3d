/*
 * POSIX behaviour libnx's file system layer does not give (Switch).
 *
 * rename(): POSIX replaces an existing destination file; Horizon's file system refuses
 * (PathAlreadyExists), so every "write a temporary file, then rename it over the old one" save in the
 * runtime only worked the first time: the Vulkan pipeline cache on the SD never grew past its first
 * checkpoint (6 of 163 pipelines, so every session compiled the rest again, in the middle of the
 * cutscenes), and the same pattern writes save games, achievements and content packages. Linked with
 * --wrap=rename: if the plain rename fails and the destination is an existing file (not a
 * directory), it is removed and the rename is tried once more.
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

// Horizon's C library has memalign()/aligned_alloc() but no posix_memalign().
// Deleting the unused NVK archive removed its private stub, so provide the
// POSIX entry point here. memalign keeps the pointer valid for free().
void* memalign(size_t alignment, size_t size);

int posix_memalign(void** memptr, size_t alignment, size_t size) {
  if (!memptr || alignment < sizeof(void*) || (alignment & (alignment - 1)) != 0) return EINVAL;
  void* ptr = memalign(alignment, size ? size : 1);
  if (!ptr) return ENOMEM;
  *memptr = ptr;
  return 0;
}

int __real_rename(const char* from, const char* to);

int __wrap_rename(const char* from, const char* to) {
  const int first = __real_rename(from, to);
  if (first == 0 || !from || !to) return first;
  const int saved = errno;
  struct stat to_st, from_st;
  if (stat(from, &from_st) != 0 || stat(to, &to_st) != 0 || S_ISDIR(to_st.st_mode)) {
    errno = saved;
    return first;
  }
  if (unlink(to) != 0) {
    errno = saved;
    return first;
  }
  return __real_rename(from, to);
}
