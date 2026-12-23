#include "laap_snap.h"
#include "laap_fs.h"
#include "laap_memory.h"   // 恢复后 memory.onRestored() 对齐 RAM 计数
#include "laap_skills.h"   // 恢复 skills 后 invalidateCache()（RAM 旧表不得覆盖恢复结果）
#include <cstring>
#include <cstdio>
#include <ctime>
#include <atomic>
#include <mutex>
#include <esp_log.h>

static const char* TAG = "laap_snap";

namespace laap {

struct SnapEntry {
  const char* name;
  const char* path;
};
// 快照链覆盖全部"自我"载体（与原版一致；本移植版无 emb 向量文件）
// P0-3（2026-12-21 调研落地）：goals 也进快照链——goal_update/rules.apply/skills.teach
// 三个自进化写入点先快照再写，坏写可回滚（2612.01076 checkpoint-resume 思路）
static const SnapEntry SNAPS[] = {
  { "semantic",  "/mem/semantic.txt"  },
  { "episodes",  "/mem/episodes.jsonl" },
  { "evolution", "/evolution.json"    },
  { "rules",     "/mem/rules.txt"     },
  { "skills",    "/mem/skills.txt"    },
  { "relations", "/mem/relations.jsonl" },
  { "goals",     "/mem/intents.txt"   },
  { "lessons",   "/mem/lessons.txt"   },
};
static const int SNAP_N = (int)(sizeof(SNAPS) / sizeof(SNAPS[0]));
static const char* SNAP_DIR = "/snap";
static const int SNAP_KEEP = 3;
static const uint32_t SNAP_MIN_INTERVAL_S = 12UL * 3600UL;   // 自动档节流

static const SnapEntry* findEntry(const char* name) {
  for (int i = 0; i < SNAP_N; i++)
    if (strcmp(SNAPS[i].name, name) == 0) return &SNAPS[i];
  return nullptr;
}

static bool dirReady() {
  static bool s_ok = false;
  if (s_ok) return true;
  fs_mkdir(SNAP_DIR);
  s_ok = fs_exists(SNAP_DIR);
  return s_ok;
}

// 分块拷贝（episodes.jsonl 可到数百 KB；PSRAM 缓冲整读整写，内部堆零大块）
static bool copyFile(const std::string& dst, const std::string& src) {
  size_t len = 0;
  char* buf = fs_read_alloc(src, 1 << 20, len);   // 1MB 顶格（episodes 远小于此）
  if (buf == nullptr) {
    if (fs_size(src) == 0) return fs_write_buf(dst, "", 0);   // 源为空文件=合法空拷贝
    return false;
  }
  bool ok = fs_write_buf(dst, buf, len);
  free(buf);
  return ok;
}

static std::string snapPath(const char* name, int ver) {
  return std::string(SNAP_DIR) + "/" + name + "." + std::to_string(ver);
}

bool laapSnapMake(const char* name, bool force) {
  static std::mutex s_snapMux;   // 对抗审查 P3：心跳 case7 与 httpd/协议任务调用点并发
  std::lock_guard<std::mutex> g(s_snapMux);   // 时 tmp 路径互踩损快照链（低频操作，代价可忽略）
  const SnapEntry* e = findEntry(name);
  if (e == nullptr || !dirReady()) return false;
  if (!fs_exists(e->path)) return false;          // 源文件还没有（首次启动）→ 没什么可拍
  std::string newest = snapPath(name, 1);
  if (!force && fs_exists(newest)) {
    uint32_t lw = fs_mtime(newest);
    bool clockOk = time(nullptr) > 1700000000;    // 本机时钟是否可信
    bool skip = false;
    if (!clockOk) {
      skip = true;                // 自己的钟都不准，没法判新旧：宁可不拍（mtime 全是假的）
    } else if (lw < 1700000000) {
      skip = false;               // 旧快照写于无时钟期：时间不可考 → 放行重拍，
                                  // 新快照写入真 mtime 后节流才恢复正常（否则节流永久锁死）
    } else {
      uint32_t ageS = (uint32_t)((long)time(nullptr) - (long)lw);
      skip = (ageS < SNAP_MIN_INTERVAL_S);
    }
    if (skip) return false;       // 自动档跳过
  }
  // 先写 tmp 再轮换再转正（原版 v3.51 审计：copyFile 失败时轮换未动、旧版保留）
  std::string tmp = newest + ".tmp";
  fs_remove(tmp);
  if (!copyFile(tmp, e->path)) {
    fs_remove(tmp);
    ESP_LOGW(TAG, "%s 快照写入失败（轮换未动，旧版保留）", name);
    return false;
  }
  for (int v = SNAP_KEEP; v >= 2; v--) {          // .2→.3，.1→.2（老的被挤掉）
    std::string from = snapPath(name, v - 1), to = snapPath(name, v);
    fs_remove(to);
    if (fs_exists(from)) fs_rename(from, to);
  }
  fs_remove(newest);
  fs_rename(tmp, newest);
  ESP_LOGI(TAG, "%s 已快照（%s）", name, e->path);
  return true;
}

void laapSnapAll(bool force) {
  for (int i = 0; i < SNAP_N; i++) laapSnapMake(SNAPS[i].name, force);
}

bool laapSnapRestore(const char* name, int ver) {
  const SnapEntry* e = findEntry(name);
  if (e == nullptr || ver < 1 || ver > SNAP_KEEP || !dirReady()) return false;
  std::string src = snapPath(name, ver);
  if (!fs_exists(src)) return false;
  {   // 空快照拒绝恢复（写失败可能留下空壳占着版本号，恢复=把自我清成白纸）
    size_t sz = fs_size(src);
    if (sz == 0) { ESP_LOGW(TAG, "%s v%d 是空快照，拒绝恢复", name, ver); return false; }
    // 内容最小校验：首字节须可打印或 UTF-8 高字节（空壳/纯垃圾防得住，半损坏防不住）
    size_t len = 0;
    char* p = fs_read_alloc(src, 64, len);
    if (p != nullptr) {
      char c = p[0];
      free(p);
      bool looksOk = (c >= 0x20 && c != 0x7F) || (unsigned char)c >= 0x80;
      if (!looksOk) { ESP_LOGW(TAG, "%s v%d 内容非文本格式，拒绝恢复", name, ver); return false; }
    }
  }
  // 先拷到 .rest 转正前不碰活文件；.pre 回滚备份失败即中止（盘满时恢复到一半
  // 失败="活文件已截断+无后悔药"双重灾难）
  std::string prePath = std::string(SNAP_DIR) + "/" + name + ".pre";
  if (fs_exists(e->path)) {
    fs_remove(prePath + ".tmp");
    if (!copyFile(prePath + ".tmp", e->path)) {
      fs_remove(prePath + ".tmp");
      ESP_LOGW(TAG, "%s .pre 备份失败（盘满？），中止恢复", name);
      return false;
    }
  }
  std::string restPath = std::string(SNAP_DIR) + "/" + name + ".rest";
  fs_remove(restPath);
  if (!copyFile(restPath, src)) {
    fs_remove(restPath);
    fs_remove(prePath + ".tmp");
    ESP_LOGW(TAG, "%s 恢复拷贝失败（活文件未动）", name);
    return false;
  }
  fs_remove(e->path);
  if (!fs_rename(restPath, e->path)) {
    // rename 失败（几乎不可能——同目录原子替换；防御）：活文件已被删，回滚 .pre
    ESP_LOGE(TAG, "%s 转正失败，尝试从 .pre 回滚", name);
    if (fs_exists(prePath + ".tmp")) {
      fs_rename(prePath + ".tmp", e->path);
      fs_remove(prePath);
    }
    return false;
  }
  if (fs_exists(prePath + ".tmp")) {
    fs_remove(prePath);
    fs_rename(prePath + ".tmp", prePath);
  }
  memory.onRestored();   // 恢复后对齐 RAM 计数（工作环下次 reload 时重建）
  if (std::string(name) == "skills") skills.invalidateCache();   // 对抗审查 P2-5：RAM 旧表
  ESP_LOGI(TAG, "%s 已恢复到第 %d 版（原状态在 .pre）", name, ver);   // 不失效=下次 save 把恢复撤销
  return true;
}

std::string laapSnapListText() {
  std::string t;
  for (int i = 0; i < SNAP_N; i++) {
    t += SNAPS[i].name;
    t += " (";
    t += SNAPS[i].path;
    t += "):";
    bool any = false;
    for (int v = 1; v <= SNAP_KEEP; v++) {
      std::string p = snapPath(SNAPS[i].name, v);
      if (!fs_exists(p)) continue;
      uint32_t lw = fs_mtime(p);
      t += " v" + std::to_string(v) + "=" + std::to_string(fs_size(p) / 1024) + "KB/";
      t += (lw < 1700000000) ? "时间未知"
                             : (std::to_string(((long)time(nullptr) - (long)lw) / 3600L) + "h前");
      any = true;
    }
    t += any ? "\n" : " 无快照\n";
  }
  return t;
}

bool laapSnapRestoreByIndex(int idx) {
  if (idx < 0 || idx >= SNAP_N * SNAP_KEEP) return false;
  int file = idx / SNAP_KEEP, ver = idx % SNAP_KEEP + 1;
  return laapSnapRestore(SNAPS[file].name, ver);
}

// ---- 队列化恢复（审计 P1，2026-12-22）：httpd 直接执行恢复与心跳写点（淘汰重写/
// lessons_save/goal_update…）零互斥，恢复中途并发写自我文件=内容竞争。改为 httpd
// 只入队、心跳拍尾单写者取走执行（心跳上下文与所有写点天然串行）。
// SNAP_N 未导出：边界判断留在本文件内，请求时即拒非法 idx。
// 单槽 int（新请求覆盖旧请求足够——面板一次只发起一路恢复），-1=无请求
static std::atomic<int> s_restoreReq{-1};

void laapSnapRequestRestore(int idx) {
  if (idx < 0 || idx >= SNAP_N * SNAP_KEEP) {
    ESP_LOGW(TAG, "恢复请求 idx=%d 越界（合法 0..%d），已拒绝", idx, SNAP_N * SNAP_KEEP - 1);
    return;
  }
  s_restoreReq.store(idx, std::memory_order_release);
}

int laapSnapTakeRestoreRequest() {
  return s_restoreReq.exchange(-1, std::memory_order_acq_rel);
}

}  // namespace laap
