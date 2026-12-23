// ============================================================
// LAAP 配置（NVS 持久化；缺键=默认值）。
// 并发约定：cfg 有两个运行时写方——MCP consciousness.tune 与
// Web /api/config POST，二者一律经 cfg_set_field() 写入（static
// std::mutex 做写写互斥，逐 key clamp 后赋值）。读侧（laap_life
// 心跳每拍读）无锁是既定取舍：Xtensa 32 位对齐读不撕裂，且
// 读频率远高于写，加锁不划算。
// ============================================================
#include "laap_config.h"
#include <nvs_flash.h>
#include <nvs.h>
#include <esp_log.h>
#include <cstring>
#include <mutex>

static const char* TAG = "laap_cfg";
static const char* NS = "laap";

namespace laap {

Config cfg;

// 写写互斥锁：仅护 cfg 的运行时字段写入，不护 load()（load 只在
// 启动期、任务起来之前调用）与 save()（各写方调完 cfg_set_field
// 后自行决定是否持久化）。
static std::mutex s_cfg_mtx;

// 载入后夹取合法域（防 NVS 残留/手改越界）
static void clamp_cfg(Config& c) {
  if (c.expressCdMin > 240) c.expressCdMin = 240;
  if (c.expressDayMax > 20) c.expressDayMax = 20;
  if (c.soulmeetDayMax > 20) c.soulmeetDayMax = 20;
  if (c.idleSilenceMin > 1440) c.idleSilenceMin = 1440;
  if (c.idleEveryMin > 1440) c.idleEveryMin = 1440;
  if (c.quietStart < 0 || c.quietStart > 23) c.quietStart = 23;
  if (c.quietEnd < 0 || c.quietEnd > 23) c.quietEnd = 6;
  if (c.screenOffMin > 240) c.screenOffMin = 240;
}

bool cfg_set_field(const char* key, long v) {
  // clamp 边界与 main/laap_web.cc 旧 apply_cfg_field 一致（写侧真源迁移）
  if (key == nullptr) return false;
  std::lock_guard<std::mutex> lk(s_cfg_mtx);
  if (strcmp(key, "express_cd_min") == 0) {
    cfg.expressCdMin = (uint32_t)(v < 0 ? 0 : v > 240 ? 240 : v);
  } else if (strcmp(key, "express_day_max") == 0) {
    cfg.expressDayMax = (uint32_t)(v < 0 ? 0 : v > 20 ? 20 : v);
  } else if (strcmp(key, "soulmeet_day_max") == 0) {
    cfg.soulmeetDayMax = (uint32_t)(v < 0 ? 0 : v > 20 ? 20 : v);
  } else if (strcmp(key, "idle_silence_min") == 0) {
    cfg.idleSilenceMin = (uint32_t)(v < 0 ? 0 : v > 1440 ? 1440 : v);
  } else if (strcmp(key, "idle_every_min") == 0) {
    cfg.idleEveryMin = (uint32_t)(v < 0 ? 0 : v > 1440 ? 1440 : v);
  } else if (strcmp(key, "quiet_start") == 0) {
    cfg.quietStart = (int)(v < 0 ? 0 : v > 23 ? 23 : v);
  } else if (strcmp(key, "quiet_end") == 0) {
    cfg.quietEnd = (int)(v < 0 ? 0 : v > 23 ? 23 : v);
  } else if (strcmp(key, "screen_off_min") == 0) {
    cfg.screenOffMin = (uint32_t)(v < 0 ? 0 : v > 240 ? 240 : v);
  } else {
    return false;
  }
  return true;
}

bool Config::load() {
  // 上限为有意保留：命名空间“打不开”= 从未写过配置（健康检查语义沿用 M2）
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
  uint32_t u = 0;
  int32_t i = 0;
  if (nvs_get_u32(h, "exprCd", &u) == ESP_OK) expressCdMin = u;
  if (nvs_get_u32(h, "expDay", &u) == ESP_OK) expressDayMax = u;
  if (nvs_get_u32(h, "smDay", &u) == ESP_OK) soulmeetDayMax = u;
  if (nvs_get_u32(h, "idleSil", &u) == ESP_OK) idleSilenceMin = u;
  if (nvs_get_u32(h, "idleEvr", &u) == ESP_OK) idleEveryMin = u;
  if (nvs_get_i32(h, "quietSt", &i) == ESP_OK) quietStart = (int)i;
  if (nvs_get_i32(h, "quietEn", &i) == ESP_OK) quietEnd = (int)i;
  if (nvs_get_u32(h, "scrOff", &u) == ESP_OK) screenOffMin = u;
  nvs_close(h);
  clamp_cfg(*this);
  return true;
}

bool Config::save() {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
    ESP_LOGE(TAG, "NVS 命名空间打开失败");
    return false;
  }
  // 审查 D-P3：逐键返回值全查——NVS 近满时单个 set 可能静默失败但 commit 仍 OK，
  // 只看 commit 会报成功而半数键没存，重启后半数配置回默认
  bool ok = true;
  ok &= (nvs_set_u32(h, "exprCd", expressCdMin) == ESP_OK);
  ok &= (nvs_set_u32(h, "expDay", expressDayMax) == ESP_OK);
  ok &= (nvs_set_u32(h, "smDay", soulmeetDayMax) == ESP_OK);
  ok &= (nvs_set_u32(h, "idleSil", idleSilenceMin) == ESP_OK);
  ok &= (nvs_set_u32(h, "idleEvr", idleEveryMin) == ESP_OK);
  ok &= (nvs_set_i32(h, "quietSt", (int32_t)quietStart) == ESP_OK);
  ok &= (nvs_set_i32(h, "quietEn", (int32_t)quietEnd) == ESP_OK);
  ok &= (nvs_set_u32(h, "scrOff", screenOffMin) == ESP_OK);
  ok &= (nvs_commit(h) == ESP_OK);
  nvs_close(h);
  if (!ok) ESP_LOGE(TAG, "NVS 配置保存不完整（部分键写入失败）");
  return ok;
}

}  // namespace laap