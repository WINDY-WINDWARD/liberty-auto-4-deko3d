// Apply XEX2 delta patch blocks (LZX) to an image buffer. Host tool for offline TU patching.
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <climits>
#include <algorithm>

extern "C" void xenia_log(const char*, ...) {}

extern "C" {
#include "lzx.h"
#include "mspack.h"
}

typedef struct mspack_memory_file_t {
  mspack_system sys;
  void* buffer;
  off_t buffer_size;
  off_t offset;
} mspack_memory_file;

static mspack_memory_file* mspack_memory_open(mspack_system* sys, void* buffer, size_t buffer_size) {
  (void)sys;
  if (buffer_size >= INT_MAX) return nullptr;
  auto* memfile = (mspack_memory_file*)std::calloc(1, sizeof(mspack_memory_file));
  if (!memfile) return nullptr;
  memfile->buffer = buffer;
  memfile->buffer_size = (off_t)buffer_size;
  memfile->offset = 0;
  return memfile;
}
static void mspack_memory_close(mspack_memory_file* file) { std::free(file); }
static int mspack_memory_read(mspack_file* file, void* buffer, int chars) {
  auto* memfile = (mspack_memory_file*)file;
  off_t remaining = memfile->buffer_size - memfile->offset;
  off_t total = std::min((off_t)chars, remaining);
  if (total < 0) total = 0;
  std::memcpy(buffer, (uint8_t*)memfile->buffer + memfile->offset, total);
  memfile->offset += total;
  return (int)total;
}
static int mspack_memory_write(mspack_file* file, void* buffer, int chars) {
  auto* memfile = (mspack_memory_file*)file;
  off_t remaining = memfile->buffer_size - memfile->offset;
  off_t total = std::min((off_t)chars, remaining);
  if (total < 0) total = 0;
  std::memcpy((uint8_t*)memfile->buffer + memfile->offset, buffer, total);
  memfile->offset += total;
  return (int)total;
}
static void* mspack_memory_alloc(mspack_system*, size_t chars) { return std::calloc(chars, 1); }
static void mspack_memory_free(void* ptr) { std::free(ptr); }
static void mspack_memory_copy(void* src, void* dest, size_t chars) { std::memcpy(dest, src, chars); }
static mspack_system* mspack_memory_sys_create() {
  auto* sys = (mspack_system*)std::calloc(1, sizeof(mspack_system));
  if (!sys) return nullptr;
  sys->read = mspack_memory_read;
  sys->write = mspack_memory_write;
  sys->alloc = mspack_memory_alloc;
  sys->free = mspack_memory_free;
  sys->copy = mspack_memory_copy;
  return sys;
}
static void mspack_memory_sys_destroy(mspack_system* sys) { free(sys); }

static uint32_t bswap32(uint32_t v) {
  return ((v & 0xFF) << 24) | ((v & 0xFF00) << 8) | ((v >> 8) & 0xFF00) | ((v >> 24) & 0xFF);
}
static uint16_t bswap16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static uint32_t be32(const void* p) { uint32_t v; std::memcpy(&v, p, 4); return bswap32(v); }
static uint16_t be16(const void* p) { uint16_t v; std::memcpy(&v, p, 2); return bswap16(v); }

extern "C" int lzx_decompress(const void* lzx_data, size_t lzx_len, void* dest, size_t dest_len,
                              uint32_t window_size, void* window_data, size_t window_data_len) {
  int result_code = 1;
  uint32_t window_bits = window_size ? 0 : 0;
  uint32_t tmp = window_size;
  while (tmp > 1) { tmp >>= 1; window_bits++; }
  if (window_size == 0 || (window_size & (window_size - 1)) != 0 || window_bits < 15 || window_bits > 21)
    return result_code;
  mspack_system* sys = mspack_memory_sys_create();
  mspack_memory_file* lzxsrc = mspack_memory_open(sys, (void*)lzx_data, lzx_len);
  mspack_memory_file* lzxdst = mspack_memory_open(sys, dest, dest_len);
  lzxd_stream* lzxd = lzxd_init(sys, (mspack_file*)lzxsrc, (mspack_file*)lzxdst, window_bits, 0, 0x8000,
                                (off_t)dest_len, 0);
  if (lzxd) {
    if (window_data) {
      size_t padding_len = window_size - window_data_len;
      std::memset(&lzxd->window[0], 0, padding_len);
      std::memcpy(&lzxd->window[padding_len], window_data, window_data_len);
      lzxd->ref_data_size = window_size;
    }
    result_code = lzxd_decompress(lzxd, (off_t)dest_len);
    lzxd_free(lzxd);
  }
  mspack_memory_close(lzxsrc);
  mspack_memory_close(lzxdst);
  mspack_memory_sys_destroy(sys);
  return result_code;
}

extern "C" int lzxdelta_apply_patch(const uint8_t* patch, size_t patch_len, uint32_t window_size,
                                    uint8_t* dest, size_t dest_size) {
  size_t off = 0;
  while (off < patch_len) {
    if (off + 12 > patch_len) return 99;
    uint32_t old_addr = be32(patch + off);
    uint32_t new_addr = be32(patch + off + 4);
    uint16_t uncompressed_len = be16(patch + off + 8);
    uint16_t compressed_len = be16(patch + off + 10);
    if (compressed_len == 0 && uncompressed_len == 0 && new_addr == 0 && old_addr == 0) break;
    size_t advance;
    if (compressed_len == 0) {
      if ((uint64_t)new_addr + uncompressed_len > dest_size) return 90;
      std::memset(dest + new_addr, 0, uncompressed_len);
      advance = 12;
    } else if (compressed_len == 1) {
      if ((uint64_t)new_addr + uncompressed_len > dest_size) return 91;
      if ((uint64_t)old_addr + uncompressed_len > dest_size) return 92;
      std::memcpy(dest + new_addr, dest + old_addr, uncompressed_len);
      advance = 12;
    } else {
      if (off + 12 + compressed_len > patch_len) return 93;
      if ((uint64_t)new_addr + uncompressed_len > dest_size) return 94;
      if ((uint64_t)old_addr + uncompressed_len > dest_size) return 95;
      int result = lzx_decompress(patch + off + 12, compressed_len, dest + new_addr, uncompressed_len,
                                  window_size, dest + old_addr, uncompressed_len);
      if (result) return result;
      advance = 12 + compressed_len;
    }
    off += advance;
  }
  return 0;
}
