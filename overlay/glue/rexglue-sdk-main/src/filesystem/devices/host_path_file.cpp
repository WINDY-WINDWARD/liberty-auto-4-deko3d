/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/filesystem/devices/host_path_entry.h>
#include <rex/filesystem/devices/host_path_file.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/system/xmemory.h>

/*
 * Small static-read caches for GTA IV on the Switch SD card.
 *
 * The log shows ~250 reads/s of ~3 KB, each costing ~3 ms of SD latency, so
 * the console spends most of a core just waiting on the card. Two layers
 * serve those reads from RAM instead:
 *
 * - Block read-ahead (rex_io_block_cache_mb): on a miss the whole 64 KB block
 *   is read once and the request is served from it. The next small reads in
 *   the same block are hits. Disables itself if the access pattern turns out
 *   to be random (no hit after kBlockAutoOffFills fills).
 * - Exact-range cache (rex_io_small_ranges_mb): for requests from 16 KB up to
 *   2 MB, keyed by path + offset + size. Only the repeated dialogue/ambient
 *   audio RPFs are cached (speech, scripted speech, streamed vehicles, script,
 *   police scanner). Radio/cutscene streams are sequential and would only
 *   evict those hot chunks. The observed speech working set is about 35 MB.
 *
 * Both only cache read-only files, and neither holds its lock during a disk
 * read.
 */
REXCVAR_DEFINE_INT32(rex_io_block_cache_mb, 64, "Filesystem",
                     "Read-ahead block cache (64 KB blocks) for small read-only reads, in MB (0 = off).");
REXCVAR_DEFINE_INT32(rex_io_small_ranges_mb, 128, "Filesystem",
                     "Exact-range RAM cache for repeated audio RPF chunks (16 KB to 2 MB), in MB (0 = off).");

namespace {

// --- shared report ------------------------------------------------------

std::atomic<uint64_t> g_block_hits{0};
std::atomic<uint64_t> g_block_misses{0};
std::atomic<uint64_t> g_small_hits{0};
std::atomic<uint64_t> g_small_misses{0};
std::atomic<int64_t> g_cache_last_report_ns{0};

int64_t CacheNowNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

size_t BlockBytesHeld();
size_t SmallBytesHeld();

// One line every 10 s, only while the caches are used.
void ReportCaches() {
  const int64_t now = CacheNowNs();
  int64_t last = g_cache_last_report_ns.load(std::memory_order_relaxed);
  if (now - last < 10000000000ll ||
      !g_cache_last_report_ns.compare_exchange_strong(last, now, std::memory_order_relaxed)) {
    return;
  }
  const uint64_t bh = g_block_hits.exchange(0);
  const uint64_t bm = g_block_misses.exchange(0);
  const uint64_t sh = g_small_hits.exchange(0);
  const uint64_t sm = g_small_misses.exchange(0);
  if (bh + bm + sh + sm) {
    REXLOG_INFO(
        "[io] cache 10s: block hits={} misses={} ({:.0f}% hit, {} KB held) range hits={} "
        "misses={} ({:.0f}% hit, {} KB held)",
        bh, bm, bh + bm ? 100.0 * double(bh) / double(bh + bm) : 0.0, BlockBytesHeld() / 1024, sh,
        sm, sh + sm ? 100.0 * double(sh) / double(sh + sm) : 0.0, SmallBytesHeld() / 1024);
  }
}

// --- block read-ahead cache ---------------------------------------------

constexpr size_t kBlockSize = 64 * 1024;
constexpr size_t kBlockMaxRequest = kBlockSize / 4;  // bigger reads bypass it
constexpr uint64_t kBlockAutoOffFills = 4096;        // no hit in this many fills: off

struct BlockEntry {
  std::shared_ptr<const std::vector<uint8_t>> data;
  uint64_t usage = 0;
};

struct BlockState {
  std::mutex mutex;
  std::unordered_map<uint64_t, BlockEntry> blocks;   // key: file id << 32 | block index
  std::map<uint64_t, uint64_t> lru;                   // usage -> key, oldest first
  std::unordered_map<std::string, uint32_t> ids;      // path -> id, so keys are exact
  uint64_t usage = 0;
  size_t bytes = 0;
  uint64_t fills = 0;
  uint64_t hits = 0;
  bool disabled = false;
  bool no_memory = false;
};

BlockState& Blocks() {
  static BlockState s;
  return s;
}

// Called with Blocks().mutex held.
uint32_t BlockIdOfPath(const std::string& path) {
  auto& ids = Blocks().ids;
  auto [it, inserted] = ids.try_emplace(path, uint32_t(ids.size() + 1));
  return it->second;
}

uint64_t BlockKey(uint32_t id, uint64_t index) {
  return (uint64_t(id) << 32) | index;
}

// Called with the mutex held. Moves the block to the front of the LRU.
std::shared_ptr<const std::vector<uint8_t>> FindBlockLocked(uint64_t key) {
  BlockState& s = Blocks();
  auto it = s.blocks.find(key);
  if (it == s.blocks.end()) return nullptr;
  s.lru.erase(it->second.usage);
  it->second.usage = ++s.usage;
  s.lru[it->second.usage] = key;
  return it->second.data;
}

// Called with the mutex held.
void PruneBlocksLocked(size_t limit) {
  BlockState& s = Blocks();
  while (s.bytes > limit && !s.lru.empty()) {
    const uint64_t key = s.lru.begin()->second;
    s.lru.erase(s.lru.begin());
    auto it = s.blocks.find(key);
    if (it != s.blocks.end()) {
      s.bytes -= it->second.data->size();
      s.blocks.erase(it);
    }
  }
}

void InsertBlock(uint32_t id, uint64_t index, std::vector<uint8_t>&& data) {
  const int32_t cap_mb = REXCVAR_GET(rex_io_block_cache_mb);
  if (cap_mb <= 0 || data.empty()) return;
  const size_t cap = size_t(cap_mb) * 1024u * 1024u;
  if (data.size() > cap / 2) return;

  std::shared_ptr<const std::vector<uint8_t>> shared;
  try {
    shared = std::make_shared<const std::vector<uint8_t>>(std::move(data));
  } catch (const std::bad_alloc&) {
    BlockState& s = Blocks();
    std::lock_guard lock(s.mutex);
    s.no_memory = true;
    s.blocks.clear();
    s.lru.clear();
    s.bytes = 0;
    REXLOG_WARN("[io] block cache: out of memory, switching it off");
    return;
  }

  BlockState& s = Blocks();
  std::lock_guard lock(s.mutex);
  if (s.no_memory) return;
  const uint64_t key = BlockKey(id, index);
  if (s.blocks.contains(key)) return;
  s.blocks[key] = BlockEntry{std::move(shared), ++s.usage};
  s.lru[s.usage] = key;
  s.bytes += s.blocks[key].data->size();
  ++s.fills;
  if (s.fills >= kBlockAutoOffFills && s.hits == 0) {
    // Nothing was ever reread: the pattern is random, stop paying for it.
    s.disabled = true;
    s.blocks.clear();
    s.lru.clear();
    s.bytes = 0;
    REXLOG_INFO("[io] block cache: no hits in {} blocks, switching it off", s.fills);
  }
  PruneBlocksLocked(cap);
}

size_t BlockBytesHeld() {
  BlockState& s = Blocks();
  std::lock_guard lock(s.mutex);
  return s.bytes;
}

/*
 * Serves a small read through the block cache: hits copy from RAM, a miss
 * reads the whole block from the card once. Returns false when the read
 * itself failed, so the caller takes the normal path.
 */
bool ReadThroughBlockCache(rex::filesystem::FileHandle* handle, const std::string& path,
                           std::span<uint8_t> buffer, size_t offset, size_t* out_bytes_read) {
  const size_t request = buffer.size();
  if (REXCVAR_GET(rex_io_block_cache_mb) <= 0 || !request || request > kBlockMaxRequest) {
    return false;
  }
  BlockState& s = Blocks();
  uint32_t id = 0;
  {
    std::lock_guard lock(s.mutex);
    if (s.disabled || s.no_memory) return false;
    id = BlockIdOfPath(path);
  }

  const uint64_t first = offset / kBlockSize;
  const uint64_t last = (offset + request - 1) / kBlockSize;
  size_t copied = 0;
  for (uint64_t index = first; index <= last; ++index) {
    std::shared_ptr<const std::vector<uint8_t>> block;
    {
      std::lock_guard lock(s.mutex);
      block = FindBlockLocked(BlockKey(id, index));
      if (block) {
        ++s.hits;
        g_block_hits.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (!block) {
      g_block_misses.fetch_add(1, std::memory_order_relaxed);
      std::vector<uint8_t> fresh(kBlockSize);
      size_t got = 0;
      if (!handle->Read(index * kBlockSize, fresh.data(), kBlockSize, &got) || got == 0) {
        return false;
      }
      fresh.resize(got);
      InsertBlock(id, index, std::move(fresh));
      std::lock_guard lock(s.mutex);
      block = FindBlockLocked(BlockKey(id, index));
      if (!block) return false;
    }
    const size_t block_start = index * kBlockSize;
    const size_t start = std::max(offset, block_start);
    const size_t end = std::min(offset + request, block_start + block->size());
    if (end > start) {
      std::memcpy(buffer.data() + (start - offset), block->data() + (start - block_start),
                  end - start);
      copied += end - start;
    }
  }
  *out_bytes_read = copied;
  // A short tail (past EOF) is decided by the normal path, which knows the
  // exact end-of-file status. The blocks already cached stay cached.
  return copied == request;
}

// --- exact-range cache ---------------------------------------------------

constexpr size_t kSmallRangeMinBytes = kBlockMaxRequest + 1;
constexpr size_t kSmallRangeMaxBytes = 2 * 1024 * 1024;

struct SmallRangeKey {
  std::string path;
  uint32_t request;
  uint64_t displacement;
  bool operator==(const SmallRangeKey& o) const {
    return request == o.request && displacement == o.displacement && path == o.path;
  }
};

struct SmallRangeKeyHash {
  size_t operator()(const SmallRangeKey& k) const noexcept {
    uint64_t h = std::hash<std::string>()(k.path);
    h ^= k.displacement + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    h ^= uint64_t(k.request) + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return static_cast<size_t>(h);
  }
};

struct SmallRangeNode {
  SmallRangeKey key;
  std::shared_ptr<const std::vector<uint8_t>> data;
};

struct SmallRangeState {
  std::mutex mutex;
  std::list<SmallRangeNode> lru;
  std::unordered_map<SmallRangeKey, std::list<SmallRangeNode>::iterator, SmallRangeKeyHash> map;
  size_t bytes = 0;
  bool no_memory = false;
};

SmallRangeState& SmallRanges() {
  static SmallRangeState s;
  return s;
}

size_t SmallBytesHeld() {
  SmallRangeState& s = SmallRanges();
  std::lock_guard lock(s.mutex);
  return s.bytes;
}

bool IsRepeatedAudioRpf(const std::string& path) {
  const size_t slash = path.find_last_of("\\/");
  const std::string_view name = slash == std::string::npos
                                    ? std::string_view(path)
                                    : std::string_view(path).substr(slash + 1);
  return name == "speech.rpf" || name == "scripted_speech.rpf" ||
         name == "streamed_vehicles.rpf" || name == "script_mission.rpf" ||
         name == "script_ambient.rpf" || name == "police_scanner.rpf" ||
         name == "general.rpf";
}

bool EligibleSmallRange(const std::string& path, size_t request) {
  return REXCVAR_GET(rex_io_small_ranges_mb) > 0 && request >= kSmallRangeMinBytes &&
         request <= kSmallRangeMaxBytes && IsRepeatedAudioRpf(path);
}

std::shared_ptr<const std::vector<uint8_t>> SearchSmallRange(const std::string& path,
                                                             uint64_t displacement,
                                                             uint32_t request) {
  SmallRangeState& s = SmallRanges();
  std::lock_guard lock(s.mutex);
  if (s.no_memory) return nullptr;
  auto it = s.map.find(SmallRangeKey{path, request, displacement});
  if (it == s.map.end()) return nullptr;
  s.lru.splice(s.lru.begin(), s.lru, it->second);
  return it->second->data;
}

void SaveSmallRange(const std::string& path, uint64_t displacement, uint32_t request,
                    const uint8_t* data, size_t bytes) {
  if (!bytes) return;
  const int32_t cap_mb = REXCVAR_GET(rex_io_small_ranges_mb);
  if (cap_mb <= 0) return;
  const size_t cap = size_t(cap_mb) * 1024u * 1024u;
  if (bytes > cap) return;
  SmallRangeState& s = SmallRanges();
  {
    std::lock_guard lock(s.mutex);
    if (s.no_memory || s.map.find(SmallRangeKey{path, request, displacement}) != s.map.end()) {
      return;
    }
  }

  std::shared_ptr<std::vector<uint8_t>> copy;
  try {
    copy = std::make_shared<std::vector<uint8_t>>(data, data + bytes);
  } catch (const std::bad_alloc&) {
    std::lock_guard lock(s.mutex);
    s.no_memory = true;
    s.map.clear();
    s.lru.clear();
    s.bytes = 0;
    REXLOG_WARN("[io] small-range cache: out of memory, switching it off");
    return;
  }

  std::lock_guard lock(s.mutex);
  if (s.no_memory) return;
  const SmallRangeKey key{path, request, displacement};
  if (s.map.find(key) != s.map.end()) return;
  s.lru.push_front(SmallRangeNode{key, std::move(copy)});
  s.map[key] = s.lru.begin();
  s.bytes += bytes;
  while (s.bytes > cap && s.lru.size() > 1) {
    const auto& back = s.lru.back();
    s.bytes -= back.data->size();
    s.map.erase(back.key);
    s.lru.pop_back();
  }
}

}  // namespace

namespace rex::filesystem {

HostPathFile::HostPathFile(uint32_t file_access, HostPathEntry* entry,
                           std::unique_ptr<rex::filesystem::FileHandle> file_handle)
    : File(file_access, entry), file_handle_(std::move(file_handle)) {}

HostPathFile::~HostPathFile() = default;

void HostPathFile::Destroy() {
  delete this;
}

X_STATUS HostPathFile::ReadSync(std::span<uint8_t> buffer, size_t byte_offset,
                                size_t* out_bytes_read) {
  if (!(file_access_ & (FileAccess::kGenericRead | FileAccess::kFileReadData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  const size_t request = buffer.size();
  const bool read_only = !(file_access_ & (FileAccess::kGenericWrite | FileAccess::kFileWriteData |
                                           FileAccess::kFileAppendData));
  if (read_only && entry() && request) {
    const std::string& path = entry()->path();
    if (ReadThroughBlockCache(file_handle_.get(), path, buffer, byte_offset, out_bytes_read)) {
      if (*out_bytes_read)
        rex::memory::MarkStoreCardsHost(buffer.data(), *out_bytes_read);
      ReportCaches();
      return X_STATUS_SUCCESS;
    }
    if (EligibleSmallRange(path, request)) {
      if (auto data = SearchSmallRange(path, byte_offset, uint32_t(request))) {
        const size_t n = std::min(data->size(), request);
        std::memcpy(buffer.data(), data->data(), n);
        *out_bytes_read = n;
        if (n)
          rex::memory::MarkStoreCardsHost(buffer.data(), n);
        g_small_hits.fetch_add(1, std::memory_order_relaxed);
        ReportCaches();
        return X_STATUS_SUCCESS;
      }
      g_small_misses.fetch_add(1, std::memory_order_relaxed);
    }
    if (file_handle_->Read(byte_offset, buffer.data(), request, out_bytes_read)) {
      if (*out_bytes_read)
        rex::memory::MarkStoreCardsHost(buffer.data(), *out_bytes_read);
      if (*out_bytes_read && EligibleSmallRange(path, request)) {
        SaveSmallRange(path, byte_offset, uint32_t(request), buffer.data(), *out_bytes_read);
      }
      ReportCaches();
      return X_STATUS_SUCCESS;
    }
    ReportCaches();
    return X_STATUS_END_OF_FILE;
  }

  if (file_handle_->Read(byte_offset, buffer.data(), request, out_bytes_read)) {
    if (*out_bytes_read)
      rex::memory::MarkStoreCardsHost(buffer.data(), *out_bytes_read);
    return X_STATUS_SUCCESS;
  } else {
    return X_STATUS_END_OF_FILE;
  }
}

X_STATUS HostPathFile::WriteSync(std::span<const uint8_t> buffer, size_t byte_offset,
                                 size_t* out_bytes_written) {
  if (!(file_access_ &
        (FileAccess::kGenericWrite | FileAccess::kFileWriteData | FileAccess::kFileAppendData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  if (file_handle_->Write(byte_offset, buffer.data(), buffer.size(), out_bytes_written)) {
    return X_STATUS_SUCCESS;
  } else {
    return X_STATUS_END_OF_FILE;
  }
}

X_STATUS HostPathFile::SetLength(size_t length) {
  if (!(file_access_ & (FileAccess::kGenericWrite | FileAccess::kFileWriteData))) {
    return X_STATUS_ACCESS_DENIED;
  }

  if (file_handle_->SetLength(length)) {
    return X_STATUS_SUCCESS;
  } else {
    return X_STATUS_END_OF_FILE;
  }
}

}  // namespace rex::filesystem
