#pragma once
// ============================================================
// LAAP 配置（NVS 持久化；缺键=默认值）。MCP-first：AI 客户端全归
// xiaozhi 云，设备侧零 API Key；本结构=意识节奏运行时调参落点
// （consciousness.tune MCP 工具写入，心跳每拍读取）。
// ============================================================
#include <cstdint>
#include <string>

namespace laap {

struct Config {
  // 节奏（M6 实机标定后由 tune 工具运行时可调）
  // idleSilenceMin/idleEveryMin 自独白静默化（2026-11-13）后控制的是**静默内省**
  // 的节奏（想/整理只在内核留记录不出声）——历史字段名保留，文案一律叫"内省"
  uint32_t expressCdMin = 5;      // 主动表达最小冷却（分钟；0=无冷却）
  uint32_t expressDayMax = 3;     // 反打扰预算：每日主动搭话上限（次；0=不限）
  uint32_t soulmeetDayMax = 6;    // 反打扰预算：每日魂会（含提前整理）上限（次；0=不限）
  uint32_t idleSilenceMin = 10;   // 内省起始静默（分钟）
  uint32_t idleEveryMin = 20;     // 内省间隔（分钟；0=关闭内省）
  int quietStart = 23;            // 静音窗起（含；0-23）
  int quietEnd = 6;               // 静音窗止（不含；0-23）
  uint32_t screenOffMin = 1;      // 闲置息屏（分钟；0=不息屏）
  bool load();                    // NVS → 内存（缺键回退默认；命名空间缺失=false）
  bool save();                    // 内存 → NVS
};

extern Config cfg;

// 线程安全的字段写入（写写互斥）。key 为 express_cd_min / express_day_max /
// soulmeet_day_max / idle_silence_min / idle_every_min / quiet_start /
// quiet_end / screen_off_min 之一时命中：
// 完成 clamp 后赋值并返回 true；否则不动 cfg 返回 false。
// 双写方（MCP consciousness.tune / Web /api/config POST）均须走此入口，
// 禁止各自内联 clamp+赋值互踩。读侧（laap_life 心跳每拍读）无锁是既定
// 取舍：Xtensa 32 位对齐读不撕裂，单字段读无需加锁。
bool cfg_set_field(const char* key, long v);

}  // namespace laap