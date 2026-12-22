#pragma once
// ============================================================
// LAAP-lite 记忆系统（移植自 laap-esp32 laap_memory，语义 1:1）
//   工作记忆环（40 条常驻）+ 情景记忆（episodes.jsonl 权重淘汰）
//   + 关系记忆（偏好/承诺/边界）；召回=关键词通道（语义向量已删，MCP-first）
// 存储：conscious 分区 /mem/（laap_fs 垫片）
// ============================================================
#include <string>
#include <cstdint>
#include <vector>
#include <mutex>
#include <atomic>

namespace laap {

class MemorySystem {
public:
  bool begin();                                          // 挂载+残尾修复+计数+净化+重建工作环
  void logEvent(const char* role, const std::string& text);   // 工作环+情景记忆
  // P1-2 目标工作事件：importance 固定较高并带目标标签（检索时按 goal 加权）
  void logGoalEvent(const char* role, const std::string& text, const std::string& goal);
  std::string recentContext(int maxChars);
  // recentContextExcluding/recentTurns/clearAll 已删（2026-12-21 审计：零调用死接口）

  // 召回：关键词通道+关系事实，资源适配度调制深度（语义向量已删，MCP-first 简化）
  std::string recallSmart(const std::string& query, int maxChars, bool allowNet = true);

  // 关系记忆
  std::string relationsFor(const std::string& query, const std::string& goal, int maxLines);
  int relationsApply(const std::string& llmText);        // 「类型|内容」行解析落盘，返回新增数
  std::string relationsText() const;

  // 情绪精标注（夜间批量改写记忆的 m 字段；行号口径与 tidy 一致）
  int moodApply(const std::string& llmText);

  void rememberBoost(const std::string& fragment);       // 记忆强化（权重 +0.5，上限 5）
  std::string semantic() const;
  void setSemantic(const std::string& s);
  // 晨间整理行号保护窗口（laap_life 在 context→apply 之间置位）：挂起期间
  // appendEpisodic 不触发权重淘汰重写，防绝对行号前移=apply 删错行
  void setRewriteSuspend(bool v) { rewriteSuspend_.store(v, std::memory_order_relaxed); }
  // "12. {json}"（绝对行号）。maxBytes=内部堆输出上限，超出时丢最旧行
  // （面板/晨间整理可能一次要 300 行；不设上限时 std::string 增长需要连续
  //   大块内部内存——长会话后最大块仅 ~28KB，分配失败在 -fno-exceptions 下=abort）
  // includeTombstones=true 供星图通道：墓碑行也输出（行号=0，前端画虚影）；
  // 默认 false 供晨间整理素材：墓碑除名（行号=有效行，云端不可见已删除的记忆）
  std::string episodicNumberedTail(int n, size_t maxBytes = 12000,
                                   bool includeTombstones = false);
  void applyTidyOps(const std::string& opsJson);         // [{"n":行号,"op":"del"}] ≤12 条
  float noveltyOf(const std::string& text);              // 新颖度 0..1（-1=无法评估；关键词基线）
  void onRestored();                                     // 快照恢复后对齐 RAM 计数
  void reloadWork();                                     // 从盘上末段重建工作环

  uint32_t count() const;

  // 最近一条情景记忆的写时重要性（1..5，logGoalEvent 更新）。
  // 消费方：laap_life 的"未反思重要性累积"（C4 反思阈值触发）。
  // atomic：写=logGoalEvent（心跳/协议任务都可能），读=心跳。int 足够。
  std::atomic<int> lastImp{2};

private:
  static const int WORK_MAX = 40;
  std::string work_[WORK_MAX];
  int workHead_ = 0, workLen_ = 0;
  uint32_t count_ = 0;
  // 跨任务串行：心跳写（记账/整理）与协议任务、httpd 任务读（召回/面板）并发。
  // 递归锁：recallSmart→relationsFor、logEvent→appendEpisodic→rewrite 等内部再入
  mutable std::recursive_mutex mux_;
  // imp=重要性 1..5（P1-2）；grade='M'ajor 永久保护 /'N' 常规 /'X' 噪音（加速淘汰、
  // 不召回）；goal=目标标签（仅目标工作事件，≤24B）
  void appendEpisodic(const char* role, const std::string& rawText,
                      uint8_t imp = 2, const std::string& goal = "", char grade = 'N');
  void rewriteEpisodicByScore();
  std::atomic<bool> rewriteSuspend_{false};   // true=晨间整理窗口，挂起淘汰重写
};

extern MemorySystem memory;

}  // namespace laap
