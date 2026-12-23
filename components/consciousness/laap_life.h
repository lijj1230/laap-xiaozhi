#pragma once
// ============================================================
// LAAP-lite 意识心跳（纯本地意识 + 云注入，MCP-first 架构）
//   独立 FreeRTOS 任务，10s 一拍：PSI tick / 对话记账消化 / 预期结算 /
//   表达链 / 独白链 / 黑匣子（重启原因）。无设备侧 AI 客户端——
//   说话经宿主 listen-detect 注入，由 xiaozhi 云 LLM+TTS 出声；
//   云端经 MCP 工具（main/laap_mcp_tools.cc）读取状态/查记忆/写技能。
//   线程模型：意识态只在心跳任务读写（单一写者）；
//   MCP 回调与宿主转发只入队/读快照。
// ============================================================
#include <string>

namespace laap {

using HostBusyFn = bool (*)();          // true = 宿主占着音频/对话（意识让路）
using HostSayFn = bool (*)(const std::string&);  // 注入说话；false=宿主拒收（未连接等）

void life_start();                               // boot 成功路径末调用：黑匣子+SNTP+任务
void life_set_host_busy(HostBusyFn fn);          // main 注入（DeviceState 忙闲探测）
void life_set_host_say(HostSayFn fn);            // main 注入（SendWakeWordDetected 适配器）
void life_set_screen(void (*fn)(bool on));       // main 注入（背光开关；闲置自动息屏）
void life_screen_wake();                         // 任意任务可调：立即点亮屏幕并重置闲置计时

// ---- 对话记账：A 通道（宿主旁听挂点，自动）+ B 通道（MCP log_turn，云端主动）----
// 双通道并存，内置去重：用户同文 180s 只记一次；每轮回复只记一条（首达优先）
void life_note_user(const std::string& text);                    // A①：stt 主人说的话
void life_note_assistant_sentence(const std::string& text);      // A②：tts sentence_start 句片
void life_note_assistant_done();                                 // A③：tts stop 整轮落账
void life_note_conversation(const std::string& userText, const std::string& assistantText);  // B

// ---- C 通道：相机落账（mcp_server 的 self.camera.take_photo 拍照成功后调用）----
// 云视觉服务的描述回来即"看见"：入队 → 心跳落世界模型/情景记忆/好奇满足
void life_note_vision(const std::string& question, const std::string& description);

// ---- D 通道：云情绪回灌（宿主 llm 消息的 emotion 字段，服务器侧情绪分析）----
void life_note_cloud_emotion(const std::string& mood);

// ---- 其余 MCP 工具接口（MCP 工具默认在主任务执行；标记 run_off_main 的
//      重工具在 mcp_worker 任务执行——两者都只入队/读锁内快照，本接口集安全）----
std::string life_status_snapshot();              // 意识状态 JSON（mutex 快照，无撕裂）
std::string life_recall(const std::string& query, int maxChars);  // 关键词召回
bool life_remember(const std::string& fragment); // 记忆强化（权重 +0.5）
// 进化提案（P1.5）：学习中发现的可改进固件/能力的想法 → i=5 高重要性记忆，
// PC 侧下次连设备时经 /api/memory?q=进化提案 收割 → 仿真/改码/烧录
bool life_record_insight(const std::string& insight);
bool life_teach_skill(const std::string& trigger, const std::string& instruction);
std::string life_apply_rules(const std::string& rulesText);   // 合并语义；返回当前完整规则表
std::string life_add_intent(const std::string& text);         // 返回可读结果（含"已存在"）
// ---- C4 自生技能闭环（v2.9.0）：云端提案→回放验证→试用结算→A/B 退役 ----
std::string life_propose_skill(const std::string& trigger, const std::string& instruction,
                               const std::string& why);       // 入候选区（含查重/容量/自指防护）
std::string life_judge_skill(int idx, bool good);             // 回放验证裁决（内部带元认知门控+快照+留痕）
std::string life_retire_skill(const std::string& trigger);    // 主人/面板手动退役自生技能

// ---- 故障日志（self.upload_crash_log 后端）：崩溃史硬文件，与可淘汰的记忆分开 ----
std::string life_crash_log_read(int maxBytes);   // 读尾部（最新崩溃优先）；空=无记录

// 快照恢复 lessons 后必须调（审查 D-P1）：RAM 的 s_lessons[] 是启动时装载的旧值
void life_lessons_reload();

// ---- 意向内部通道：思考/整理只在内核留记录，不出声（2026-11-13 定案）----
// goal_context/goal_update MCP 后端
std::string life_goal_context();
bool life_goal_update(const std::string& textOrPrefix, uint8_t action,
                      const std::string& note, uint8_t* statusOut);
void life_note_goal_update_seen();   // 内部：goal_update 调用后标记"本会话已写回"
// P1-4 autotelic-lite：云端提案新目标（进提案区，主人确认后才入目标板）
std::string life_propose_goal(const std::string& text);

// ---- 晨间反思（原版夜间任务链的 MCP 化：云 LLM 出判断，设备执行变更）----
// 梦/睡时整理语义：心跳在清晨触发，云 LLM 调 context 取素材 → apply 提交变更
std::string life_review_context(int lastN);   // 反思素材（只读；协议任务上下文安全）
bool life_review_apply(const std::string& moodLines, const std::string& tidyOps,
                       const std::string& relationLines, const std::string& summary);

}  // namespace laap
