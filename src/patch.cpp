#include "patch.h"
#include "offsets.h"

#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <libkern/OSCacheControl.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>
#include <vector>
#include <string>

static const mach_header_64 *g_hdr = nullptr;
static intptr_t g_slide = 0;
static std::map<uint64_t, std::vector<uint8_t>> g_backup;
static std::string g_err;

static void set_err(const char *s) { g_err = s ? s : ""; }

const char *ywp_last_error(void) { return g_err.c_str(); }

static bool find_ywp(void) {
  const uint32_t n = _dyld_image_count();
  for (uint32_t i = 0; i < n; i++) {
    const char *name = _dyld_get_image_name(i);
    if (!name) continue;
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (strcmp(base, "YWP") != 0) continue;
    g_hdr = (const mach_header_64 *)_dyld_get_image_header(i);
    g_slide = _dyld_get_image_vmaddr_slide(i);
    return g_hdr != nullptr;
  }
  set_err("YWP image not found");
  return false;
}

static uint64_t fileoff_to_runtime(uint64_t file_off) {
  if (!g_hdr) return 0;
  const uint8_t *p = (const uint8_t *)g_hdr + sizeof(mach_header_64);
  for (uint32_t i = 0; i < g_hdr->ncmds; i++) {
    const load_command *lc = (const load_command *)p;
    if (lc->cmd == LC_SEGMENT_64) {
      const segment_command_64 *seg = (const segment_command_64 *)p;
      if (seg->filesize > 0 &&
          file_off >= seg->fileoff &&
          file_off < seg->fileoff + seg->filesize) {
        return (uint64_t)g_slide + seg->vmaddr + (file_off - seg->fileoff);
      }
    }
    p += lc->cmdsize;
  }
  return (uint64_t)(uintptr_t)g_hdr + file_off;
}

static bool safe_read(uint64_t addr, void *buf, size_t len) {
  vm_size_t out = 0;
  kern_return_t kr = vm_read_overwrite(
      mach_task_self(), (vm_address_t)addr, (vm_size_t)len,
      (vm_address_t)buf, &out);
  return kr == KERN_SUCCESS && out == len;
}

static bool bytes_eq(const void *a, const void *b, size_t n) {
  return memcmp(a, b, n) == 0;
}

static bool safe_write(uint64_t addr, const void *bytes, size_t len, bool do_backup) {
  if (addr == 0 || len == 0 || len > 64) {
    set_err("bad addr/len");
    return false;
  }

  uint8_t probe[64];
  if (!safe_read(addr, probe, len)) {
    set_err("read probe failed");
    return false;
  }

  // already patched?
  if (bytes_eq(probe, bytes, len)) {
    set_err("already applied");
    return true;
  }

  if (do_backup && g_backup.find(addr) == g_backup.end()) {
    g_backup[addr] = std::vector<uint8_t>(probe, probe + len);
  }

  vm_address_t page = (vm_address_t)(addr & ~((uint64_t)PAGE_MASK));
  vm_size_t span = PAGE_SIZE * 2;

  // 重要: VM_PROT_COPY を付けない（COW だと実行側に効かないことがある）
  kern_return_t kr = vm_protect(mach_task_self(), page, span, FALSE,
                                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE);
  if (kr != KERN_SUCCESS) {
    kr = vm_protect(mach_task_self(), page, span, FALSE,
                    VM_PROT_ALL);
  }
  if (kr != KERN_SUCCESS) {
    char buf[64];
    snprintf(buf, sizeof(buf), "vm_protect fail %d", (int)kr);
    set_err(buf);
    return false;
  }

  // method1: memcpy
  memcpy((void *)(uintptr_t)addr, bytes, len);

  // method2: vm_write fallback if verify fails
  uint8_t verify[64];
  if (!safe_read(addr, verify, len) || !bytes_eq(verify, bytes, len)) {
    kr = vm_write(mach_task_self(), (vm_address_t)addr,
                  (vm_offset_t)bytes, (mach_msg_type_number_t)len);
    if (kr != KERN_SUCCESS) {
      char buf[64];
      snprintf(buf, sizeof(buf), "vm_write fail %d", (int)kr);
      set_err(buf);
      vm_protect(mach_task_self(), page, span, FALSE,
                 VM_PROT_READ | VM_PROT_EXECUTE);
      return false;
    }
  }

  vm_protect(mach_task_self(), page, span, FALSE,
             VM_PROT_READ | VM_PROT_EXECUTE);
  sys_icache_invalidate((void *)(uintptr_t)addr, len);

  // final verify
  if (!safe_read(addr, verify, len) || !bytes_eq(verify, bytes, len)) {
    set_err("verify mismatch after write");
    return false;
  }
  set_err("ok");
  return true;
}

bool ywp_patch_init(void) {
  if (g_hdr) return true;
  return find_ywp();
}

bool ywp_write_bytes(uint64_t file_off, const void *bytes, size_t len) {
  if (!ywp_patch_init()) return false;
  uint64_t addr = fileoff_to_runtime(file_off);
  if (!addr) {
    set_err("addr translate failed");
    return false;
  }
  return safe_write(addr, bytes, len, true);
}

static bool restore_off(uint64_t file_off) {
  if (!g_hdr && !ywp_patch_init()) return false;
  uint64_t addr = fileoff_to_runtime(file_off);
  auto it = g_backup.find(addr);
  if (it == g_backup.end()) {
    set_err("no backup");
    return false;
  }
  return safe_write(addr, it->second.data(), it->second.size(), false);
}

static bool patch_hex(uint64_t off, const char *hex, bool enable) {
  if (!enable) return restore_off(off);
  size_t n = strlen(hex) / 2;
  if (n == 0 || n > 32) {
    set_err("bad hex");
    return false;
  }
  std::vector<uint8_t> buf(n);
  for (size_t i = 0; i < n; i++) {
    unsigned v = 0;
    sscanf(hex + i * 2, "%2x", &v);
    buf[i] = (uint8_t)v;
  }
  return ywp_write_bytes(off, buf.data(), n);
}

static bool apply_speed3(bool enable) {
  if (!enable) {
    bool ok = true;
    ok &= restore_off(ywp::off::SpeedCave + 0x00);
    ok &= restore_off(ywp::off::SpeedCave + 0x04);
    ok &= restore_off(ywp::off::SpeedCave + 0x08);
    ok &= restore_off(ywp::off::SpeedCave + 0x0C);
    ok &= restore_off(ywp::off::SpeedJump);
    return ok;
  }
  bool ok = true;
  ok &= patch_hex(ywp::off::SpeedCave + 0x00, "0008611E", true);
  uint32_t w = (0x1E601000u | (0x08u << 13) | 2u);
  uint8_t b[4] = {(uint8_t)(w), (uint8_t)(w >> 8), (uint8_t)(w >> 16),
                  (uint8_t)(w >> 24)};
  ok &= ywp_write_bytes(ywp::off::SpeedCave + 0x04, b, 4);
  ok &= patch_hex(ywp::off::SpeedCave + 0x08, "0008621E", true);
  ok &= patch_hex(ywp::off::SpeedCave + 0x0C, "13181914", true);
  ok &= patch_hex(ywp::off::SpeedJump, "EBE7E617", true);
  return ok;
}

static bool apply_clear_time10(bool enable) {
  const char *h = "420180D2";
  bool ok = true;
  ok &= patch_hex(ywp::off::ClearTimeSec, h, enable);
  ok &= patch_hex(ywp::off::ClearTimeL1, h, enable);
  ok &= patch_hex(ywp::off::ClearTimeL2, h, enable);
  ok &= patch_hex(ywp::off::ClearTimeE1, h, enable);
  ok &= patch_hex(ywp::off::ClearTimeE2, h, enable);
  ok &= patch_hex(ywp::off::ClearTimeE3, h, enable);
  return ok;
}

bool ywp_apply_named(const char *name, bool enable) {
  if (!name) {
    set_err("null name");
    return false;
  }
  if (!ywp_patch_init()) return false;

  if (strcmp(name, "speed3") == 0) return apply_speed3(enable);
  if (strcmp(name, "onepan") == 0)
    return patch_hex(ywp::off::HP, "49010A4B", enable);
  if (strcmp(name, "invincible") == 0)
    return patch_hex(ywp::off::Invincible, "E0031FAA", enable);
  if (strcmp(name, "skill") == 0)
    return patch_hex(ywp::off::Skill, "E103261E", enable);
  if (strcmp(name, "fever") == 0)
    return patch_hex(ywp::off::Fever, "E8031F2A", enable);
  if (strcmp(name, "bonus") == 0)
    return patch_hex(ywp::off::Bonus, "3F00086B", enable);
  if (strcmp(name, "nodrop") == 0)
    return patch_hex(ywp::off::NoDrop, "00008052", enable);
  if (strcmp(name, "straight") == 0)
    return patch_hex(ywp::off::Straight, "E203271E", enable);
  if (strcmp(name, "result_skip") == 0)
    return patch_hex(ywp::off::ResultSkip, "1F040071", enable);
  if (strcmp(name, "levelup_skip") == 0)
    return patch_hex(ywp::off::LevelUpSkip, "C7050014", enable);
  if (strcmp(name, "clear_time10") == 0) return apply_clear_time10(enable);

  set_err("unknown feature");
  return false;
}
