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

static const mach_header_64 *g_hdr = nullptr;
static intptr_t g_slide = 0;
static std::map<uint64_t, std::vector<uint8_t>> g_backup;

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
  return false;
}

// ファイルオフセット → 実行時アドレス（セグメント対応）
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
        uint64_t delta = file_off - seg->fileoff;
        return (uint64_t)g_slide + seg->vmaddr + delta;
      }
    }
    p += lc->cmdsize;
  }
  // フォールバック（TEXT 連続マップ想定）
  return (uint64_t)(uintptr_t)g_hdr + file_off;
}

static bool safe_read(uint64_t addr, void *buf, size_t len) {
  vm_size_t out = 0;
  kern_return_t kr = vm_read_overwrite(
      mach_task_self(), (vm_address_t)addr, (vm_size_t)len,
      (vm_address_t)buf, &out);
  return kr == KERN_SUCCESS && out == len;
}

static bool safe_write(uint64_t addr, const void *bytes, size_t len, bool do_backup) {
  if (addr == 0 || len == 0 || len > 64) return false;

  // 実行可能領域か軽く確認（読めるか）
  uint8_t probe = 0;
  if (!safe_read(addr, &probe, 1)) return false;

  if (do_backup && g_backup.find(addr) == g_backup.end()) {
    std::vector<uint8_t> old(len);
    if (!safe_read(addr, old.data(), len)) return false;
    g_backup[addr] = std::move(old);
  }

  vm_address_t page = (vm_address_t)(addr & ~((uint64_t)PAGE_MASK));
  vm_size_t span = PAGE_SIZE * 2;

  // RWX にしてから書く（iOS では失敗することがある）
  kern_return_t kr = vm_protect(mach_task_self(), page, span, FALSE,
                                VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY);
  if (kr != KERN_SUCCESS) {
    kr = vm_protect(mach_task_self(), page, span, FALSE,
                    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
  }
  if (kr != KERN_SUCCESS) return false;

  // memcpy の方が安定することがある
  memcpy((void *)(uintptr_t)addr, bytes, len);

  // 実行権限を戻す
  vm_protect(mach_task_self(), page, span, FALSE,
             VM_PROT_READ | VM_PROT_EXECUTE);

  // ARM64 命令キャッシュ更新（これ無しだと即落ちしやすい）
  sys_icache_invalidate((void *)(uintptr_t)addr, len);
  return true;
}

bool ywp_patch_init(void) {
  if (g_hdr) return true;
  return find_ywp();
}

bool ywp_write_bytes(uint64_t file_off, const void *bytes, size_t len) {
  if (!ywp_patch_init()) return false;
  uint64_t addr = fileoff_to_runtime(file_off);
  return safe_write(addr, bytes, len, true);
}

static bool restore_off(uint64_t file_off) {
  if (!g_hdr) return false;
  uint64_t addr = fileoff_to_runtime(file_off);
  auto it = g_backup.find(addr);
  if (it == g_backup.end()) return false;
  return safe_write(addr, it->second.data(), it->second.size(), false);
}

static void patch_hex(uint64_t off, const char *hex, bool enable) {
  if (!enable) {
    restore_off(off);
    return;
  }
  size_t n = strlen(hex) / 2;
  if (n == 0 || n > 32) return;
  std::vector<uint8_t> buf(n);
  for (size_t i = 0; i < n; i++) {
    unsigned v = 0;
    sscanf(hex + i * 2, "%2x", &v);
    buf[i] = (uint8_t)v;
  }
  ywp_write_bytes(off, buf.data(), n);
}

static void apply_speed3(bool enable) {
  // 洞窟パッチはバージョン不一致で落ちやすいので注意
  if (!enable) {
    restore_off(ywp::off::SpeedCave + 0x00);
    restore_off(ywp::off::SpeedCave + 0x04);
    restore_off(ywp::off::SpeedCave + 0x08);
    restore_off(ywp::off::SpeedCave + 0x0C);
    restore_off(ywp::off::SpeedJump);
    return;
  }
  patch_hex(ywp::off::SpeedCave + 0x00, "0008611E", true);
  uint32_t w = (0x1E601000u | (0x08u << 13) | 2u);
  uint8_t b[4] = {
      (uint8_t)(w & 0xff), (uint8_t)((w >> 8) & 0xff),
      (uint8_t)((w >> 16) & 0xff), (uint8_t)((w >> 24) & 0xff)};
  ywp_write_bytes(ywp::off::SpeedCave + 0x04, b, 4);
  patch_hex(ywp::off::SpeedCave + 0x08, "0008621E", true);
  patch_hex(ywp::off::SpeedCave + 0x0C, "13181914", true);
  patch_hex(ywp::off::SpeedJump, "EBE7E617", true);
}

static void apply_clear_time10(bool enable) {
  const char *h = "420180D2";
  patch_hex(ywp::off::ClearTimeSec, h, enable);
  patch_hex(ywp::off::ClearTimeL1, h, enable);
  patch_hex(ywp::off::ClearTimeL2, h, enable);
  patch_hex(ywp::off::ClearTimeE1, h, enable);
  patch_hex(ywp::off::ClearTimeE2, h, enable);
  patch_hex(ywp::off::ClearTimeE3, h, enable);
}

bool ywp_apply_named(const char *name, bool enable) {
  if (!name) return false;
  if (!ywp_patch_init()) return false;

  if (strcmp(name, "speed3") == 0) {
    apply_speed3(enable);
    return true;
  }
  if (strcmp(name, "onepan") == 0) {
    patch_hex(ywp::off::HP, "49010A4B", enable);
    return true;
  }
  if (strcmp(name, "invincible") == 0) {
    patch_hex(ywp::off::Invincible, "E0031FAA", enable);
    return true;
  }
  if (strcmp(name, "skill") == 0) {
    patch_hex(ywp::off::Skill, "E103261E", enable);
    return true;
  }
  if (strcmp(name, "fever") == 0) {
    patch_hex(ywp::off::Fever, "E8031F2A", enable);
    return true;
  }
  if (strcmp(name, "bonus") == 0) {
    patch_hex(ywp::off::Bonus, "3F00086B", enable);
    return true;
  }
  if (strcmp(name, "nodrop") == 0) {
    patch_hex(ywp::off::NoDrop, "00008052", enable);
    return true;
  }
  if (strcmp(name, "straight") == 0) {
    patch_hex(ywp::off::Straight, "E203271E", enable);
    return true;
  }
  if (strcmp(name, "result_skip") == 0) {
    patch_hex(ywp::off::ResultSkip, "1F040071", enable);
    return true;
  }
  if (strcmp(name, "levelup_skip") == 0) {
    // HTMLで使えていた値。合わない場合は NOP: 1F2003D5
    patch_hex(ywp::off::LevelUpSkip, "C7050014", enable);
    return true;
  }
  if (strcmp(name, "clear_time10") == 0) {
    apply_clear_time10(enable);
    return true;
  }
  return false;
}

static const char *kNames[] = {
    "speed3",       "onepan",        "invincible", "skill",
    "fever",        "bonus",         "nodrop",     "straight",
    "result_skip",  "levelup_skip",  "clear_time10",
    nullptr};

const char *const *ywp_feature_names(int *count) {
  int n = 0;
  while (kNames[n])
    n++;
  if (count)
    *count = n;
  return kNames;
}
