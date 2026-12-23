#include "runtime/memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <vector>

#include "ppu/ppu_recomp.h"
#include "runtime/log.h"
#include "runtime/ppu_runtime.h"
#include "runtime/ppu_thread.h"

namespace rt::vm {
namespace {

struct AreaInfo {
  u32 begin, end;  // [begin, end)
  std::map<u32, u32> blocks;  // addr -> size
  u64 used = 0;
};

std::mutex g_mu;
AreaInfo g_areas[] = {
    {0x00010000, 0x20000000, {}, 0},  // Main
    {0x20000000, 0x30000000, {}, 0},  // User64k
    {0x30000000, 0x40000000, {}, 0},  // User1m
    {0x40000000, 0xC0000000, {}, 0},  // Mmapper
    {0xC0000000, 0xD0000000, {}, 0},  // Video
    {0xD0000000, 0xE0000000, {}, 0},  // Stack
    {0xE0000000, 0xFFFF0000, {}, 0},  // Spu
};
AreaInfo& area(Area a) { return g_areas[int(a)]; }

// Provenance for diagnosing accesses to freed memory: who allocated each block, and the most
// recent frees (a fault in unallocated memory reports the free that released the address).
struct Origin {
  double t = 0;
  std::string thread, backtrace;
};
Origin origin_now() {
  Origin o;
  o.t = log_time();
  if (PpuThread* t = cur_thread()) {
    o.thread = t->name;
    o.backtrace = guest_backtrace(t->ctx);
  } else {
    o.thread = "host";
  }
  return o;
}
struct Freed {
  u32 addr = 0, size = 0;
  Origin alloc, freed;
};
std::map<u32, Origin> g_alloc_origin;  // block address -> allocation origin
std::vector<Freed> g_freed(8192);      // ring of recent frees
size_t g_freed_next = 0;
std::string origin_text(const Origin& o) {
  return acfa::strprintf("%.3f s by '%s' (guest backtrace%s)", o.t, o.thread.c_str(), o.backtrace.c_str());
}
const char* area_name(int i) {
  static const char* n[] = {"main", "user64k", "user1m", "mmapper", "video", "stack", "spu"};
  return n[i];
}

// Committed guest pages (4 KiB), one bit each, kept by commit() and decommit(), through which all
// guest memory is committed and released: committed() is a lookup. It asked VirtualQuery per
// region, which the game hooks' pointer checks did thousands of times per frame (more than half
// of main_thread's time in m540, run 20261018-112844).
constexpr u64 kPages = 1ull << 20;  // 4 GiB
std::atomic<u64> g_page_bits[kPages / 64];

// Sets or clears the bits of pages [first, end).
void mark_pages(u64 first, u64 end, bool on) {
  for (u64 p = first; p < end;) {
    u64 b = p & 63, n = std::min<u64>(64 - b, end - p);
    u64 mask = (n == 64 ? ~0ull : (1ull << n) - 1) << b;
    if (on)
      g_page_bits[p >> 6].fetch_or(mask, std::memory_order_release);
    else
      g_page_bits[p >> 6].fetch_and(~mask, std::memory_order_release);
    p += n;
  }
}

}  // namespace

u8* base() { return reinterpret_cast<u8*>(PPU_MEM_BASE); }

bool g_write_watch = false;

#ifdef _WIN32
bool init() {
  // Write tracking lets the renderer notice changed textures without hashing them every frame.
  void* p = VirtualAlloc(base(), 0x100000000ull, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
  g_write_watch = p == base();
  if (!g_write_watch) {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    p = VirtualAlloc(base(), 0x100000000ull, MEM_RESERVE, PAGE_NOACCESS);
    LOG_W("vm", "guest write tracking unavailable; textures are re-checked by hashing");
  }
  if (p != base()) {
    LOG_E("vm", "cannot reserve guest address space at %p (got %p, error %lu)", (void*)base(), p, GetLastError());
    return false;
  }
  return true;
}

bool take_written_pages(u32 begin, u32 size, std::vector<u32>& out) {
  if (!g_write_watch) return false;
  static std::vector<void*> buf;
  if (buf.size() < size / 0x1000 + 1) buf.resize(size / 0x1000 + 1);  // every page fits: one call
  // Room for this range only: the call's cost grows with the output array passed, so the capacity
  // left by one large query made every later small query slow (milliseconds after a 3 GiB query).
  ULONG_PTR count = size / 0x1000 + 1;
  DWORD gran = 0;
  if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, base() + begin, size, buf.data(), &count, &gran) != 0) return false;
  for (ULONG_PTR i = 0; i < count; ++i) out.push_back(u32(static_cast<u8*>(buf[i]) - base()));
  return true;
}

#else
// Linux: write tracking through userfaultfd's asynchronous write protection and the PAGEMAP_SCAN
// ioctl, the kernel's documented dirty tracking (Documentation/admin-guide/mm/pagemap.rst).
int g_pagemap = -1;

bool watch_writes() {
  // The userfaultfd stays open: closing it would end the registration.
  int uffd = int(syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY));
  if (uffd < 0) return false;
  uffdio_api api{UFFD_API, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED, 0};
  uffdio_register reg{{u64(base()), 0x100000000ull}, UFFDIO_REGISTER_MODE_WP, 0};
  uffdio_writeprotect wp{{u64(base()), 0x100000000ull}, UFFDIO_WRITEPROTECT_MODE_WP};
  if (ioctl(uffd, UFFDIO_API, &api) != 0 || ioctl(uffd, UFFDIO_REGISTER, &reg) != 0 || ioctl(uffd, UFFDIO_WRITEPROTECT, &wp) != 0)
    return false;
  g_pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  return g_pagemap >= 0;
}

bool init() {
  void* p = mmap(base(), 0x100000000ull, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p != base()) {
    LOG_E("vm", "cannot reserve guest address space at %p (%s)", (void*)base(), std::strerror(errno));
    return false;
  }
  // 4 KiB pages as on Windows: written pages are reported one by one, not per transparent huge page.
  madvise(base(), 0x100000000ull, MADV_NOHUGEPAGE);
  g_write_watch = watch_writes();
  if (!g_write_watch) LOG_W("vm", "guest write tracking unavailable (%s); textures are re-checked by hashing", std::strerror(errno));
  return true;
}

bool take_written_pages(u32 begin, u32 size, std::vector<u32>& out) {
  if (!g_write_watch) return false;
  static page_region regions[256];
  pm_scan_arg arg{};
  arg.size = sizeof arg;
  arg.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;  // report written pages and protect them again
  arg.start = u64(base()) + begin;
  arg.end = arg.start + size;
  arg.vec = u64(regions);
  arg.vec_len = sizeof regions / sizeof regions[0];
  arg.category_mask = arg.return_mask = PAGE_IS_WRITTEN;
  while (arg.start < arg.end) {  // a full output array ends the walk early: continue where it stopped
    long n = ioctl(g_pagemap, PAGEMAP_SCAN, &arg);
    if (n < 0) return false;
    for (long i = 0; i < n; ++i)
      for (u64 a = regions[i].start; a < regions[i].end; a += 0x1000) out.push_back(u32(a - u64(base())));
    arg.start = arg.walk_end;
  }
  return true;
}
#endif

void commit(u32 addr, u32 size) {
  if (!size) return;
  u64 a = addr & ~0xfffull, e = (u64(addr) + size + 0xfff) & ~0xfffull;
#ifdef _WIN32
  if (!VirtualAlloc(base() + a, size_t(e - a), MEM_COMMIT, PAGE_READWRITE))
    fatal(acfa::strprintf("guest commit failed at 0x%08x size 0x%x (error %lu)", addr, size, GetLastError()));
#else
  if (mprotect(base() + a, size_t(e - a), PROT_READ | PROT_WRITE) != 0)
    fatal(acfa::strprintf("guest commit failed at 0x%08x size 0x%x (%s)", addr, size, std::strerror(errno)));
#endif
  mark_pages(a >> 12, e >> 12, true);
}

void decommit(u32 addr, u32 size) {
  if (!size) return;
  u64 a = (u64(addr) + 0xfff) & ~0xfffull, e = (u64(addr) + size) & ~0xfffull;
  if (e <= a) return;
  mark_pages(a >> 12, e >> 12, false);  // before the pages go: a check never finds them committed
#ifdef _WIN32
  VirtualFree(base() + a, size_t(e - a), MEM_DECOMMIT);
#else
  madvise(base() + a, size_t(e - a), MADV_DONTNEED);  // zero when committed again, as after MEM_DECOMMIT
  mprotect(base() + a, size_t(e - a), PROT_NONE);
#endif
}

bool committed(u32 addr, u32 size) {
  u64 first = addr >> 12, last = (u64(addr) + (size ? size : 1) - 1) >> 12;
  if (last >= kPages) return false;
  for (u64 p = first; p <= last;) {
    u64 b = p & 63, n = std::min<u64>(64 - b, last + 1 - p);
    u64 mask = (n == 64 ? ~0ull : (1ull << n) - 1) << b;
    if ((g_page_bits[p >> 6].load(std::memory_order_acquire) & mask) != mask) return false;
    p += n;
  }
  return true;
}

u32 alloc(Area ar, u32 size, u32 align) {
  if (!size) return 0;
  if (align < 0x1000) align = 0x1000;
  size = (size + 0xfff) & ~0xfffu;
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  // Stacks get an uncommitted guard page below them.
  u32 guard = ar == Area::Stack ? 0x1000 : 0;
  u64 cur = (u64(A.begin) + align - 1) & ~u64(align - 1);
  for (auto it = A.blocks.begin();; ++it) {
    u64 cand = (cur + guard + align - 1) & ~u64(align - 1);
    u64 limit = it == A.blocks.end() ? A.end : it->first;
    if (cand + size <= limit) {
      u32 addr = u32(cand);
      A.blocks[addr] = size;
      A.used += size;
      g_alloc_origin[addr] = origin_now();
      commit(addr, size);
      std::memset(base() + addr, 0, size);
      return addr;
    }
    if (it == A.blocks.end()) break;
    cur = u64(it->first) + it->second;
  }
  LOG_E("vm", "alloc of 0x%x bytes (align 0x%x) failed in %s", size, align, area_name(int(ar)));
  return 0;
}

bool alloc_fixed(Area ar, u32 addr, u32 size) {
  size = (size + 0xfff) & ~0xfffu;
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  if (addr < A.begin || u64(addr) + size > A.end) return false;
  auto it = A.blocks.upper_bound(addr);
  if (it != A.blocks.end() && it->first < addr + size) return false;
  if (it != A.blocks.begin()) {
    auto p = std::prev(it);
    if (u64(p->first) + p->second > addr) return false;
  }
  A.blocks[addr] = size;
  A.used += size;
  g_alloc_origin[addr] = origin_now();
  commit(addr, size);
  return true;
}

void reserve_range(Area ar, u32 b, u32 e) {
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  u32 size = ((e - b) + 0xfff) & ~0xfffu;
  A.blocks[b & ~0xfffu] = size;
  A.used += size;
}

u32 free(Area ar, u32 addr) {
  std::lock_guard lk(g_mu);
  AreaInfo& A = area(ar);
  auto it = A.blocks.find(addr);
  if (it == A.blocks.end()) return 0;
  u32 size = it->second;
  decommit(addr, size);
  A.used -= size;
  A.blocks.erase(it);
  Freed& f = g_freed[g_freed_next++ % g_freed.size()];
  f.addr = addr;
  f.size = size;
  auto o = g_alloc_origin.find(addr);
  f.alloc = o != g_alloc_origin.end() ? o->second : Origin{};
  if (o != g_alloc_origin.end()) g_alloc_origin.erase(o);
  f.freed = origin_now();
  return size;
}

void for_each_block(Area ar, const std::function<void(u32, u32)>& fn) {
  std::vector<std::pair<u32, u32>> blocks;
  {
    std::lock_guard lk(g_mu);
    for (auto& [a, s] : area(ar).blocks) blocks.push_back({a, s});
  }
  for (auto [a, s] : blocks)
    if (committed(a, s)) fn(a, s);
}

AreaStats stats(Area ar) {
  std::lock_guard lk(g_mu);
  const AreaInfo& A = area(ar);
  return {A.begin, A.end, A.used};
}

std::string describe(u32 addr) {
  std::lock_guard lk(g_mu);
  for (int i = 0; i < int(std::size(g_areas)); ++i) {
    const AreaInfo& A = g_areas[i];
    if (addr < A.begin || addr >= A.end) continue;
    auto it = A.blocks.upper_bound(addr);
    if (it != A.blocks.begin()) {
      auto p = std::prev(it);
      if (addr < u64(p->first) + p->second)
        return acfa::strprintf("%s block 0x%08x+0x%x (offset 0x%x)", area_name(i), p->first, p->second, addr - p->first);
    }
    std::string s = acfa::strprintf("%s (unallocated)", area_name(i));
    for (size_t k = 1; k <= g_freed.size() && k <= g_freed_next; ++k) {  // newest first
      const Freed& f = g_freed[(g_freed_next - k) % g_freed.size()];
      if (addr < f.addr || addr >= u64(f.addr) + f.size) continue;
      s += acfa::strprintf("\n  was block 0x%08x+0x%x (offset 0x%x), freed at %s\n  allocated at %s", f.addr, f.size,
                           addr - f.addr, origin_text(f.freed).c_str(), origin_text(f.alloc).c_str());
      break;
    }
    return s;
  }
  return "outside all areas";
}

}  // namespace rt::vm
