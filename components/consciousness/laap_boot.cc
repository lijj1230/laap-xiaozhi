#include "laap_boot.h"
#include "laap_config.h"
#include "laap_fs.h"
#include "laap_cognition.h"
#include "laap_memory.h"
#include "laap_skills.h"
#include "laap_rules.h"
#include "laap_life.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <mbedtls/platform.h>
#include <cstdlib>
#include <cstdio>

static const char* TAG = "laap_boot";

namespace laap {

// ---- mbedtls 大块分配路由 PSRAM（移植自 laap-esp32 tlsheap 教训，2026-10-11 回港）----
// TLS 握手要一整块连续内部内存；长会话把内部堆打碎后（实测最大块跌到 28KB），
// 搜索/视觉/云连接的 TLS 全被挡（搜索门禁软失败="用不了"）。把 ≥6KB 的 TLS
// 分配放 PSRAM——内部峰值 ~42KB→~8KB（laap-esp32 实测），同时压低
// "分配失败=abort(panic)" 的风险。PSRAM 不可用则自动回落内部堆。
static void* tls_calloc_pref_psram(size_t n, size_t sz) {
  if (n != 0 && sz != 0 && n * sz >= 6144) {
    void* p = heap_caps_calloc(n, sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p) return p;
  }
  return calloc(n, sz);
}
static void tls_free_shim(void* p) { free(p); }

bool consciousness_init() {
  ESP_LOGI(TAG, "LAAP 意识组件初始化（纯本地+云注入）…");
  // 必须在任何 TLS 使用之前装上（云端 WS/搜索/视觉上传全受益）
  // 返回值未查=路由失败静默回落内部堆、28KB 碎片问题无声复发（审计 2026-12-21 P2）
  if (mbedtls_platform_set_calloc_free(tls_calloc_pref_psram, tls_free_shim) != 0) {
    ESP_LOGW(TAG, "mbedtls 分配器路由 PSRAM 失败——TLS 大块将回落内部堆");
  }
  cfg.load();            // NVS → 配置（意识节奏等本地键）
  if (!memory.begin()) {
    ESP_LOGE(TAG, "conscious 分区挂载失败——记忆/技能/规则本次降级为不可持久");
    return false;
  }
  mind.begin();          // 加载进化状态，世代+1
  ESP_LOGI(TAG, "认知核心就绪：世代 G%lu，记忆 %u 条，规则 %d 条",
           (unsigned long)mind.generation(), (unsigned)memory.count(), rules.count());
  life_start();          // 黑匣子 + SNTP + 意识心跳任务（挂载失败不启动，避免半态写盘）
  return true;
}

const char* consciousness_status_line() {
  static char buf[96];
  snprintf(buf, sizeof(buf), "G%lu mem=%u mood=%s goal=%s",
           (unsigned long)mind.generation(), (unsigned)memory.count(),
           mind.moodKey(), mind.goalCn());
  return buf;
}

}  // namespace laap
