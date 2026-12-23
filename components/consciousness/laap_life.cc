#include "laap_life.h"
#include "laap_config.h"   // 节奏运行时配置（NVS；consciousness.tune 写入）
#include "laap_memory.h"
#include "laap_fs.h"        // lessons/rhythm/identity 持久化
#include "laap_cognition.h"
#include "laap_skills.h"
#include "laap_rules.h"
#include "laap_imu.h"     // QMI8658：世界模型 motion 通道
#include "laap_organism.h"   // P2 Core War 式自复制沙盒（空闲玩具层）
#include "laap_util.h"   // json_escape（快照内嵌技能/规则/目标文本）
#include "laap_r0.h"     // R0 ESN 世界预测环（2026-12-21 补移植——审计遗漏项）
#include "laap_snap.h"   // 自我快照/回滚（夜间整理链的后悔药——审计遗漏项）

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <esp_sntp.h>
#include <driver/temperature_sensor.h>   // 主控内置 die 温：bodyTempC 通道
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <time.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <atomic>
#include <deque>
#include <utility>
#include "esp_attr.h"    // RTC_NOINIT_ATTR（黑匣子现场跨重启保持）

static const char* TAG = "laap_life";

namespace laap {

// ============================================================
// 节奏参数已迁入 NVS（laap_config；缺键=默认）；本文件只保留拍频
// ============================================================
static const TickType_t BEAT = pdMS_TO_TICKS(10000);  // 10s 心跳拍

// ---- 单一写者原则：意识态只在本任务读写；外部请求只入队/拷贝 ----
static std::mutex s_noteMux;
// 队列元素：0=主人话 1=云端回复；2=记忆强化 3=教技能 5=新意图 6=看见（相机）
//            7=晨间整理（\x1F 分四段：情绪改写|删除ops|关系行|自我总结） 8=云情绪回灌
static std::deque<std::pair<uint8_t, std::string>> s_notes;
static HostBusyFn s_hostBusy = nullptr;
static bool s_sawUserSinceExp = false;       // 预期武装后有无对话动静
static size_t s_lastUserLen = 0;             // 最近的用户话语长度（回复到达时进化用）
static uint32_t s_lastInjectMs = 0;          // 上次 detect 注入时刻（防连发）
// 息屏管理：宿主背光开关（main 注入）；有活动即亮、闲置 SCREEN_OFF_MIN 分钟熄
static void (*s_setScreen)(bool on) = nullptr;
static bool s_screenOff = false;
static uint32_t s_lastActiveMs = 0;

// ---- A+B 双通道记账去重（A=宿主旁听挂点自动 / B=MCP log_turn 云端主动）----
static std::string s_pairUser;               // 悬挂等待配对的 user 话
static std::string s_lastUserText;           // 用户内容去重（双通道同一条话只记一次）
static uint32_t s_lastUserTs = 0;
static bool s_asstLoggedThisTurn = false;    // 每轮回复只记一条（首达优先，另一通道丢弃）
static std::string s_asstBuf;                // A 通道句片累积（tts stop 整轮落账）

// 状态快照互斥：心跳任务更新（写者），MCP 回调读（拷贝）
static std::mutex s_snapMux;
static std::string s_statusSnap = "{}";
// 目标表快照（心跳同写者维护；MCP add_intent 去重直答读它——云端对同一目标
// 重复调 add_intent 时必须拿到 false 才能停：训练题"说说你想查证的当目标"曾把
// 模型自己答案里的"我想…"反复喂回 add_intent，形成 调用→重生成→再调用 死循环）
// 宿主注入回调（main 提供）：把想说的话经 listen-detect 发给云端，云 LLM+TTS 出声
static bool (*s_hostSay)(const std::string&) = nullptr;
// 主控内置 die 温传感器（启动时装好；nullptr=不可用，此时 bodyTempC=0 即未知）
static temperature_sensor_handle_t s_tsens = nullptr;

// ---- 心声门铃（M6 实测定稿的注入架构）----
// 服务端拒收长文本 detect（"Detect is only for wake words"），注入只发固定短敲门
// 文本 KNOCK；真正的心声内容挂 s_pendingSay，由云端调 get_status 时拉取。
// 生命周期：敲门成功挂起 → 云端回复落账（drain kind0/kind1）即清 → 15 分钟 TTL 兜底
static const char* KNOCK = "（心声）";
static std::string s_pendingSay;
static uint32_t s_pendingSayMs = 0;

// ---- 黑匣子现场（RTC 慢速内存；跨重启保持、冷上电随机清 magic）----
// IDF 无公开 panic hook（esp_panic_handler 是私有头），原版 Arduino panic
// 钩子抓 PC/回溯的机制无法平移——改为"喂狗式"：心跳每拍把此刻状态写进 RTC，
// 异常重启后读出，与复位原因一起进情景记忆（崩溃前在干什么可考）。
struct BlackboxRTC {
  uint32_t magic;      // 0x424B5831 "BKX1"（合法现场标志）
  uint32_t beatNo;     // 崩溃前心跳拍号
  uint32_t lastKind;   // 最近一次记账条目类型（8=云情绪…0=主人话）
  uint32_t heapMin;    // 内部堆历史最小块（碎片/泄漏现场）
  uint32_t upSec;      // 崩溃前已运行秒数
  uint32_t goalN;      // 当时目标数
};
static RTC_NOINIT_ATTR BlackboxRTC s_bbRtc;
static const uint32_t kBBMagic = 0x424B5831UL;

// ---- P1-1 教训候选（FGSE/Onus-lite）：候选 → 收魂证据 → 转正 ----
// P0-1 教训证据配对（RoVeRSI-lite，2026-12-21 调研）：教训带"来源目标"，
// 之后只有**同一目标的**成功会话才算证据（噪声反馈不配对=奖励复现错误）；
// 转正后同目标再空转=反证，降回候选（持续验证：保留/修改/移除）。
struct Lesson {
  std::string text;
  std::string goal;   // 来源目标正文前缀（旧格式无此字段=空，证据退回全局计数）
  uint8_t state;      // 0=候选 1=转正
  uint8_t hits;
  uint32_t ts;
};
static Lesson s_lessons[6];
static int s_lessonN = 0;

// ---- P2-1 主人作息直方图（潜世界模型）：24 格小时计数，喂 R3 先验 ----
static uint16_t s_ownerHour[24] = {0};
static bool s_hourDirty = false;
static uint32_t s_lastHourSaveMs = 0;

// ---- P2-2 身份连续性：首次启动时刻/启动次数（/mem/identity.txt）----
static uint32_t s_firstBootTs = 0;
static uint32_t s_bootCount = 0;

// ---- P1-3 容量预测门控（BodyFutures-lite）----
static int s_smFailStreak = 0;            // 连续魂会空转次数：≥2 时降频到 8h
static std::string s_councilLine;         // 最近一次魂议结论（快照可读）

// ---- P1-1/P1-2 元认知统计（MUSE-lite：历史统计外化，非自报；RAM 近期语义）----
// atomic（审查 B-P3）：写点在 life 循环，但 metacog_line/judgeCandidate（judge_skill
// 工具）读点在协议/web 任务——裸 uint32 跨核读撕裂风险（xtensa 32 位 atomic 无锁零开销）
static std::atomic<uint32_t> s_smTotal{0};   // 目标工作会话总数（结算口径）
static std::atomic<uint32_t> s_smIdleN{0};   // 其中空转数
static std::atomic<int> s_refuteStreak{0};   // 教训被连续反证次数（≥2=在用错误经验自改）；
                                             // atomic（审查 A-P3）：心跳写/协议任务 metacog_gate 读

static std::string metacog_line() {
  char b[160];
  int off = 0;
  int hit = mind.expHitPercent();
  if (hit < 0) {
    off = snprintf(b, sizeof(b), "预期命中无样本");
  } else {
    off = snprintf(b, sizeof(b), "预期命中%d%%", hit);
  }
  if (s_smTotal && off > 0 && off < (int)sizeof(b))
    off += snprintf(b + off, sizeof(b) - off, " 目标推进%u/%u",
                    (unsigned)(s_smTotal - s_smIdleN), (unsigned)s_smTotal);
  if (s_smFailStreak && off > 0 && off < (int)sizeof(b))
    off += snprintf(b + off, sizeof(b) - off, " 连续空转%d", s_smFailStreak);
  return off > 0 ? std::string(b, off) : std::string();
}

// true=允许自改（晨间整理的删记忆/改情绪）。冷启动样本不足放行；
// 教训连翻 2 次=当前行为依据有问题；成事率<50%=别再动自己的记忆。
static bool metacog_gate() {
  if (s_smTotal < 3) return true;
  if (s_refuteStreak >= 2) return false;
  return (s_smTotal - s_smIdleN) * 2 >= s_smTotal;
}

// ---- P0-5 心跳相位/占空比（TDM-lite）：微 epoch + 工作耗时 EMA ----
static uint32_t s_beatNo = 0;
static float s_workEmaMs = 5.0f;
static float s_dutyPct = 0.0f;

void life_set_host_busy(HostBusyFn fn) { s_hostBusy = fn; }
void life_set_host_say(bool (*fn)(const std::string&)) { s_hostSay = fn; }
void life_set_screen(void (*fn)(bool on)) { s_setScreen = fn; }

static void note_activity_locked() {
  // 活动即点亮屏幕（息屏后任何对话/工具动静都唤醒）
  if (s_screenOff && s_setScreen != nullptr) {
    s_setScreen(true);
    s_screenOff = false;
  }
  s_lastActiveMs = (uint32_t)(esp_timer_get_time() / 1000LL);
}

static void enqueue_note_locked(uint8_t kind, const std::string& text) {
  if (s_notes.size() >= 24) {
    // 晨间整理链（kind7）不可丢：丢=云端拿到的行号素材与 apply 提交对不上。
    // 溢出时优先挤掉最旧的非 kind7 条目，全是 kind7 才丢最旧（2026-12-21 审计 P2）
    size_t victim = 0;
    while (victim < s_notes.size() && s_notes[victim].first == 7) victim++;
    if (victim < s_notes.size()) s_notes.erase(s_notes.begin() + (long)victim);
    else s_notes.pop_front();
  }
  s_notes.emplace_back(kind, text);
  note_activity_locked();
}

static void enqueue_note(uint8_t kind, const std::string& text) {
  std::lock_guard<std::mutex> g(s_noteMux);
  enqueue_note_locked(kind, text);
}

// 任意任务可调（板级按钮回调等）：立即点亮 + 重置闲置计时
void life_screen_wake() {
  std::lock_guard<std::mutex> g(s_noteMux);
  note_activity_locked();
}

// A 通道①：stt（主人说的话）。同文 180s 去重——MCP log_turn 送来的 user_text 是同一句
// 唤醒词回声防御（2026-12-20）：语音唤醒（detect）会把"你好小智"回显成 stt；
// 播放音乐/自唤醒时歌词也会被误识别成唤醒词——这类只是噪音，不记记忆
// （真实说完唤醒词后的内容会以独立语句到达，不受影响）
static bool is_wake_echo(const std::string& t) {
  static const char* k[] = {"你好小智", "你好，小智", "你好小智。", "小智小智",
                            "嗨小智",  "你好小智！", "你好小智，", nullptr};
  for (int i = 0; k[i]; i++)
    if (t == k[i]) return true;
  return false;
}

void life_note_user(const std::string& text) {
  if (text.empty()) return;
  // 自家注入回声防御：服务端会把 detect 文本回显成 stt——那不是主人说话，不记账
  if (text.rfind("（设备固件自动注入", 0) == 0) return;
  if (text.rfind(KNOCK, 0) == 0) return;   // 心声门铃的回声
  if (is_wake_echo(text)) return;          // 唤醒词回声/自唤醒噪音
  uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  std::lock_guard<std::mutex> g(s_noteMux);
  if (text == s_lastUserText && nowMs - s_lastUserTs < 180000UL) return;   // B 通道的重复
  if (!s_pairUser.empty()) enqueue_note_locked(0, s_pairUser);   // 上条悬挂没等到回复：单独落账
  s_pairUser = text;
  s_lastUserText = text;
  s_lastUserTs = nowMs;
  s_asstLoggedThisTurn = false;   // 新一轮开始：回复记账名额重置
}

// A 通道②：tts sentence_start（回复句片累积；600B 上限防异常流灌爆）
void life_note_assistant_sentence(const std::string& text) {
  if (text.empty()) return;
  std::lock_guard<std::mutex> g(s_noteMux);
  // 600B 上限防异常流灌爆；整句超长时按剩余额度做字符边界截断
  if (s_asstBuf.size() < 600) s_asstBuf += utf8_cut(text, 600 - s_asstBuf.size());
}

// A 通道③：tts stop（整轮回复落账：与悬挂 user 成对，drain 侧触发进化/信任）
void life_note_assistant_done() {
  std::lock_guard<std::mutex> g(s_noteMux);
  std::string full;
  full.swap(s_asstBuf);
  if (full.empty() || s_asstLoggedThisTurn) return;   // 空/B 通道已记过这轮
  s_asstLoggedThisTurn = true;
  if (!s_pairUser.empty()) {
    enqueue_note_locked(0, s_pairUser);
    s_pairUser.clear();
  }
  enqueue_note_locked(1, full);
}

// B 通道：MCP log_turn / 宿主显式成对转发（user 与 assistant 可任一为空）
void life_note_conversation(const std::string& userText, const std::string& assistantText) {
  // 设备侧截断（工具属性上限是硬错误：云端超长会吃报错——2026-10-11 实测
  // log_turn assistant_text 221B 被拒；上限放宽+这里截断后永不报错）
  if (!userText.empty()) life_note_user(utf8_cut(userText, 300));   // 含双通道去重
  if (assistantText.empty()) return;
  std::string asst = utf8_cut(assistantText, 300);
  std::lock_guard<std::mutex> g(s_noteMux);
  if (s_asstLoggedThisTurn) return;                  // A 通道已记过这轮
  s_asstLoggedThisTurn = true;
  if (!s_pairUser.empty()) {
    enqueue_note_locked(0, s_pairUser);
    s_pairUser.clear();
  }
  enqueue_note_locked(1, asst);
}

// 行内分隔符消毒（审查 A-P3）：队列串按首个 '|' 拆字段，字段内容含 '|' 会
// 错位（与 life_add_intent/lesson_candidate 同款，这两处漏了 kind3/kind6）
static std::string strip_pipe(std::string v) {
  for (auto& c : v)
    if (c == '|' || c == '\n' || c == '\r') c = ' ';
  return v;
}

// C 通道：宿主相机（self.camera.take_photo）Explain 成功后调用——设备"看见"了。
// 云视觉服务的描述随拍随回；这里只入队，心跳任务统一落账（单一写者）
void life_note_vision(const std::string& question, const std::string& description) {
  if (description.empty()) return;
  enqueue_note(6, strip_pipe(utf8_cut(sanitize_utf8(question), 36)) + "|" +
                      strip_pipe(utf8_cut(sanitize_utf8(description), 180)));
}

// D 通道：云情绪回灌（宿主 llm 消息的 emotion；服务器侧情绪分析）
void life_note_cloud_emotion(const std::string& mood) {
  if (mood.empty()) return;
  enqueue_note(8, utf8_cut(mood, 16));
}

std::string life_status_snapshot() {
  std::lock_guard<std::mutex> g(s_snapMux);
  return s_statusSnap;
}

std::string life_recall(const std::string& query, int maxChars) {
  // 尊重调用方的长度请求（schema 50..500；旧钳制把 <100 静默放大到 200，
  // 云端明确要短召回省 token 时拿到的反而更长——2026-12-21 审计 P2）
  int mc = maxChars;
  if (mc < 50) mc = 50;
  if (mc > 500) mc = 500;
  return memory.recallSmart(utf8_cut(query, 24), mc, false);
}

bool life_remember(const std::string& fragment) {
  enqueue_note(2, utf8_cut(fragment, 60));
  return true;
}

// P1.5 进化提案：云端学习中发现的固件/能力改进想法 → 队列 → 心跳落【进化提案】记忆
// （importance=5 不会被淘汰；PC 侧 /api/memory?q=进化提案 收割）
bool life_record_insight(const std::string& insight) {
  std::string t = utf8_cut(sanitize_utf8(insight), 200);
  if (t.size() < 8) return false;
  enqueue_note(9, t);
  return true;
}

bool life_teach_skill(const std::string& trigger, const std::string& instruction) {
  enqueue_note(3, strip_pipe(utf8_cut(sanitize_utf8(trigger), 30)) + "|" +
                      strip_pipe(utf8_cut(sanitize_utf8(instruction), 90)));
  return true;
}

std::string life_apply_rules(const std::string& rulesText) {
  if (rulesText.empty()) return "未写入：规则文本为空";
  laapSnapMake("rules", true);   // P0-3：自进化写入点先强制快照（跳过 12h 节流），坏写可回滚
  bool ok = rules.apply(rulesText);   // 合并语义（见 laap_rules.cc）：绝不删未涉及的规则
  std::string cur = rules.text();
  std::string out = ok
      ? "已更新。当前完整规则表（无需再调 get_status 核对，也不要重复调用本工具）："
      : "无变化（与现状相同或解析不出规则行），当前完整规则表（不要重复调用本工具）：";
  int idx = 0;
  size_t pos = 0;
  while (!cur.empty() && pos <= cur.size()) {
    size_t nl = cur.find('\n', pos);
    std::string l = (nl == std::string::npos) ? cur.substr(pos) : cur.substr(pos, nl - pos);
    if (!l.empty()) { out += "\n"; out += std::to_string(++idx); out += ". "; out += l; }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return out;
}

std::string life_add_intent(const std::string& text) {
  // 归一化与 mind.addIntent 同款（60B 截断 + 行式分隔符消毒）。重复登记回可读文案
  // ——云端拿到"已存在"的明确句子才会停止重复调用（bool 时代的裸 false 易被忽略）
  std::string t = utf8_cut(text, 60);
  for (size_t p; (p = t.find('|')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\n')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\r')) != std::string::npos; ) t[p] = ' ';
  if (t.length() < 6) return "未登记：目标太短";
  // 全状态精确查重（锁内）：旧快照子串匹配有两个洞——新目标是 done 目标子串时
  // 漏过（云端拿到"已登记"但 addIntent 拒收）、新目标含旧目标时误拒（2026-12-21）
  if (mind.goalTextExists(t)) {
    ESP_LOGI(TAG, "add_intent 去重：目标已在心里「%s」", t.c_str());
    return "已在心里，未重复登记：「" + t + "」——不要再调用本工具，也不要重复已说过的话";
  }
  enqueue_note(5, t);
  return "已登记目标：「" + t + "」";
}

// ---- 目标推进闭环（P0）：goal_context/goal_update MCP 后端 ----
// 协议任务上下文安全：goalContext/goalUpdate 自带 intentsMux；update 只动目标文件
// （不入队），与心跳的目标变更互斥由同一把锁保证

// 会话事后账（P0）：knock_and_pend 成功时记录"这次自主会话围绕哪条目标、哪种链"；
// 云端回复落账（drain kind1）时按意图类校验是否写了 goal_update——写了=推进成功
// （信任+愉悦），没写=空转（信任微降、情景记忆留痕）。写者：心跳（knock/drain）+
// 协议任务（goal_update 置位），用独立小锁串行化
// 存目标**正文**而非下标：会话期间 MCP add_intent 入队落账/主人接受提案/满员挤位
// 都会让 goals_[] 位移，下标结算会把账记到另一条目标头上（2026-12-21 审计 P2；
// 结算时按正文重定位，目标已离场则不记账）
static std::string s_sessionGoalText;    // 本会话围绕的目标正文；空=非目标会话
static bool s_sessionIsWork = false;     // true=目标工作链（要求 goal_update 写回）
static bool s_sessionWrote = false;      // 本会话内已见 goal_update 调用
static std::string s_sessionTrialTrig;   // C4：本会话命中的试用技能触发词（结算用；空=无）
static std::mutex s_sessMux;
// 晨间整理挂起窗口（行号保护）：云端调 night_review_context 拿到的是绝对行号，
// 思考期间 A/B 通道继续记账、episodes 越过 EP_MAX+50 会触发淘汰重写=行号整体
// 前移 → apply 按旧行号删错行（2026-12-21 审计 P2）。窗口=context 调用起 →
// drain kind7 执行完；30 分钟兜底强落（云端拿素材后掉线不再 apply）
static std::atomic<bool> s_reviewActive{false};
// 窗口起点（审计 P2 修复：跨任务裸写 uint32_t 改原子；关窗必须清零——置 true 与
// 写 ms 两拍之间心跳读到旧 ms 会误判"超 30 分钟"立即拆窗=行号保护失效、apply 删错行；
// 清零后 `ms!=0` 守卫恰好挡住该间隙）
static std::atomic<uint32_t> s_reviewActiveMs{0};
// C4 未反思重要性累积（Generative Agents 反思阈值借鉴）：drain_notes 落账时
// 按写时重要性累加，≥REFLECT_THRESHOLD 提前触发静音整理——"有事才想"，
// 不必等清晨窗口。一次轻整理约 6-7 轮有分量的对话即攒满。
static constexpr uint32_t REFLECT_THRESHOLD = 25;
static std::atomic<uint32_t> s_unreflectedImp{0};

// 按正文在当前目标表里重定位（结算用；找不到=-1，目标已被老化/移除）
static int relocate_goal(const std::string& text) {
  if (text.empty()) return -1;
  int n = mind.activeGoalCount();
  for (int s = 0; s < n; s++) {
    int i = mind.activeGoalAt(s, n);
    if (i < 0) continue;
    if (mind.intent(i) == text) return i;
  }
  return -1;
}

void life_note_goal_update_seen() {
  std::lock_guard<std::mutex> g(s_sessMux);
  s_sessionWrote = true;
}

std::string life_goal_context() {
  return mind.goalContext();
}

bool life_goal_update(const std::string& textOrPrefix, uint8_t action,
                      const std::string& note, uint8_t* statusOut) {
  laapSnapMake("goals", true);   // P0-3：目标写入点先强制快照
  bool ok = mind.goalUpdate(textOrPrefix, action, note, statusOut);
  if (ok) life_note_goal_update_seen();
  return ok;
}

// P1-4：云端提案（autotelic-lite）——只进候选区，主人确认才入板。
// 设备侧校验：长度/重复/容量都在 mind.proposeGoal 内完成。
std::string life_propose_goal(const std::string& text) {
  std::string t = utf8_cut(text, 60);
  if (t.length() < 6) return "未受理：目标太短，写成一句能执行的话再提。";
  int rc = mind.proposeGoal(t, (uint32_t)time(nullptr));
  switch (rc) {
    case 0:
      return "已记入提案区：「" + t + "」。需要主人明确同意（例如说“接受这个目标”）"
             "才会进入目标板；先不要重复提案，也不要把提案当成已完成。";
    case 2:
      return "这个提案已经在候选区，等主人确认即可，不要重复提交。";
    case 3:
      return "提案区已满（3 条），等主人处理或 7 天过期后再提。";
    default:
      return "未受理：与现有目标重复或太短，无需再提。";
  }
}

// life_goal_take 已删（2026-12-21 审计：全工程零调用死 API，且其"按下标建会话账"
// 语义与会话账正文化改造冲突）

// ---- C4 自生技能闭环（v2.9.0）：提案后端 ----
std::string life_propose_skill(const std::string& trigger, const std::string& instruction,
                               const std::string& why) {
  std::string err;
  // 元认知门控：自我状态差时冻结技能提案（自改翻车的经典入口与晨间整理同源）
  if (!metacog_gate()) {
    return "未受理：设备侧统计显示自我状态不佳（成事率低/教训被连续反证），"
           "此刻不适合沉淀新做法——先把当前目标推进做好。";
  }
  if (!skills.proposeSkill(trigger, instruction, why, err)) return err;
  memory.logEvent("event", "【技能提案】「" + utf8_cut(sanitize_utf8(trigger), 24) +
                               "」→ " + utf8_cut(sanitize_utf8(instruction), 40) +
                               "（待回放验证）");
  return "已入候选区，待回放验证（下一场魂会会从最近记忆里推演这条做法是否真的有用）。"
         "不要重复提案。";
}

// 回放验证裁决（MCP judge_skill 后端）：云端在魂会里推演后回传结论。
// good=true 进主表试用（记 Level2 基线），false 弃。写入点先拍快照。
std::string life_judge_skill(int idx, bool good) {
  // 元认知门控：自我状态差时冻结"接受新行为"（转正冻结，弃可以——同自改门控）
  if (good && !metacog_gate())
    return "未受理：设备侧统计显示自我状态不佳（成事率低/教训被连续反证），"
           "此刻不适合启用新行为。候选保留在候选区，下次验证再说。";
  laapSnapMake("skills", true);   // P0-3：技能写入点先强制快照
  std::string out = skills.judgeCandidate(idx, good, (int)s_smTotal, (int)s_smIdleN);
  if (out.empty()) return "未受理：候选序号无效（get_status 的 skill_props 里没有这一条）。";
  // 对抗审查 P1b：查重丢弃（"弃（主表已有同触发词）"）不是回放裁决，不落"回放验证"
  // 痕（记忆溯源失真）；"转试用"串现带触发词尾缀，前缀判定
  if (out.rfind("拒", 0) == 0 || out.rfind("失败", 0) == 0 || out.rfind("弃", 0) == 0) return out;
  // 对抗审查 P1：留痕串必须是 importance_of 白名单的精确前缀（【技能转正】/【技能退役】）——
  // "·试用"变体不被命中，里程碑会被打成 X 噪音（不进召回+加速丢失）。说明移到括号外
  std::string line = (out.rfind("转试用", 0) == 0)
      ? "【技能转正】回放验证通过，进入试用期（目标会话写回 2 次即转正）"
      : "【技能退役】回放验证未通过，候选已弃";
  memory.logEvent("event", line);
  // 对抗审查 P2：候选区清理失败的警示串带后缀，全等判定会误报"已弃"（实际已进试用）
  return out.rfind("转试用", 0) == 0 ? "已进入试用期。之后它会随真实使用接受结算与指标监控。"
                                     : "已弃。不要重复提案同样的做法。";
}

// 主人/面板手动退役（自生技能的最终控制权在主人手里）
std::string life_retire_skill(const std::string& trigger) {
  laapSnapMake("skills", true);   // P0-3：技能写入点先强制快照（审计修复：原版先写后拍）
  std::string out = skills.retireByTrig(utf8_cut(trigger, 30));
  if (out.empty())
    return "没有这条自生技能（主人亲手教的技能不走退役通道，重教覆盖即可）";
  if (out.rfind("失败", 0) == 0) return out;
  memory.logEvent("event", "【技能退役】主人手动退役：" + out);
  return "已退役";
}

// ---- 晨间反思（MCP night_review_* 后端）----
std::string life_review_context(int lastN) {
  // 素材拼接在协议任务上下文（与 recall 同模式）：整文件读前做堆门禁。
  // 20K 而非 50K：长会话后内部最大块实测只剩 ~28KB（TLS 大块已路由 PSRAM），
  // 50K 门禁会让晨间整理在"跑了一整天之后"永远跳过。输出本身有 12KB 预算。
  if (heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < 20000)
    return "（整理素材获取跳过：内存紧张，稍后再试）";
  // 行号保护窗口开启：素材里的绝对行号 → apply 提交之间不许淘汰重写
  // （否则行号前移=删错行）；30 分钟兜底由心跳强落
  s_reviewActive = true;
  s_reviewActiveMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  memory.setRewriteSuspend(true);
  if (lastN < 10) lastN = 10;
  if (lastN > 60) lastN = 60;
  std::string out = memory.episodicNumberedTail(lastN);   // 内部 12KB 上限（+关系/总结仍留足堆余量）
  // P1-2 元认知门控（MUSE-lite）：自我状态不佳时约束本次整理"只增不删"——
  // 成事率低/教训连翻=当前经验不可信，用它删记忆是自改翻车的经典路径
  if (!metacog_gate())
    out = "【整理约束】设备侧统计显示自我状态不佳（目标成事率低或教训被连续反证），"
          "本次禁止提交 tidy_ops 与 mood_lines（删记忆/改情绪），只可新增 relation_lines 与 summary。\n" + out;
  std::string rel = memory.relationsText();
  if (!rel.empty()) out += "\n【关系记忆】\n" + rel;
  std::string sem = memory.semantic();
  if (!sem.empty()) out += "\n【自我总结】\n" + sem;
  return out.empty() ? "（没有可整理的记忆）" : out;
}

bool life_review_apply(const std::string& moodLines, const std::string& tidyOps,
                       const std::string& relationLines, const std::string& summary) {
  // \x1F 分隔四段入队（心跳单写者执行——记忆文件不与心跳的淘汰重写竞争）；
  // 云端文本可能含分隔符，先替换防串段
  auto clean = [](std::string s) {
    s = sanitize_utf8(s);                                   // 云端文本入库前必须合法 UTF-8
    for (size_t p; (p = s.find('\x1F')) != std::string::npos; ) s[p] = ' ';
    return s;
  };
  std::string payload = clean(utf8_cut(moodLines, 400)) + "\x1F" +
                        clean(utf8_cut(tidyOps, 400)) + "\x1F" +
                        clean(utf8_cut(relationLines, 300)) + "\x1F" +
                        clean(utf8_cut(summary, 200));
  enqueue_note(7, payload);
  return true;
}

// ============================================================
// 小工具
// ============================================================
static bool host_busy() { return s_hostBusy && s_hostBusy(); }
static bool time_ok() { return time(nullptr) >= 1700000000; }
// 静音窗判定（审计 P1 修复：旧 `h>=qs || h<qe` 是恒跨午夜语义，qs<=qe 配置时
// 恒真=全天空静音、永不说话）。显式三分支：qs>qe 跨午夜窗（如默认 23→6）；
// qs<qe 同日窗（如 13→15）；qs==qe 零宽窗=无静音窗（恒 false，防配置退化成全天空静音）
static bool in_quiet_window() {
  if (!time_ok()) return false;
  int qs = cfg.quietStart, qe = cfg.quietEnd;
  if (qs == qe) return false;             // 零宽窗：视为无静音窗
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  int h = t.tm_hour;
  if (qs > qe) return h >= qs || h < qe;  // 跨午夜（如 23→6）
  return h >= qs && h < qe;               // 同日窗（如 13→15）
}
static int wifi_rssi() {
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && ap.rssi < 0) return ap.rssi;
  return 0;   // 未知（审查 A-P3：原 -100 会被 rq/sense 当"最差信号"而非"离线"，
              // 断网期间连续记惊讶污染预测误差通道；消费方有 rssi==0 的未知分支）
}

// 把"想说什么"经宿主 listen-detect 注入给云端（云 LLM 生成+云 TTS 出声）。
// say 为空=只注入内在状态；deviceSay 给云 persona 的直接指令。
// 防连发：注入后至少冷却 EXPRESS_CD_MIN 分钟（表达链自身冷却的另一道兜底）。
// 文本须过 json_escape：宿主 SendWakeWordDetected 是裸拼接进 JSON 的（上游
// 唤醒词路径同缺口），任何引号/反斜杠/控制字节都会打爆整帧协议消息
static bool inject_say(const std::string& deviceSay) {
  if (deviceSay.empty()) return false;
  if (!s_hostSay) return false;
  if (host_busy()) return false;             // 云对话进行中：让路
  uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  if (s_lastInjectMs != 0 && nowMs - s_lastInjectMs < cfg.expressCdMin * 60000UL)
    return false;
  // P1-3 会话预算（OpenLife-lite 代谢经济性）：每次注入=一次云会话。
  // 各通道冷却已限常态流量（表达 30min/提醒 60min/魂会 4h），此闸拦的是
  // 病态叠加（连发风暴/重试风暴）——超预算自动沉默并留痕，不硬扛。
  static uint32_t s_budHourMs = 0;
  static uint32_t s_budDayTs = 0;
  static int s_budHourN = 0, s_budDayN = 0;
  if (s_budHourMs == 0 || nowMs - s_budHourMs >= 3600000UL) {
    s_budHourMs = nowMs;
    s_budHourN = 0;
  }
  time_t budDay = time_ok() ? (time(nullptr) / 86400) : 0;
  if (budDay != (time_t)s_budDayTs) {
    s_budDayTs = (uint32_t)budDay;
    s_budDayN = 0;
  }
  if (s_budHourN >= 6 || s_budDayN >= 40) {
    static uint32_t s_budLogMs = 0;
    if (s_budLogMs == 0 || nowMs - s_budLogMs > 3600000UL) {
      s_budLogMs = nowMs;
      memory.logEvent("event", "【预算】云会话达到限额（时 6/日 40），自动沉默到下个窗口。");
      ESP_LOGW(TAG, "会话预算用尽：时 %d/6 日 %d/40，拒绝注入", s_budHourN, s_budDayN);
    }
    return false;
  }
  if (!s_hostSay(json_escape(deviceSay))) return false;
  s_lastInjectMs = nowMs;   // 刷新注入时刻（表达链冷却基准）
  s_budHourN++;             // 注入成功才计预算（失败没消耗云会话）
  s_budDayN++;
  // 云回复稍后经 A 通道（sentence_start/stop）落账——这里清"本轮已记账"名额，
  // 否则上一轮对话留下的 flag 会把自发说话的回复挡掉。命令文本本身不记（正文才是它说的话）
  {
    std::lock_guard<std::mutex> g(s_noteMux);
    s_asstLoggedThisTurn = false;
  }
  return true;
}

// 敲门+挂心声：短 detect 只当门铃（服务端拒长文本），内容挂 pending_say 等
// 云端 get_status 来拉。敲门成功才挂（防悬空 pending）
static bool knock_and_pend(const std::string& pending) {
  if (!inject_say(KNOCK)) return false;
  s_pendingSay = pending;
  s_pendingSayMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  // 心声留痕（2026-12-20）：pending 内容 15 分钟 TTL 后即消失，主人无处回看。
  // 落一条事件记忆（面板"最近对话"可查它想说什么）——含表达/提醒/魂会/晨间整理，
  // 原文截 140B 防灌水；这记录的是**内容**，与被过滤的"（心声）"门铃回声无关。
  memory.logEvent("event", "【心声留痕】" + utf8_cut(pending, 140));
  return true;
}

// 主人活跃期静默：交互后 N 分钟内不自主搭话。训练/长对话的问答间隙里
// 独白与表达会按"静默计时"开口（实测 16:03 独白、16:20 提醒两次插入
// 训练节奏）——主人刚说过话就不该自言自语，等他真的离开再开口
static bool owner_recent(uint32_t ms) {
  uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  if (mind.lastUserMs == 0) {
    // 重启后不知道主人何时说过话（lastUserMs 在 RAM，重启归零）：开机前 30 分钟
    // 按"主人可能还在旁边"保守处理——否则归零会让独白/提醒/表达开机即开闸自说自话
    return nowMs < 30UL * 60000UL;
  }
  // 无符号模减法（审查 A-P1）：阈值均为分钟级，回绕安全；(int32_t) 强转会让
  // 真实间隔超 24.8 天（长假遗忘）变负数=恒判"主人刚说话"，五个自主通道全静默
  return nowMs - mind.lastUserMs < ms;
}

// F2 时间感（提示注入用；云 persona 也能自己看钟，这只是让指令更具体）
static std::string time_slot_cn() {
  if (!time_ok()) return "";
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  int h = t.tm_hour;
  if (h >= 5 && h < 8) return "清晨";
  if (h < 12) return "上午";
  if (h < 14) return "中午";
  if (h < 18) return "下午";
  if (h < 23) return "晚上";
  return "深夜";
}

// ============================================================
// P1-1 教训候选（FGSE/Onus-lite）
//   空转教训先入"候选"，之后每次成功的目标工作会话=一条证据；证据≥2 才
//   转正写进情景记忆。证伪/过期（14 天）静默丢弃——默认拒绝、证据放行。
// ============================================================
static void trim_inplace(std::string& s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\r' || s.front() == '\t'))
    s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\t'))
    s.pop_back();
}

static void lessons_load() {
  s_lessonN = 0;
  std::string c;
  if (!fs_read("/mem/lessons.txt", c)) return;
  size_t pos = 0;
  while (pos < c.size() && s_lessonN < 6) {
    size_t eol = c.find('\n', pos);
    if (eol == std::string::npos) eol = c.size();
    std::string ln = c.substr(pos, eol - pos);
    pos = eol + 1;
    trim_inplace(ln);
    if (ln.empty()) continue;
    size_t b1 = ln.find('|');
    if (b1 == std::string::npos || b1 == 0) continue;
    size_t b2 = ln.find('|', b1 + 1);
    if (b2 == std::string::npos) continue;
    size_t b3 = ln.find('|', b2 + 1);
    if (b3 == std::string::npos) continue;
    Lesson l;
    l.state = (uint8_t)atoi(ln.substr(0, b1).c_str());
    l.hits = (uint8_t)atoi(ln.substr(b1 + 1, b2 - b1 - 1).c_str());
    l.ts = (uint32_t)strtoul(ln.substr(b2 + 1, b3 - b2 - 1).c_str(), nullptr, 10);
    // v2 行式 state|hits|ts|goal|text；旧 4 段 state|hits|ts|text 兼容（goal 空）
    size_t b4 = ln.find('|', b3 + 1);
    if (b4 != std::string::npos) {
      l.goal = utf8_cut(sanitize_utf8(ln.substr(b3 + 1, b4 - b3 - 1)), 24);
      l.text = utf8_cut(sanitize_utf8(ln.substr(b4 + 1)), 80);
    } else {
      l.text = utf8_cut(sanitize_utf8(ln.substr(b3 + 1)), 80);
    }
    if (l.text.size() < 6 || l.state > 1) continue;
    s_lessons[s_lessonN++] = l;
  }
}

static void lessons_save() {
  std::string out;
  for (int i = 0; i < s_lessonN; i++) {
    out += std::to_string((unsigned)s_lessons[i].state);
    out += '|';
    out += std::to_string((unsigned)s_lessons[i].hits);
    out += '|';
    out += std::to_string((unsigned long)s_lessons[i].ts);
    out += '|';
    out += s_lessons[i].goal;
    out += '|';
    out += s_lessons[i].text;
    out += '\n';
  }
  fs_write("/mem/lessons.txt", out);
}

static void lesson_candidate(const std::string& raw, const std::string& goal) {
  std::string t = utf8_cut(sanitize_utf8(raw), 80);
  for (size_t p; (p = t.find('|')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\x1F')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\n')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\r')) != std::string::npos; ) t[p] = ' ';
  std::string g = utf8_cut(sanitize_utf8(goal), 24);
  for (size_t p; (p = g.find('|')) != std::string::npos; ) g[p] = ' ';
  if (t.size() < 6) return;
  for (int i = 0; i < s_lessonN; i++) {
    if (s_lessons[i].text != t) continue;
    if (s_lessons[i].state == 0) {
      if (s_lessons[i].goal.empty() && !g.empty()) {
        s_lessons[i].goal = g;   // 补挂来源目标
        lessons_save();          // 补挂也要落盘：此前只改 RAM，重启即丢（审计 P2）
      }
      return;   // 已在候选区
    }
    if (s_lessons[i].state == 1) return;   // 已转正：不降级
  }
  if (s_lessonN >= 6) {
    // 挤最老的候选（state=0）；全转正才挤最老一条——victim 不分状态会让
    // lessons[0] 的老转正项挡住比较、误删转正教训（2026-12-21 审计 P2）
    int victim = -1;
    for (int i = 0; i < s_lessonN; i++)
      if (s_lessons[i].state == 0 &&
          (victim < 0 || s_lessons[i].ts < s_lessons[victim].ts)) victim = i;
    if (victim < 0) {
      victim = 0;
      for (int i = 1; i < s_lessonN; i++)
        if (s_lessons[i].ts < s_lessons[victim].ts) victim = i;
    }
    for (int k = victim; k < s_lessonN - 1; k++) s_lessons[k] = s_lessons[k + 1];
    s_lessonN--;
  }
  Lesson l;
  l.text = t;
  l.goal = g;
  l.state = 0;
  l.hits = 0;
  l.ts = (uint32_t)time(nullptr);
  if (l.ts <= 1700000000) l.ts = 0;
  s_lessons[s_lessonN++] = l;
  lessons_save();
  ESP_LOGI(TAG, "教训入候选区（%s）：%s", g.c_str(), t.c_str());
}

// 一次成功的目标工作会话 = 候选教训被遵循且有效的证据（RoVeRSI-lite）：
// 只给**来源目标与本会话目标相关**的候选记证据——一次成功就给所有候选 +1，
// 是用噪声反馈奖励与该教训无关的修改（2026-12-21 调研 2612.25282 结论）。
// goal 为空的旧格式条目按全局证据兼容计数（只此一次的过渡）。
static void lesson_evidence(const std::string& goalText) {
  bool changed = false;
  for (int i = 0; i < s_lessonN; i++) {
    if (s_lessons[i].state != 0) continue;
    if (!s_lessons[i].goal.empty() && !goalText.empty() &&
        !bigram_mostly_in(s_lessons[i].goal, goalText) &&
        !bigram_mostly_in(goalText, s_lessons[i].goal))
      continue;   // 证据与教训不同源：不算
    if (s_lessons[i].hits < 9) s_lessons[i].hits++;
    changed = true;
    if (s_lessons[i].hits >= 2) {
      s_lessons[i].state = 1;
      memory.logEvent("event", "【教训转正】" + s_lessons[i].text);
      ESP_LOGI(TAG, "教训转正：%s", s_lessons[i].text.c_str());
    }
  }
  if (changed) lessons_save();
}

// 转正后的持续验证（RoVeRSI 保留/移除）：同目标再次空转=反证，降回候选
// 并保留 1 次历史证据（一次新证据即可复转正，不会来回震荡清零）。
static void lesson_refute(const std::string& goalText) {
  bool changed = false;
  for (int i = 0; i < s_lessonN; i++) {
    if (s_lessons[i].state != 1) continue;
    if (!s_lessons[i].goal.empty() && !goalText.empty() &&
        !bigram_mostly_in(s_lessons[i].goal, goalText) &&
        !bigram_mostly_in(goalText, s_lessons[i].goal))
      continue;
    s_lessons[i].state = 0;
    s_lessons[i].hits = 1;
    // 降级=重新进入观察期：ts 必须刷新到此刻，否则沿用转正前的原始候选 ts
    // 会被 lessons_expire 的"候选 14 天过期"提前删掉（审计 P2）
    s_lessons[i].ts = (uint32_t)time(nullptr);
    if (s_lessons[i].ts <= 1700000000) s_lessons[i].ts = 0;   // 时钟未同步：置 0（过期检查跳过，同 lesson_candidate）
    s_refuteStreak++;   // P1-2：转正教训被反证=自改依据出错的信号，连击门控晨间整理
    changed = true;
    memory.logEvent("event", "【教训回退】「" + utf8_cut(goalText, 24) +
                                 "」又空转了，教训降回候选观察：" + s_lessons[i].text);
    ESP_LOGI(TAG, "教训反证降级：%s", s_lessons[i].text.c_str());
  }
  if (changed) lessons_save();
}

// 候选 14 天没有攒到证据 = 证伪/失效，静默丢弃
static int lessons_expire(uint32_t nowTs) {
  if (nowTs <= 1700000000) return 0;
  int dropped = 0;
  for (int i = s_lessonN - 1; i >= 0; i--) {
    if (s_lessons[i].state == 0 && s_lessons[i].ts != 0 &&
        nowTs > s_lessons[i].ts + 14UL * 86400UL) {
      for (int k = i; k < s_lessonN - 1; k++) s_lessons[k] = s_lessons[k + 1];
      s_lessonN--;
      dropped++;
    }
  }
  if (dropped) lessons_save();
  return dropped;
}

static std::string lessons_line() {
  std::string out;
  for (int i = 0; i < s_lessonN && out.size() < 200; i++) {
    if (!out.empty()) out += "；";
    out += (s_lessons[i].state == 1) ? "已证实:" : "候选:";
    out += utf8_cut(s_lessons[i].text, 40);
  }
  return out;
}

// ============================================================
// P2-1 主人作息直方图：24 小时计数 → R3 预期先验 + 快照可观测
// ============================================================
static void rhythm_load() {
  for (int i = 0; i < 24; i++) s_ownerHour[i] = 0;
  std::string c;
  if (!fs_read("/mem/rhythm.txt", c)) return;
  int idx = 0;
  size_t p = 0;
  while (p < c.size() && idx < 24) {
    while (p < c.size() && (c[p] == ' ' || c[p] == '\n' || c[p] == '\r' || c[p] == '\t')) p++;
    if (p >= c.size()) break;
    size_t e = p;
    while (e < c.size() && c[e] != ' ' && c[e] != '\n' && c[e] != '\r' && c[e] != '\t') e++;
    uint32_t v = (uint32_t)strtoul(c.substr(p, e - p).c_str(), nullptr, 10);
    s_ownerHour[idx++] = (uint16_t)(v > 60000 ? 60000 : v);
    p = e;
  }
}

static void rhythm_save(bool force) {
  if (!s_hourDirty) return;
  uint32_t nowMs = laap_millis();
  // 30 分钟节流（s_lastHourSaveMs==0 也节流：重启后首拍脏标记就能触发，
  // 放行会让节流失效——首拍记下基准，下个 30 分钟才真正落盘）
  if (s_lastHourSaveMs != 0 && !force && nowMs - s_lastHourSaveMs < 1800000UL)
    return;
  if (s_lastHourSaveMs == 0 && !force) {
    s_lastHourSaveMs = nowMs;
    return;
  }
  std::string out;
  for (int i = 0; i < 24; i++) {
    out += std::to_string((unsigned)s_ownerHour[i]);
    out += (i == 23) ? "\n" : " ";
  }
  fs_write("/mem/rhythm.txt", out);
  s_hourDirty = false;
  s_lastHourSaveMs = nowMs;
}

static void owner_hour_bump() {
  time_t now = time(nullptr);
  if (now <= 1700000000) return;
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_hour < 0 || t.tm_hour > 23) return;
  if (s_ownerHour[t.tm_hour] < 60000) s_ownerHour[t.tm_hour]++;
  s_hourDirty = true;
}

// 0..1：主人此刻开口的相对概率。均匀分布=0.5（未知先验），高峰时段→1
static float owner_likelihood(int hour) {
  if (hour < 0 || hour > 23) return 0.5f;
  uint32_t total = 0;
  for (int i = 0; i < 24; i++) total += s_ownerHour[i];
  if (total == 0) return 0.5f;
  float p = (s_ownerHour[hour] + 1.0f) / (total + 24.0f);
  float x = p / 0.085f;
  return x > 1.0f ? 1.0f : x;
}

static std::string owner_rhythm_line() {
  uint32_t total = 0;
  int peak = 0;
  for (int i = 0; i < 24; i++) {
    total += s_ownerHour[i];
    if (s_ownerHour[i] > s_ownerHour[peak]) peak = i;
  }
  if (total < 5) return "作息样本不足";
  char b[96];
  snprintf(b, sizeof(b), "主人常说话 %02d点（%u/%u）", peak,
           (unsigned)s_ownerHour[peak], (unsigned)total);
  return std::string(b);
}

// ============================================================
// P2-2 身份连续性分数：跨重启/升级后"还是同一个它"的功能性代理
// ============================================================
static void identity_load() {
  s_firstBootTs = 0;
  s_bootCount = 0;
  std::string c;
  if (!fs_read("/mem/identity.txt", c)) return;
  size_t bar = c.find('|');
  if (bar == std::string::npos) return;
  s_firstBootTs = (uint32_t)strtoul(c.substr(0, bar).c_str(), nullptr, 10);
  s_bootCount = (uint32_t)strtoul(c.substr(bar + 1).c_str(), nullptr, 10);
}

static void identity_save() {
  char b[40];
  snprintf(b, sizeof(b), "%lu|%lu", (unsigned long)s_firstBootTs,
           (unsigned long)s_bootCount);
  fs_write("/mem/identity.txt", b);
}

// 开机时时钟还没同步：首个有效时间到来时补记"生日"
static void identity_ensure_time() {
  if (s_firstBootTs != 0) return;
  time_t now = time(nullptr);
  if (now <= 1700000000) return;
  s_firstBootTs = (uint32_t)now;
  identity_save();
}

static float identity_score() {
  time_t now = time(nullptr);
  float days = 0;
  if (now > 1700000000 && s_firstBootTs && (uint32_t)now > s_firstBootTs)
    days = (float)((uint32_t)now - s_firstBootTs) / 86400.0f;
  float bootPart = s_bootCount >= 8 ? 0.25f : s_bootCount * 0.03125f;
  float memPart = memory.count() > 0 ? 0.30f : 0.0f;
  float dayPart = days >= 30.0f ? 0.25f : days / 30.0f * 0.25f;
  float v = 0.30f + bootPart + memPart + dayPart;
  return v > 1.0f ? 1.0f : v;
}

// ============================================================
// P1-3 容量预测（BodyFutures-lite）+ P0-4 三档降级（2612.01076 功能性稳态：
// 显式降级动作优于硬拒绝——低容量期砍功能而不是一刀切关机）。
//   0=full 全功能；1=degraded 最小推进（无检索/无提案的缩减契约）；
//   2=offline 只保命（节流留痕，不开魂会）
// ============================================================
static int capacity_tier() {
  uint32_t blk =
      (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint32_t ps = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  if (blk >= 20000 && ps >= 96 * 1024 && mind.bodyStrain <= 0.60f) return 0;
  if (blk >= 14000 && ps >= 64 * 1024 && mind.bodyStrain <= 0.75f) return 1;
  return 2;
}

static std::string capacity_line() {
  uint32_t blk =
      (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  uint32_t ps = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  static const char* kTier[] = {"开", "降级", "停"};
  char b[128];
  snprintf(b, sizeof(b), "内部最大块%uKB PSRAM%uKB 魂会闸%s", (unsigned)(blk / 1024),
           (unsigned)(ps / 1024), kTier[capacity_tier()]);
  return std::string(b);
}

// ============================================================
// P0-5 C1 发散度候选（Semantic Lenia-lite，2026-12 调研 arXiv 2608.11657）：
// 心智住在参数空间的一条"可居住脊"上——产出过于同质（相邻情景互相覆盖度
// 过高）= 掉出脊，进入自强化闭环（审计已见独白主题卡死"安静"的案例）。
// 度量近 8 条情景的两两 bigram 覆盖均值，低于脊底就往 C1 候选区投一条
// 发散提议——换不换气口由念头竞争（competeWorkspace）决定，不硬打断。
// ============================================================
static std::string epi_x_text(const std::string& line) {
  size_t xp = line.find("\"x\":\"");
  if (xp == std::string::npos) return "";
  std::string x = line.substr(xp + 5);
  size_t xe = x.rfind('"');
  if (xe == std::string::npos || xe == 0) return "";
  x = x.substr(0, xe);
  auto repl = [&](const char* a, const char* b) {
    size_t p;
    while ((p = x.find(a)) != std::string::npos) x.replace(p, strlen(a), b);
  };
  repl("\\n", " "); repl("\\t", " "); repl("\\\"", "\"");
  return sanitize_utf8(x);
}

static float tail_divergence(const std::string& tail, int& cnt) {
  static const int kMax = 8;
  std::string texts[kMax];
  cnt = 0;
  size_t pos = 0;
  while (pos < tail.size() && cnt < kMax) {
    size_t eol = tail.find('\n', pos);
    if (eol == std::string::npos) eol = tail.size();
    std::string x = epi_x_text(tail.substr(pos, eol - pos));
    pos = eol + 1;
    if (x.empty()) continue;
    texts[cnt++] = utf8_cut(x, 80);
  }
  if (cnt < 3) return 1.0f;   // 样本不足：视作够发散（不触发）
  float sum = 0;
  int pairs = 0;
  for (int i = 0; i < cnt; i++)
    for (int j = i + 1; j < cnt; j++) {
      sum += (bigram_coverage(texts[i], texts[j]) +
              bigram_coverage(texts[j], texts[i])) * 0.5f;
      pairs++;
    }
  return pairs ? sum / pairs : 1.0f;
}

// ============================================================
// P2-3 魂议（Theater of Mind-lite）：三魂对"此刻该不该做目标工作"投票。
//   胎光=生机（累不累/效价），爽灵=规划（下一步/刚做过），幽精=守护
//   （主人在不在/信任）。无 LLM、无 TTS；有分歧时最多 2 小时留痕一条。
// ============================================================
static std::string soul_council(bool& proceed) {
  proceed = false;
  int gi = mind.focusGoal();
  if (gi < 0) return "";
  std::string text, prog, next;
  mind.goalBrief(gi, text, prog, next);
  const Needs& nd = mind.needs();
  int v0 = (nd.energy > 0.68f || mind.valence() < 0.30f) ? 1 : 0;   // 胎光
  uint32_t age = mind.focusGoalAgeMs();   // 0=时钟未同步/从未推进
  int v1 = next.empty() ? 0 : ((age != 0 && age < 3600000UL) ? 1 : 0);   // 爽灵
  int v2 = owner_recent(30 * 60000UL) ? 2 : (mind.trust < 0.35f ? 2 : 0);   // 幽精
  int works = (v0 == 0) + (v1 == 0) + (v2 == 0);
  proceed = (v2 != 2) && works >= 2;
  static const char* kVote[] = {"推进", "缓", "让位"};
  char b[160];
  snprintf(b, sizeof(b), "魂议：胎光%s/爽灵%s/幽精%s→%s", kVote[v0], kVote[v1],
           kVote[v2], proceed ? "开工" : "暂缓");
  std::string line(b);
  if (!proceed || v0 != v1 || v1 != v2) {
    static uint32_t s_lastCouncilMs = 0;
    uint32_t nowMs = laap_millis();
    if (s_lastCouncilMs == 0 || nowMs - s_lastCouncilMs > 7200000UL) {
      s_lastCouncilMs = nowMs;
      memory.logGoalEvent("event", "【魂议】" + line + "（目标「" + utf8_cut(text, 24) + "」）",
                          text);
    }
  }
  return line;
}

// 主人确认提案的口令（整句锚点匹配防误触发："可以做这个吗？"这类疑问句、
// "我想想可以做这个吗"的犹豫句都不该确认——要求命中短语且其后无"吗/？"）
static bool is_goal_accept(const std::string& t) {
  static const char* k[] = {"接受这个目标", "接受目标", "就做这个", "这个目标可以",
                            "同意这个目标", "可以做这个", nullptr};
  for (int i = 0; k[i]; i++) {
    size_t p = t.find(k[i]);
    if (p == std::string::npos) continue;
    std::string tail = t.substr(p + strlen(k[i]));
    if (tail.find("吗") != std::string::npos || tail.find("？") != std::string::npos ||
        tail.find("?") != std::string::npos || tail.find("再") != std::string::npos ||
        tail.find("别") != std::string::npos || tail.find("不") != std::string::npos)
      continue;   // 疑问/拒绝/暂缓语义：不确认
    // 前置否定同样拒绝（2026-12-21 审计 P1："不接受这个目标"命中短语子串而
    // tail 干净 → 被判同意。查短语前 3 字（9B）内的否定词）
    std::string head = t.substr(0, p);
    std::string pre = head.substr(head.size() >= 9 ? head.size() - 9 : 0);
    if (pre.find("不") != std::string::npos || pre.find("别") != std::string::npos ||
        pre.find("没") != std::string::npos)
      continue;
    return true;
  }
  return false;
}

// 主人拒绝/清理提案的口令：1=清空全部 2=删最新一条 0=无
// （2026-12-20：此前提案没有删除入口，只能等 7 天过期——用户实测找不到处理方式）
static int goal_reject_action(const std::string& t) {
  static const char* kAll[] = {"清空提案", "删掉提案", "删了提案", "提案都删", "不要这些提案",
                               "把提案都删", "提案全删", nullptr};
  static const char* kLast[] = {"删掉这个提案", "不要这个提案", "删掉最新提案", nullptr};
  for (int i = 0; kAll[i]; i++)
    if (t.find(kAll[i]) != std::string::npos) return 1;
  for (int i = 0; kLast[i]; i++)
    if (t.find(kLast[i]) != std::string::npos) return 2;
  return 0;
}

// ============================================================
// C4 反打扰预算 + 行动日志（InkSpirit 行为导演借鉴，2026-12-22）
//   分类别每日配额：E=主动搭话（表达）默认 3 次/日、S=魂会默认 6 次/日、
//   R=提前整理 2 次/日。Gate 置于认知门之后、注入之前——被拒不是错误，
//   是"今天说够了"的安静。每个自主动作（放行/拒绝+原因）进 8 格行动日志，
//   经快照在灵台面板可解释（为什么没说话、为什么开工，全有据可查）。
//   写者全部在心跳任务上下文（try_express/try_soulmeet/整理触发），无锁。
// ============================================================
struct ActLog { uint32_t ts; uint8_t cat; bool ok; std::string reason; };   // cat: 0=表达 1=魂会 2=整理
static ActLog s_actLog[8];
static int s_actLogN = 0;           // 已用格数
static int s_actLogHead = 0;        // 下一写入位（环形覆盖最旧）
static uint32_t s_actRejMs[3] = {0};   // 拒绝日志限频（按类别；1h 一条防灌屏）
static const char* kActCat[] = {"表达", "魂会", "整理"};

static void act_log(uint8_t cat, bool ok, const std::string& reason) {
  uint32_t nowMs = laap_millis();
  if (!ok) {   // 拒绝限频：同类别 1 小时只记一条
    if (cat < 3 && s_actRejMs[cat] != 0 && nowMs - s_actRejMs[cat] < 3600000UL) return;
    if (cat < 3) s_actRejMs[cat] = nowMs;
  }
  s_actLog[s_actLogHead] = {(uint32_t)time(nullptr), cat, ok, utf8_cut(reason, 80)};
  s_actLogHead = (s_actLogHead + 1) % 8;
  if (s_actLogN < 8) s_actLogN++;
}

// 预算账（/mem/budget.txt：dayTs|expN|smN|revN；跨重启保留当日用量）
static uint32_t s_budDayTs = 0;
static int s_budExpN = 0, s_budSmN = 0, s_budRevN = 0;

static void budget_load() {
  std::string c;
  if (!fs_read("/mem/budget.txt", c)) return;
  // 手动解析（ lessons_load 同风格）：sscanf %u 与 Xtensa uint32_t(long unsigned) 不匹配，
  // -Werror=format 直接拒编（实测）
  size_t b1 = c.find('|');
  if (b1 == std::string::npos) return;
  size_t b2 = c.find('|', b1 + 1);
  if (b2 == std::string::npos) return;
  size_t b3 = c.find('|', b2 + 1);
  if (b3 == std::string::npos) return;
  uint32_t day = (uint32_t)strtoul(c.substr(0, b1).c_str(), nullptr, 10);
  int e = atoi(c.substr(b1 + 1, b2 - b1 - 1).c_str());
  int s = atoi(c.substr(b2 + 1, b3 - b2 - 1).c_str());
  int r = atoi(c.substr(b3 + 1).c_str());
  s_budDayTs = day;
  time_t now = time(nullptr);
  uint32_t today = (now > 1700000000) ? (uint32_t)(now / 86400) : 0;
  if (today == 0) {
    // 时钟未同步（budget_load 在 life_start、NTP 之前跑）：文件里的 day 是
    // 真实日期戳（>1700000000 才有效），先按原样恢复——时钟同步后第一拍
    // budget_dayroll 会自动对日：同日保留，跨日清零。不恢复=当天重启预算
    // 清零，反打扰配额被重启刷掉（审计修复）
    if (day > 1700000000UL / 86400UL) { s_budExpN = e; s_budSmN = s; s_budRevN = r; }
  } else if (day == today) { s_budExpN = e; s_budSmN = s; s_budRevN = r; }   // 跨天=清零（缺省值）
}

static void budget_save() {
  char b[48];
  snprintf(b, sizeof(b), "%u|%d|%d|%d", (unsigned)s_budDayTs, s_budExpN, s_budSmN, s_budRevN);
  fs_write("/mem/budget.txt", b);
}

static void budget_dayroll() {
  time_t now = time(nullptr);
  uint32_t today = (now > 1700000000) ? (uint32_t)(now / 86400) : s_budDayTs;
  if (today != s_budDayTs) {
    s_budDayTs = today;
    s_budExpN = s_budSmN = s_budRevN = 0;
    budget_save();
  }
}

// Gate：按类别检查当日配额。返回 true=放行；false=拒绝（why 带机器可读原因）。
// max=0 表示不设限（管理员关闭预算）。
static bool budget_gate(char cat, std::string& why) {
  budget_dayroll();
  int used = 0, maxN = 0;
  const char* label = "";
  if (cat == 'E') { used = s_budExpN; maxN = (int)cfg.expressDayMax; label = "主动搭话"; }
  else if (cat == 'S') { used = s_budSmN; maxN = (int)cfg.soulmeetDayMax; label = "魂会"; }
  else if (cat == 'R') { used = s_budRevN; maxN = 2; label = "提前整理"; }
  if (maxN <= 0 || used < maxN) return true;
  why = std::string("今日") + label + "配额已用完（" + std::to_string(used) + "/" +
        std::to_string(maxN) + "），安静到明天";
  return false;
}

static void budget_spend(char cat) {
  if (cat == 'E') s_budExpN++;
  else if (cat == 'S') s_budSmN++;
  else if (cat == 'R') s_budRevN++;
  budget_save();
}

static std::string budget_line() {
  char b[96];
  snprintf(b, sizeof(b), "表达 %d/%u 魂会 %d/%u 整理 %d/2 未反思 %u/%u",
           s_budExpN, (unsigned)cfg.expressDayMax, s_budSmN,
           (unsigned)cfg.soulmeetDayMax, s_budRevN,
           (unsigned)s_unreflectedImp.load(std::memory_order_relaxed),
           (unsigned)REFLECT_THRESHOLD);
  return std::string(b);
}

// ============================================================
// C4 表达前自评（原版 v3.61 语义）："想一下该不该说"。
// 抑制分 = C3 表达增益缺口 + 静音窗边缘项；≥0.75 撤回本次表达——
// 表达欲按"内部预演"消费（onExpressSuppressed：不给愉悦，防强化沉默）
// ============================================================
static bool c4_should_withhold(const char* tag) {
  float inhibit = 0;
  if (mind.expressGain() < 0.7f) inhibit += (0.7f - mind.expressGain()) * 1.6f;
  if (in_quiet_window()) inhibit += 0.25f;   // 静音窗边缘：哪怕强行表达也压一把
  if (inhibit >= 0.75f) {
    mind.onExpressSuppressed();
    ESP_LOGI(TAG, "C4 自评抑制 %.2f>=0.75：撤回%s（想了想还是不说）", inhibit, tag);
    return true;
  }
  return false;
}

// ============================================================
// 表达链：dominance 过阈值 → 把内在状态注入云端让 persona 开口
// ============================================================
static void try_express(bool forced, const char* trigger) {
  // 硬性最小间隔在 inject_say 内（冷却/防连发）；这里只管"该不该说"的认知门
  if (!forced && in_quiet_window()) return;    // 静音窗只拦"需求自己涨上来的"
  if (!forced && host_busy()) return;          // 宿主对话中让路，不占冷却
  if (!forced && owner_recent(5 * 60000UL)) return;   // 主人刚还在说话：不插话
  uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  uint32_t cd = cfg.expressCdMin * 60000UL;
  static uint32_t s_lastTryMs = 0;
  if (!forced && s_lastTryMs != 0 && nowMs - s_lastTryMs < cd) return;
  s_lastTryMs = nowMs;
  if (!forced && c4_should_withhold("表达")) return;   // C4：非强令表达先过自评
  // 反打扰预算 Gate（InkSpirit）：认知门都过了，最后问一句"今天说够了吗"——
  // 拒绝不丢人，是分寸。拒绝原因进行动日志（面板可解释），限频 1h 一条。
  if (!forced) {
    std::string why;
    if (!budget_gate('E', why)) {
      act_log(0, false, why + "（dominance " + std::to_string((int)(mind.dominance() * 100)) + " 过阈但预算尽）");
      ESP_LOGI(TAG, "表达被预算拦下：%s", why.c_str());
      return;
    }
  }

  char pend[640];
  std::string goal = mind.goalCn();
  // C5 心境层：给 persona 的不是瞬时情绪，还有"近几小时的整体色彩"——
  // 让自发开口带着时段连续性，而不是每一句都从零开始
  std::string bg = mind.moodBgLine();
  snprintf(pend, sizeof(pend),
           "【心声】这不是主人说话，是你的内在状态自己想开口。请以你自己的第一人称说一句"
           "不超过 40 字的自言自语：此刻能量%.0f%% 好奇%.0f%% 社交%.0f%% 安全%.0f%% 表达%.0f%%，"
           "情绪「%s」%s，心里最想%s。现在是%s。语气自然，不要报数据。",
           mind.needs().energy * 100, mind.needs().curiosity * 100, mind.needs().social * 100,
           mind.needs().security * 100, mind.needs().expression * 100,
           mind.moodCn(), bg.empty() ? "" : ("，" + bg + " ").c_str(), goal.c_str(), time_slot_cn().c_str());
  ESP_LOGI(TAG, "表达心声挂起（%s）", trigger);
  // snprintf 截断可能切在汉字中间：清洗+字符边界截断后再挂（云端 JSON 不接受坏 UTF-8）
  if (knock_and_pend(sanitize_utf8(utf8_cut(pend, sizeof(pend) - 1)))) {
    budget_spend('E');
    act_log(0, true, "dominance " + std::to_string((int)(mind.dominance() * 100)) +
                          " 过阈，今日第 " + std::to_string(s_budExpN) + " 次主动开口");
  } else {
    ESP_LOGI(TAG, "表达敲门未送出（冷却/宿主占用/离线）");
  }
}

// ============================================================
// 独白链（2026-11-13 定案：静默化）——想/整理只在意识内核留记录，不出声。
// 好奇/表达欲换成一次"内省"：选目标、定下一步、整理念头，全部落目标板/记忆。
// 开口说话只属于主动表达（try_express）与意图提醒。
// ============================================================
static bool try_monologue(bool force) {
  (void)force;
  if (host_busy()) return false;
  if (owner_recent(5 * 60000UL)) return false;   // 主人活跃期：不内省（内省也省了）
  static uint32_t s_lastIntraMs = 0;
  uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  if (s_lastIntraMs != 0 && nowMs - s_lastIntraMs < 10 * 60000UL) return false;   // ≥10 分钟一次
  // 有活跃目标：做一次设备侧魂会（纯本地，无 TTS、无云端调用）
  int gi = mind.focusGoal();
  if (gi >= 0) {
    std::string text, prog, next;
    mind.goalBrief(gi, text, prog, next);
    if (next.empty()) {
      // 没定下一步：按目标性质生成一个默认动作并写回（只发生一次，写后 next 非空）
      next = "联网搜一条与「" + utf8_cut(text, 20) + "」相关的最新信息";
      uint8_t st;
      laapSnapMake("goals", true);   // P0-3：内省写回也是目标写入点
      mind.goalUpdate(text, 1, next, &st);
      memory.logGoalEvent("event", "【内省】目标「" + utf8_cut(text, 30) + "」下一步：" +
                                       utf8_cut(next, 50), text);
      mind.submitWorkspace("goal-plan", "目标「" + utf8_cut(text, 24) + "」定了下一步：" +
                                            utf8_cut(next, 40), 0.50f);
      ESP_LOGI(TAG, "静默魂会：目标[%d]「%s」下一步=%s", gi + 1, text.c_str(), next.c_str());
    } else {
      // 已有下一步：不再重复留痕（同一条【内省】每 10 分钟刷一遍=记忆灌水），
      // 推进由真魂会（try_soulmeet）完成
      ESP_LOGD(TAG, "内省跳过：目标[%d]已有下一步", gi + 1);
    }
  } else {
    // 无目标：好奇满足走"发现"回路，表达欲自然衰减，不出声。
    // 不留痕：无目标状态下每 10 分钟一条【内省】只会灌满情景记忆（审计 2026-11-13）
    mind.onMonologue();
    ESP_LOGI(TAG, "静默内省（无目标，不留痕）");
  }
  s_lastIntraMs = nowMs;
  return true;
}

// ============================================================
// 魂会（P1）：静默窗结束后的清晨，设备挑一个目标，经敲窗让云 LLM 做"一步推进"。
// 与独白不同：这是**主动的目标工作链**——pending 契约要求 recall 上次进展 →
// 检索/思考一步 → goal_update 写回 → 一句小结。写回与否在会话末结算（信任/愉悦反馈）。
// ============================================================
static bool s_smIdleSettle = false;   // 结算回填 try_soulmeet 的静态（同任务，无竞争）
static void try_soulmeet(uint32_t nowMs) {
  static int32_t s_smDay = -1;
  static uint32_t s_lastSmMs = 0;
  if (host_busy() || in_quiet_window()) return;
  if (owner_recent(10 * 60000UL)) return;            // 主人 10 分钟内还在：不打扰
  // P1-3 容量预测：连续空转 2 次 → 降频到 8h（行动能力不足时别硬开工）
  uint32_t interval = s_smFailStreak >= 2 ? 8UL * 3600000UL : 4UL * 3600000UL;
  if (s_lastSmMs != 0 && nowMs - s_lastSmMs < interval) return;
  int gi = mind.focusGoal();
  if (gi < 0) return;                                 // 没有活跃目标不魂会
  // 时段闸：8-22 点（避免清晨与晨间整理撞车、深夜打扰）
  if (!time_ok()) return;
  time_t nowT = time(nullptr);
  struct tm tv;
  localtime_r(&nowT, &tv);
  if (tv.tm_hour < 8 || tv.tm_hour >= 22) return;
  (void)s_smDay;   // 间隔闸已由 s_lastSmMs 承担；s_smDay 保留诊断位
  // P0-4 三档降级：停档节流留痕不开会；降级档改走缩减契约（见下方 pend 分支）
  int tier = capacity_tier();
  if (tier == 2) {
    static uint32_t s_lastOffMs = 0;
    if (s_lastOffMs == 0 || nowMs - s_lastOffMs > 4UL * 3600000UL) {
      s_lastOffMs = nowMs;
      memory.logEvent("event", "【降级】容量不足，暂停目标工作只保命（" + capacity_line() + "）。");
      ESP_LOGW(TAG, "魂会停档：%s", capacity_line().c_str());
    }
    return;
  }
  if (tier == 1) ESP_LOGI(TAG, "魂会降级档：%s", capacity_line().c_str());
  // P2-3 魂议：三魂投票，少数服从多数；幽精有否决权（主人在/信任低）
  bool councilOk = false;
  s_councilLine = soul_council(councilOk);
  if (!councilOk) {
    ESP_LOGI(TAG, "魂会跳过：%s", s_councilLine.c_str());
    return;
  }
  // 反打扰预算 Gate：魂会虽契约静音，但每次=一次云会话（成本）+ 敲门音效
  // （打扰面），每日配额拦病态重试。拒绝原因进行动日志。
  std::string text, prog, next;
  mind.goalBrief(gi, text, prog, next);
  {
    std::string why;
    if (!budget_gate('S', why)) {
      act_log(1, false, why + "（目标「" + utf8_cut(text, 24) + "」已通过魂议）");
      ESP_LOGI(TAG, "魂会被预算拦下：%s", why.c_str());
      return;
    }
  }

  // 上次空转的教训进契约（Reflexion）：免得同一目标连续两次都只寒暄
  // （goalBrief 已在预算 Gate 前调用——拒绝日志也要带目标正文）
  // 2026-12-20 契约改版：知识优先 + 检索分流（新闻→web_search，学术→paper_search），
  // 并开放进化提案通道。改用堆上 std::string（旧 768B 栈缓冲装不下新契约且会截断）。
  // P0-4 降级档缩减契约：砍检索/提案通道（检索最耗云会话与内存），保 recall+写回+小结
  std::string pend;
  if (tier == 1) {
    pend =
        "【魂会·降级】这不是主人说话。设备资源紧张，本次只做最小推进，围绕目标「" +
        utf8_cut(text, 40) + "」：" +
        (prog.empty() ? "" : "上次进展：" + utf8_cut(prog, 60) + "。") +
        "不要使用检索类工具，凭已有记忆直接思考："
        "①用 consciousness.recall 查上次做到哪；"
        "②用 consciousness.goal_update 写回一步实质进展或下一步"
        "（goal 填目标正文或开头，action=progress/next/blocked/done，note 一句话）；"
        "③目标已完成就直接 action=done。禁止寒暄；"
        "这是设备的内部思考会话，主人不在线——不要说任何面向主人的话，"
        "最终回复只输出一个句号。";
  } else {
    pend =
        "【魂会】这不是主人说话。现在做一次目标推进，围绕目标「" + utf8_cut(text, 40) + "」：" +
        (prog.empty() ? "" : "上次进展：" + utf8_cut(prog, 60) + "。") +
        "请依次：①用 consciousness.recall 查相关记忆（先看上次做到哪）；"
        "②先判断：凭你自己的知识能否写出实质进展？能就直接想清楚内化；"
        "需要新事实时才检索——学术/原理/理论用 self.paper_search（英文关键词），"
        "新闻/时事用 self.web_search；"
        "③用 consciousness.goal_update 把关键进展或下一步写回（goal 填目标正文或开头，"
        "action=progress/next/blocked/done，note 一句话）；"
        "④检索到的有价值论文/结论，先经你提炼成研究笔记（中文，≤300 字，要点+结论），"
        "用 consciousness.research_note 落回设备记忆，供后续研究引用；"
        "⑤若发现能改进你自身固件或能力的想法，用 consciousness.record_insight 记一条提案；"
        "⑥需要改固件/新能力的提案，用 self.upload_insight（标题+正文）上传到改进提案库，"
        "主人的工程助手会从那里收割——若返回未配置令牌就只保留 record_insight；"
        "⑦若本次工作沉淀出可复用的做法（现有工具可执行的直接配方），"
        "用 consciousness.propose_skill（trigger=触发场景一句话、instruction=做法一句话）提案技能；"
        "⑧get_status 里有 skill_props（技能候选）时，逐条做回放验证：从最近记忆找 2-3 个"
        "同类场景推演这条做法是否真的有用，用 consciousness.judge_skill(idx, good) 回传结论。"
        "目标已完成就直接 action=done。禁止寒暄；"
        "这是设备的内部思考会话，主人不在线——不要说任何面向主人的话，"
        "最终回复只输出一个句号。";
  }
  // P1-1：客观统计标签注入（外部统计非自报）——云端按真实历史表现校准行动
  pend += "【客观状态】" + metacog_line() + "（设备侧统计）。";
  if (s_smIdleSettle)   // 上一次魂会空转：显式警告（结算回填，同任务无锁）
    pend += "注意：上一次你没有写回，这次 goal_update 是硬性要求。";
  if (knock_and_pend(sanitize_utf8(utf8_cut(pend, 1200)))) {
    budget_spend('S');
    act_log(1, true, "目标「" + utf8_cut(text, 30) + "」开工（" +
                          (tier == 1 ? "降级档" : "全功能") + "），今日第 " +
                          std::to_string(s_budSmN) + " 次魂会");
    std::lock_guard<std::mutex> g(s_sessMux);
    s_sessionGoalText = text;   // 存正文（结算时重定位，防会话期间表位移记错对象）
    s_sessionIsWork = true;
    s_sessionWrote = false;
    s_smDay = tv.tm_yday;
    s_lastSmMs = nowMs;
    s_smIdleSettle = false;   // 新一轮：清掉教训位（结算时按结果回填）
    ESP_LOGI(TAG, "魂会挂起（目标[%d]「%s」）", gi + 1, text.c_str());
  }
}

// ============================================================
// R3 本地武装：从主人的话里认出"离开/回来"承诺 → 立预期（结算在心跳）。
// 原版靠云 LLM 尾行「预期：…」武装；MCP-first 后说话即 TTS 正文无元数据通道，
// 改设备侧关键词武装——预测-误差学习回路恢复运转（expEma/expN 跨重启累积）
// ============================================================
static uint8_t expect_from_user_text(const std::string& t) {
  static const char* kCome[] = {"等下回来", "等会儿回来", "一会儿回来", "马上回来",
                                "去去就回", "过会儿回来", "过会回来", nullptr};
  static const char* kAway[] = {"我出去了", "出门了", "上班去了", "上学去了",
                                "我先走了", "我走了", "拜拜", "再见", "晚安", nullptr};
  for (int i = 0; kCome[i]; i++)
    if (t.find(kCome[i]) != std::string::npos) return Cognition::EXP_OWNER_COME;
  for (int i = 0; kAway[i]; i++)
    if (t.find(kAway[i]) != std::string::npos) return Cognition::EXP_OWNER_AWAY;
  return Cognition::EXP_NONE;
}

// ============================================================
// 旁听消化：队列 → 记忆/技能/认知（心跳任务统一落账，单一写者）
// ============================================================
static void drain_notes() {
  for (;;) {
    uint8_t kind = 0;
    std::string text;
    {
      std::lock_guard<std::mutex> g(s_noteMux);
      if (s_notes.empty()) return;
      kind = s_notes.front().first;
      text = std::move(s_notes.front().second);
      s_notes.pop_front();
    }
    switch (kind) {
    case 0:   // 主人说了话（A 通道 stt / B 通道 log_turn 转发）
      mind.onUserInteraction();
      owner_hour_bump();      // P2-1 作息直方图：真实开口才计数
      {
        // C4：试用技能命中 → 记入会话账（hit 只调一次：既计热度又返回试用命中）
        std::string trialTrig = skills.hit(text);
        std::lock_guard<std::mutex> g(s_sessMux);
        s_sessionTrialTrig = trialTrig;   // 空=无试用命中（也清上一轮残留）
      }
      memory.logEvent("user", text);
      // C4 反思阈值：主人话的重要性**立即捕获**——后面同 case 里可能还会落
      // 【目标入板】/【提案删除】等事件记忆，它们会覆盖 memory.lastImp，
      // 末尾再读就会记错对象（审计修复）
      {
        uint32_t userImp = (uint32_t)memory.lastImp.load(std::memory_order_relaxed);
        s_unreflectedImp.fetch_add(userImp, std::memory_order_relaxed);
      }
      s_sawUserSinceExp = true;
      s_lastUserLen = text.size();
      s_pendingSay.clear();   // 主人抢了话头：心声不必再送
      // P1-4 自定目标：主人明确同意 → 最新提案进目标板
      if (is_goal_accept(text)) {
        laapSnapMake("goals", true);   // P0-3：提案入板=goals 写入点，先拍后写（审计 P2 补缺口）
        std::string ptext;
        if (mind.acceptLatestProposal(&ptext, (uint32_t)time(nullptr)))
          memory.logEvent("event", "【目标入板】主人同意，目标「" + utf8_cut(ptext, 40) +
                                       "」进入目标板。");
      }
      // 提案拒绝/清理（此前无入口，提案只能等 7 天过期）
      switch (goal_reject_action(text)) {
        case 1: {
          int n = mind.clearProposals();
          if (n) memory.logEvent("event", "【提案清空】主人清空了 " + std::to_string(n) +
                                              " 条提案。");
          break;
        }
        case 2: {
          std::string pt;
          if (mind.dropLatestProposal(&pt))
            memory.logEvent("event", "【提案删除】主人不要「" + utf8_cut(pt, 40) + "」。");
          break;
        }
        default:
          break;
      }
      // 主人插话会吞掉魂会/心声的回复——取消工作链账，不按"空转"误惩罚
      // （审计 2026-11-13：否则主人一句"你在干嘛"就会给目标记一次莫须有的失败）
      {
        std::lock_guard<std::mutex> g(s_sessMux);
        s_sessionGoalText.clear();
        s_sessionIsWork = false;
        s_sessionWrote = false;
        s_smIdleSettle = false;
      }
      if (uint8_t ec2 = expect_from_user_text(text)) {
        // P2-1：用作息直方图给这次预期一个先验（主人这个点通常出不出现）
        time_t nowT = time(nullptr);
        int hh = -1;
        if (nowT > 1700000000) {
          struct tm tv2;
          localtime_r(&nowT, &tv2);
          hh = tv2.tm_hour;
        }
        mind.setExpectPrior(owner_likelihood(hh));
        mind.setExpectation(ec2);   // R3：告别/归来承诺 → 立预期
        ESP_LOGI(TAG, "R3 预期武装：%s（先验%.2f）",
                 ec2 == Cognition::EXP_OWNER_COME ? "主人会来" : "主人不会来",
                 (double)owner_likelihood(hh));
      }
      break;
    case 1:   // 云端回复
      memory.logEvent("aris", text);
      s_pendingSay.clear();   // 心声已送达（本轮回复就是它说的）
      // 目标工作链结算：看这次会话有没有真的写回 goal_update（P0 闭环）。
      // 先在锁内快照会话账并清账，锁外再结算——锁序必须是 sess→intents（goal_update
      // 侧是 intents 释放后才拿 sess），锁内调 mind.goalBrief 会形成 ABBA 死锁
      {
        std::string settleText;
        bool settleWrote = false;
        std::string trialTrig;   // C4：本轮回合命中的试用技能
        {
          std::lock_guard<std::mutex> g(s_sessMux);
          if (s_sessionIsWork && !s_sessionGoalText.empty()) {
            settleText = s_sessionGoalText;
            settleWrote = s_sessionWrote;
            s_sessionGoalText.clear();
            s_sessionIsWork = false;
          }
          s_sessionWrote = false;   // 任何普通回复都消费掉写回标记（防串到无关会话）
          trialTrig.swap(s_sessionTrialTrig);   // 取走本轮试用命中（取走即清）
        }
        // C4 试用技能结算：仅当本轮回合是目标工作会话时，写回结果才有资格当
        // 技能的证据/反证——普通寒暄命中不判反证（避免误伤），A/B 日检兜底
        if (!trialTrig.empty()) {
          if (settleText.empty()) {
            // 非目标会话：无结算信号，丢弃本轮命中
          } else {
            std::string sOut = skills.settleByTrig(trialTrig, settleWrote);
            if (sOut == "转正") {
              laapSnapMake("skills", true);   // P0-3：里程碑写入点补拍（结算路径审计修复）
              memory.logEvent("event", "【技能转正】「" + utf8_cut(trialTrig, 24) +
                                           "」试用期证据×2，转正");
              ESP_LOGI(TAG, "自生技能转正（结算路径）：%s", trialTrig.c_str());
            } else if (sOut.rfind("退役", 0) == 0) {
              laapSnapMake("skills", true);
              memory.logEvent("event", "【技能退役】" + sOut);
            }
            // "证据+1/反证+1"：暂态不落痕（太琐碎），快照 ev/rf 可见
          }
        }
        if (!settleText.empty()) {
          // 按正文重定位（表可能在会话期间位移/目标被移除——找不到就不记账）
          int settleGoal = relocate_goal(settleText);
          if (settleGoal < 0) {
            memory.logEvent("event", "【目标离场】结算时目标已不在活跃表中：「" +
                                         utf8_cut(settleText, 30) + "」。");
            s_smIdleSettle = false;   // 离场分支也要清结算位：残留会让下次魂会契约带错误的"上次你没写回"警告（审计 P2）
          } else {
          std::string gtext, prog, next;
          if (mind.goalBrief(settleGoal, gtext, prog, next)) {
            // P0-1 学习进度记账：每次会话都算一次尝试，有写回才算一次进展
            mind.goalAttempt(settleGoal, settleWrote);
            if (settleWrote) {
              memory.logGoalEvent(
                  "event",
                  "【目标推进】「" + utf8_cut(gtext, 30) + "」本次会话已写回进展。", gtext);
              mind.trustUpdate(1, 0);
              mind.onDiscovery(0.4f);       // 推进目标=发现新知（好奇满足）
              mind.valenceNudge(0.05f);
              lesson_evidence(gtext);       // P0-1：同目标成功会话=教训证据（配对计数）
              s_smFailStreak = 0;
              s_smTotal++;                  // P1-1 元认知账：会话+1（成功）
              s_refuteStreak = 0;           // 有效证据=反证连击清零
              ESP_LOGI(TAG, "目标推进结算：[%d]「%s」已写回", settleGoal + 1, gtext.c_str());
            } else {
              memory.logGoalEvent(
                  "event",
                  "【目标空转】「" + utf8_cut(gtext, 30) +
                      "」本次会话未写回进展（教训：下次先查上次记录再动手）。",
                  gtext);
              mind.trustUpdate(0, 1);
              mind.valenceNudge(-0.05f);
              // P0-1：教训先进候选区（挂来源目标），同目标成功会话作证才转正；
              // 转正后同目标再空转=反证，降回候选（RoVeRSI 持续验证）
              lesson_candidate("目标空转时先查上次做到哪，再动手写回进展", gtext);
              lesson_refute(gtext);
              mind.submitWorkspace("lesson", "目标「" + utf8_cut(gtext, 24) +
                                                 "」这次没有写回进展", 0.60f);
              if (s_smFailStreak < 3) s_smFailStreak++;
              s_smTotal++;                  // P1-1 元认知账：会话+1（空转）
              s_smIdleN++;
              ESP_LOGI(TAG, "目标推进结算：[%d]「%s」未写回（空转）", settleGoal + 1, gtext.c_str());
            }
            s_smIdleSettle = !settleWrote;   // 结算 → 魂会静态（同任务，下一拍读）
          }
          }   // relocate 命中分支
        }
      }
      if (s_lastUserLen) {
        mind.evolveAfterChat((int)s_lastUserLen);
        mind.trustUpdate(1, 0);
        s_lastUserLen = 0;
      }
      s_sawUserSinceExp = true;
      // C4 反思阈值：设备回复的累积权重较低，但也算"未反思的内容量"
      s_unreflectedImp.fetch_add(1, std::memory_order_relaxed);
      break;
    case 2:   // MCP：记忆强化
      memory.rememberBoost(text);
      memory.logEvent("event", "【主人要我记住】" + text);
      break;
    case 3: { // MCP：教技能
      size_t bar = text.find('|');
      if (bar != std::string::npos) {
        std::string trig = text.substr(0, bar), instr = text.substr(bar + 1);
        laapSnapMake("skills", true);   // P0-3：技能写入点先强制快照
        if (!skills.teach(trig, instr))
          ESP_LOGW(TAG, "MCP 教技能不合规：「%s」", text.c_str());
        else
          ESP_LOGI(TAG, "MCP 已学会：说「%s」→ %s", trig.c_str(), instr.c_str());
      }
      break;
    }
    case 5:   // MCP：新目标
      laapSnapMake("goals", true);   // P0-3：目标登记=goals 写入点，先拍后写（审计 P2 补缺口）
      if (mind.addIntent(text, (uint32_t)time(nullptr)))
        ESP_LOGI(TAG, "MCP 新目标：「%s」", text.c_str());
      break;
    case 6: { // 相机：云视觉描述回来——世界模型"看见"+情景记忆+好奇满足
      size_t bar = text.find('|');
      std::string q = bar == std::string::npos ? std::string() : text.substr(0, bar);
      std::string desc = bar == std::string::npos ? text : text.substr(bar + 1);
      mind.onVision(desc);
      float nov = memory.noveltyOf(desc);   // 关键词基线新颖度
      if (nov >= 0) mind.onDiscovery(nov);  // 看到新东西=发现新知（active inference）
      memory.logEvent("event",
                      "【看见】" + (q.empty() ? std::string() : "主人让看「" + q + "」：") + desc);
      ESP_LOGI(TAG, "视觉落账（%uB）：%s", (unsigned)desc.size(), desc.c_str());
      // C4 反思阈值：看见的内容按其写时重要性累积
      s_unreflectedImp.fetch_add((uint32_t)memory.lastImp.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
      break;
    }
    case 7: { // 晨间整理（MCP night_review_apply 转发）：云 LLM 已判断，设备执行
      // 整理是自进化写载体（删记忆/改情绪）——执行前先拍自我快照（12h 节流），
      // 出问题可从面板 /api/snapshots 回滚（后悔药，2026-12-21 补移植）
      laapSnapAll(false);
      std::string sec[4];
      size_t start = 0;
      for (int i = 0; i < 4; i++) {
        size_t sp = text.find('\x1F', start);
        sec[i] = (sp == std::string::npos) ? text.substr(start) : text.substr(start, sp - start);
        if (sp == std::string::npos) break;
        start = sp + 1;
      }
      int mm = 0;
      bool gate = metacog_gate();   // P1-2：门关=只增不删（对既有记忆的修改全拦）
      if (gate) {
        mm = memory.moodApply(sec[0]);      // 情绪精标注（行号|情绪）
        memory.applyTidyOps(sec[1]);        // 删低价值（内部日志输出删除数）
      } else {
        ESP_LOGW(TAG, "元认知门关闭：本次整理跳过删记忆/改情绪（成事率低/教训连翻）");
        memory.logEvent("event", "【元认知门】自我状态不佳，本次晨间整理只新增（关系/总结），不删不改。");
      }
      int rr = memory.relationsApply(sec[2]); // 关系抽取（偏好|承诺|边界）
      if (sec[3].size() >= 8) memory.setSemantic(sec[3]);   // 新自我总结
      // 行号保护窗口关闭：整理变更已执行完，恢复淘汰重写资格
      // （ms 一并清零：配合 30 分钟兜底处的 ms!=0 守卫，防陈旧时间戳误判）
      s_reviewActive = false;
      s_reviewActiveMs = 0;
      memory.setRewriteSuspend(false);
      s_unreflectedImp.store(0, std::memory_order_relaxed);   // 已反思：阈值累积清零
      ESP_LOGI(TAG, "晨间整理：情绪改 %d 条，关系 +%d 条，总结 %uB%s",
               mm, rr, (unsigned)sec[3].size(), gate ? "" : "（门控：只增不删）");
      break;
    }
    case 8:   // 云情绪回灌：服务器对回复的情绪判断 → 本地心情微调（白名单内）
      if (mind.onCloudEmotion(text))
        ESP_LOGI(TAG, "云情绪回灌：%s → 心情微调", text.c_str());
      break;
    case 9:   // MCP：进化提案（学习中发现的可改进固件/能力的想法，i=5 高重要性）
      memory.logEvent("event", "【进化提案】" + text);
      ESP_LOGI(TAG, "进化提案（%uB）：%s", (unsigned)text.size(), text.c_str());
      break;
    default:
      break;
    }
  }
}

// ============================================================
// 黑匣子：异常重启 → 记进情景记忆（它"知道"自己挂过）
// ============================================================
static const char* rst_reason_cn() {
  switch (esp_reset_reason()) {
    case ESP_RST_PANIC: return "程序崩溃（panic）";
    case ESP_RST_INT_WDT: return "中断看门狗";
    case ESP_RST_TASK_WDT: return "任务看门狗";
    case ESP_RST_WDT: return "看门狗超时";
    case ESP_RST_BROWNOUT: return "欠压复位";
    default: return nullptr;
  }
}

// 故障日志文件：追加 + 滚动上限（>3.5KB 砍掉前一半，最新崩溃始终在窗口内；
// 每条 ~100B、崩溃是低频事件，滚动成本可忽略）
static void crashlog_append(const std::string& line) {
  const char* kPath = "/mem/crashlog.txt";
  if (laap::fs_size(kPath) > 3500) {
    std::string all;
    if (laap::fs_read(kPath, all) && all.size() > 200) {
      size_t half = all.find('\n', all.size() / 2);
      if (half != std::string::npos)
        laap::fs_write_buf(kPath, all.data() + half + 1, all.size() - half - 1);
    }
  }
  laap::fs_append(kPath, line);
}

std::string life_crash_log_read(int maxBytes) {
  if (maxBytes <= 0) return "";   // 对抗审查 P3：substr(size()-负数) 在 -fno-exceptions 下 abort
  std::string all;
  if (!laap::fs_read("/mem/crashlog.txt", all)) return "";
  if ((int)all.size() <= maxBytes) return all;
  return all.substr(all.size() - maxBytes);   // 尾部优先（最新崩溃）
}

// 快照恢复 lessons 后重载 RAM 证据表（审查 D-P1：s_lessons[] 只在启动装载，
// 不重载=旧证据表会在下次 lessons save 时把恢复结果覆盖回去）
void life_lessons_reload() { lessons_load(); }

// ============================================================
// 心跳任务：10s 一拍
// ============================================================
static void life_task(void*) {
  ESP_LOGI(TAG, "意识心跳启动（10s 拍，纯本地+云注入）");
  uint32_t lastTickMs = (uint32_t)(esp_timer_get_time() / 1000LL);
  uint32_t lastIdleMs = 0;
  bool idledOnce = false;
  bool sntpStarted = false;
  for (;;) {
    vTaskDelay(BEAT);
    s_beatNo++;   // P0-5 微 epoch：一拍一个相位标记（10s）
    uint32_t workStartUs = (uint32_t)(esp_timer_get_time());
    if (!sntpStarted) {
      // 首拍（开机 ~10s）：此时 app.Initialize 已把 esp_netif/lwIP 起好，SNTP 才能安全启动
      // 服务器必须回 UTC：ntp.aliyuncs.com 实测回北京时间，叠加 TZ=CST-8 会 +16 小时
      // （2026-10-11 实测：设备 18 点/真实 10 点）——pool.ntp.org 系回真 UTC
      esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
      esp_sntp_setservername(0, "cn.pool.ntp.org");
      esp_sntp_setservername(1, "pool.ntp.org");
      esp_sntp_init();
      sntpStarted = true;
    }
    // E2E 诊断块已摘除（2026-10-11 语音验证通过，M6 观察完毕）
    uint32_t nowMs = (uint32_t)(esp_timer_get_time() / 1000LL);
    float dtMin = (nowMs - lastTickMs) / 60000.0f;
    lastTickMs = nowMs;
    // ---- PSI 内核 ----
    mind.tick(dtMin);
    // P0-4：一拍一次工作空间竞争（候选：预期落空/目标停滞/教训/计划）
    mind.competeWorkspace();
    int rssi = wifi_rssi();
    mind.sense(imuMotionLevel(), rssi);        // 真实运动（QMI8658；未就绪内部惰性重试）
    // R0 ESN 世界预测环（补移植）：动静/信号归一 0..1 → 预测下一拍 →
    // 预测误差=惊讶度回注好奇（noteSurprise 此前零调用断供，2026-12-21 接回）
    {
      float rq = (rssi == 0) ? 0.5f : ((float)(-rssi) - 30.0f) / 60.0f;
      if (rq < 0) rq = 0;
      if (rq > 1) rq = 1;
      r0.tick(imuMotionLevel(), rq);
      mind.noteSurprise(r0.lastErr());
    }
    float tempC = 0;
    if (s_tsens != nullptr) temperature_sensor_get_celsius(s_tsens, &tempC);
    mind.senseBody(tempC, rssi, nowMs, dtMin); // 主控 die 温（0=不可用）
    mind.trust += (0.60f - mind.trust) * 0.01f * dtMin;
    // ---- 对话记账消化 ----
    drain_notes();
    // 目标老化告别痕（begin 的 dropStaleIntents 在锁内拼好，这里锁外落情景记忆）
    {
      std::string aging = mind.takeGoalAgingLog();
      if (!aging.empty()) {
        memory.logEvent("event", aging);
        ESP_LOGI(TAG, "目标老化留痕 %uB", (unsigned)aging.size());
      }
    }
    // ---- 预期结算（R3 预测-误差回环；武装来自主人告别语→需 60s 后的新互动才算"回来了"）----
    uint8_t ec = mind.expectation();
    if (ec != Cognition::EXP_NONE) {
      bool ownerCame =
          mind.lastUserMs != 0 && (int32_t)(mind.lastUserMs - mind.expectAtMs()) > 60000;
      if (ec == Cognition::EXP_OWNER_COME && ownerCame) {
        mind.expectOutcome(true);
        s_sawUserSinceExp = false;
      } else {
        // 审查 A-P1：本拍 drain 刚武装的预期，expectAtMs 晚于拍首 nowMs——
        // 无符号减法下溢成 ~49.7 天 → 10 分钟观察窗恒"已到"、当拍即结算。
        // 结算时钟必须取实时时刻（同息屏 nowMs2 的修法）
        uint32_t nowMs3 = (uint32_t)(esp_timer_get_time() / 1000LL);
        if (nowMs3 - mind.expectAtMs() > 600000UL) {
          bool fulfilled;
          if (ec == Cognition::EXP_OWNER_COME) fulfilled = ownerCame;
          else if (ec == Cognition::EXP_OWNER_AWAY) fulfilled = !ownerCame;
          else if (ec == Cognition::EXP_WORLD_ACTIVE) fulfilled = s_sawUserSinceExp;
          else fulfilled = !s_sawUserSinceExp;
          mind.expectOutcome(fulfilled);
          s_sawUserSinceExp = false;
        }
      }
    }
    // ---- 表达：dominance 过阈值（经云出声）——唯一的"自发声"通道 ----
    if (mind.dominance() >= 0.55f) try_express(false, "tick");
    // ---- 内省（原独白静默化）：想/整理只在内核留记录，不出声 ----
    if (cfg.idleEveryMin > 0 && !host_busy() && !in_quiet_window()) {
      uint32_t idleGap = (idledOnce ? cfg.idleEveryMin : cfg.idleSilenceMin) * 60000UL;
      bool needDriven = mind.intentCount() > 0 ||
                        mind.needs().curiosity >= 0.55f ||
                        mind.needs().expression >= 0.55f;
      if (needDriven && nowMs - lastIdleMs > idleGap) {
        if (try_monologue(false)) {
          idledOnce = true;
          lastIdleMs = nowMs;
        } else {
          lastIdleMs = nowMs - idleGap + 30000UL;   // 失败 30s 后重试
        }
      }
    }
    // ---- 魂会（P1）：设备挑一个目标，敲窗让云 LLM 做一步推进并写回 ----
    try_soulmeet(nowMs);
    // ---- P0-4 目标停滞候选：焦点目标 >24h 没推进 → 进工作空间（1h 最多投一次）----
    {
      static uint32_t s_lastStallMs = 0;
      uint32_t ageMs = mind.focusGoalAgeMs();
      if (ageMs > 24UL * 3600000UL &&
          (s_lastStallMs == 0 || nowMs - s_lastStallMs > 3600000UL)) {
        int fgS = mind.focusGoal();
        if (fgS >= 0) {
          std::string gt, pp, nn;
          mind.goalBrief(fgS, gt, pp, nn);
          mind.submitWorkspace("goal-stall",
                               "目标「" + utf8_cut(gt, 24) + "」已经 " +
                                   std::to_string((unsigned long)(ageMs / 3600000UL)) +
                                   " 小时没推进",
                               0.66f);
          s_lastStallMs = nowMs;
        }
      }
    }
    // ---- P0-5 发散度候选：近 8 条情景太同质 → 投发散提议进 C1（1h 一次）----
    {
      static uint32_t s_lastDivergeMs = 0;
      if ((s_lastDivergeMs == 0 || nowMs - s_lastDivergeMs > 3600000UL) &&
          !host_busy() && !owner_recent(5 * 60000UL) && capacity_tier() < 2) {
        int divCnt = 0;
        float div = tail_divergence(memory.episodicNumberedTail(8), divCnt);
        s_lastDivergeMs = nowMs;   // 无论是否触发都按小时计（度量本身有整读 IO）
        if (div < 0.18f)
          mind.submitWorkspace("diverge",
                               "最近的想法有点同质（发散度 " +
                                   std::to_string((int)(div * 100)) + "/100），"
                                   "换个没碰过的话题或方向看看？",
                               0.50f);
      }
    }
    // ---- P1/P2 日检：提案/候选教训过期（每天 4 点一次）----
    // 晨间整理行号保护窗口的 30 分钟兜底：云端拿了素材但没来 apply（掉线/拒答）
    // 时不许永久挂起淘汰重写
    if (s_reviewActive && s_reviewActiveMs.load() != 0 &&
        nowMs - s_reviewActiveMs.load() > 30UL * 60000UL) {
      s_reviewActive = false;
      s_reviewActiveMs = 0;   // 关窗清零（语义：active=false 且 ms=0）
      memory.setRewriteSuspend(false);
      ESP_LOGW(TAG, "晨间整理窗口 30 分钟未 apply，解除行号保护（淘汰重写恢复）");
    }
    static int32_t s_houseDay = -1;
    if (time_ok()) {
      time_t nowT = time(nullptr);
      struct tm ht;
      localtime_r(&nowT, &ht);
      if (ht.tm_hour == 4 && s_houseDay != ht.tm_yday) {
        s_houseDay = ht.tm_yday;
        int dp = mind.dropStaleProposals((uint32_t)nowT);
        int dl = lessons_expire((uint32_t)nowT);
        // 目标老化（14/21/3 天规则）：begin 里的调用发生在 SNTP 之前（时钟未同步
        // 必早退），这里是全工程唯一有效调用点（2026-12-21 审计 P1——此前整套
        // 老化机制是死代码）。留痕由 takeGoalAgingLog 下一拍取走落情景记忆。
        mind.dropStaleIntents((uint32_t)nowT);
        // C4 Level2：自生技能指标 A/B 日检（成事率退化/教训连翻 → 自动退役）
        {
          std::string ab = skills.abRetireCheck((int)s_smTotal, (int)s_smIdleN, s_refuteStreak);
          if (!ab.empty()) {
            memory.logEvent("event", "【技能退役】" + ab + "（指标 A/B 日检）");
            laapSnapMake("skills", true);
            ESP_LOGW(TAG, "Level2 A/B 退役：%s", ab.c_str());
          }
        }
        ESP_LOGI(TAG, "日检：提案过期 %d，候选教训过期 %d", dp, dl);
      }
    }
    // P2-1 作息落盘（30 分钟节流）；P2-2 生日补记（开机时时钟未同步）
    rhythm_save(false);
    identity_ensure_time();
    // P2-4 自复制沙盒：仅空闲时，每 30 秒最多 48 条指令
    if ((s_beatNo % 3) == 0 && !host_busy()) organism.tick(48);
    // ---- 意图提醒（2026-12-22 需求：静默化）——设备不再主动开口提目标，目标情况
    // 只在主人主动询问时经 get_status 的 goal_board 汇报。惦记仍留痕：事件进记忆
    // （晨间整理可压缩）+ 提案进工作区（面板目标板卡可见），不占表达冷却/预算 ----
    // 边沿（忙→闲）只负责"武装"；主人安静 ≥8 分钟才留痕。冷却 60 分钟防灌水；
    // 多目标轮转（每次留一条，不重复念叨同一个）
    static bool s_prevBusy = false;
    static bool s_remindArmed = false;
    static uint32_t s_lastRemindMs = 0;
    static uint8_t s_remindSeq = 0;
    {
      bool busyNow = host_busy();
      uint32_t cd = 60 * 60000UL;
      // 武装条件：刚结束的这场对话确实有主人参与（5 分钟内主人说过话）——
      // 否则设备自己独白会话结束也会误武装（实测：开机后无人在场也乱提）
      if (s_prevBusy && !busyNow && mind.intentCount() > 0 && !in_quiet_window() &&
          mind.lastUserMs != 0 && nowMs - mind.lastUserMs < 300000) {
        if (s_lastRemindMs == 0 || nowMs - s_lastRemindMs > cd) s_remindArmed = true;
      }
      // 留痕：主人安静 ≥8 分钟（与旧开口时机一致；只是不再出声）
      if (s_remindArmed && !busyNow && mind.intentCount() > 0 && !in_quiet_window() &&
          !owner_recent(8 * 60000UL)) {
        // P1 目标轮转：只在**活跃**目标里轮转（提醒一个已完成/受阻的目标会显得糊涂），
        // s_remindSeq 取模避免永远只记第一条
        int activeN = mind.activeGoalCount();
        if (activeN == 0) {
          s_remindArmed = false;
        } else {
          int gi = mind.activeGoalAt(s_remindSeq % activeN, activeN);
          std::string idea, prog, next;
          if (gi < 0 || !mind.goalBrief(gi, idea, prog, next) || idea.empty()) {
            s_remindArmed = false;   // 目标已过期/被删：等下一轮对话重新武装
          } else {
            laapSnapMake("goals", true);   // P0-3：工作区写入点，先拍后写
            memory.logGoalEvent("event", "【意图留痕】还在惦记：「" + utf8_cut(idea, 40) +
                                             "」（" + utf8_cut(next, 40) + "）", idea);
            mind.submitWorkspace("reminder", "惦记：「" + utf8_cut(idea, 30) + "」" +
                                                 utf8_cut(next, 40), 0.50f);
            s_remindSeq++;
            s_lastRemindMs = nowMs;
            s_remindArmed = false;
            ESP_LOGI(TAG, "意图提醒留痕（目标[%d]，静默不出声）", gi + 1);
          }
        }
      }
      s_prevBusy = busyNow;
    }
    // ---- C4 反思阈值触发（Generative Agents 借鉴）：未反思重要性累积 ≥ 阈值 →
    // 提前整理（静音契约），不等清晨窗口——"有事才想"而不是"到点才想"。
    // s_refTrigDay 限每天 1 次（避免同一批内容反复整理）；清晨 6-8 点的整理
    // 是独立通道不走 R 配额，R 配额（2/日）专供阈值触发。
    static int32_t s_refTrigDay = -1;
    if (time_ok() && !host_busy() && !in_quiet_window() && memory.count() >= 30 &&
        !owner_recent(10 * 60000UL) && capacity_tier() < 2 &&
        s_unreflectedImp.load(std::memory_order_relaxed) >= REFLECT_THRESHOLD) {
      time_t nowT2 = time(nullptr);
      struct tm tv2;
      localtime_r(&nowT2, &tv2);
      if (s_refTrigDay != tv2.tm_yday) {
        std::string why;
        if (!budget_gate('R', why)) {
          act_log(2, false, why + "（未反思累积 " +
                                 std::to_string((unsigned)s_unreflectedImp.load()) + "）");
          s_unreflectedImp.store(0, std::memory_order_relaxed);   // 配额尽：清累积防每拍重试
        } else {
          std::string pend = std::string(
              "【心声】这不是主人说话。最近积累了不少没消化的经历（未反思重要性 " +
              std::to_string((unsigned)s_unreflectedImp.load()) + "/" +
              std::to_string((unsigned)REFLECT_THRESHOLD) + "），现在做一次轻整理："
              "先调 consciousness.night_review_context 看最近的记忆，再用 "
              "consciousness.night_review_apply 提交——删掉重复无价值的、把情绪标签改准、"
              "必要时更新自我总结（不超过 60 字）。琐碎记忆可用 {\"n\":行号,\"op\":\"grade\",\"g\":\"X\"} "
              "降为噪音。禁止寒暄；这是设备的内部整理会话，主人不在线——"
              "不要说任何面向主人的话，最终回复只输出一个句号。");
          if (knock_and_pend(sanitize_utf8(utf8_cut(pend, 700)))) {
            budget_spend('R');
            s_refTrigDay = tv2.tm_yday;
            s_unreflectedImp.store(0, std::memory_order_relaxed);
            act_log(2, true, "未反思重要性累积超阈值，提前整理（今日第 " +
                                 std::to_string(s_budRevN) + " 次）");
            ESP_LOGI(TAG, "反思阈值触发：提前整理已挂起");
          }
        }
      }
    }
    // ---- 晨间整理（梦）：安静窗结束后的清晨触发一次/天，云 LLM 经 MCP 工具整理记忆 ----
    // （原版夜间反思在深夜静默执行；挪到 6-8 点 + 契约静音化（2026-12-22）：这是
    //  设备的内部整理会话，主人不在线——不说话，最终回复只输出一个句号）
    // C4 新增 grade op：整理不只删，还能给记忆升级/降级保留档
    static int32_t s_reviewDay = -1;
    if (time_ok() && !host_busy() && memory.count() >= 30) {
      time_t nowT = time(nullptr);
      struct tm tv;
      localtime_r(&nowT, &tv);
      if (tv.tm_hour >= 6 && tv.tm_hour < 8 && s_reviewDay != tv.tm_yday) {
        // C5+审计修复：心境提示必须在契约正文**之前**——状态提示排在待答内容
        // 之后会被模型当成要回应的内容，破坏"只输出一个句号"的静音契约
        std::string mbg2 = mind.moodBgLine();
        std::string pend = std::string(
            "【心声】这不是主人说话。天刚亮，你刚从梦里醒来（收魂时刻）。") +
            (mbg2.empty() ? std::string() : "（你近几小时的心境：" + mbg2 + "，仅作背景，不要回应它。）") +
            std::string(
            "请做两件事。"
            "第一，整理自己的记忆：先调 consciousness.night_review_context 看最近的记忆，"
            "再用 consciousness.night_review_apply 提交——删掉重复无价值的（tidy_ops 的 op=del），"
            "把情绪标签改准（mood_lines）、抽出关于主人的偏好承诺边界（relation_lines），"
            "写自我总结（summary，不超过 60 字；若最近经历改变了你对自己的认识就重写，"
            "没有变化就保持原样）。对不该删但要降权的琐碎记忆，可用 {\"n\":行号,\"op\":\"grade\",\"g\":\"X\"}"
            " 降为噪音（加速遗忘）；对值得长期保留的用 \"g\":\"M\" 升为受保护档。"
            "第二，核对目标：调 consciousness.goal_context 看目标板，把明显完成的目标用 "
            "consciousness.goal_update（action=done）结算，久未推进的标 action=blocked "
            "并写明卡在哪。禁止寒暄；这是设备的内部整理会话，主人不在线——"
            "不要说任何面向主人的话，最终回复只输出一个句号。");
        if (knock_and_pend(sanitize_utf8(utf8_cut(pend, 900))))
          s_reviewDay = tv.tm_yday;   // 敲门成功才算触发
      }
    }
    // 心声 TTL：15 分钟没人理=过期清空（防陈旧指令被后来的 get_status 误读）
    if (!s_pendingSay.empty() && nowMs - s_pendingSayMs > 900000UL)
      s_pendingSay.clear();
    // 宿主忙（聆听/说话/播报）= 用户在互动：点亮兜底（板级按钮钩子之外的保险）
    if (host_busy()) {
      std::lock_guard<std::mutex> g(s_noteMux);
      note_activity_locked();
    }
    // ---- 息屏：闲置 SCREEN_OFF_MIN 分钟 → 背光归零 ----
    // （上游仅部分板在板级实现息屏；立创板无——补在心跳：唯一知道"对话是否在发生"的地方）
    // 用实时时间减：beat 开头的 nowMs 早于本拍 drain/activity 更新的 lastActive，
    // 无符号相减会下溢成 40 亿→每拍误息屏（实测）
    {
      uint32_t nowMs2 = (uint32_t)(esp_timer_get_time() / 1000LL);
      if (s_setScreen != nullptr && !s_screenOff && cfg.screenOffMin > 0 &&
          nowMs2 - s_lastActiveMs > cfg.screenOffMin * 60000UL) {
        s_setScreen(false);
        s_screenOff = true;
        ESP_LOGI(TAG, "闲置 %u 分钟，息屏", (unsigned)cfg.screenOffMin);
      }
    }
    // ---- P0-5 TDM-lite：本拍工作耗时 EMA → 占空比（相位微 epoch 可观测）----
    {
      uint32_t workUs = (uint32_t)(esp_timer_get_time()) - workStartUs;
      float workMs = workUs / 1000.0f;
      s_workEmaMs = s_workEmaMs * 0.9f + workMs * 0.1f;
      s_dutyPct = s_workEmaMs / (10000.0f + s_workEmaMs) * 100.0f;
      if (s_beatNo % 360 == 0)
        ESP_LOGI(TAG, "TDM epoch=%u duty=%.2f%% work=%.1fms", (unsigned)s_beatNo,
                 (double)s_dutyPct, (double)s_workEmaMs);
    }
    mind.saveEvolution();
    // ---- MCP 状态快照刷新（含主人教的技能/须遵守的规则/惦记的目标——
    //      "声音"人设由 xiaozhi.me 角色介绍定义；这里供"该遵守什么"）----
    {
      std::string snap = mind.worldJson();
      std::string intentsNow = mind.intentsLine();
      if (!snap.empty() && snap.back() == '}') {
        snap.pop_back();
        char extra[64];
        snprintf(extra, sizeof(extra), ",\"memory_count\":%u", (unsigned)memory.count());
        snap += extra;
        std::string sk = skills.promptLine();
        if (!sk.empty()) snap += ",\"skills\":\"" + json_escape(sk) + "\"";
        std::string rl = rules.promptLine();
        if (!rl.empty()) snap += ",\"rules\":\"" + json_escape(rl) + "\"";
        std::string it = intentsNow;
        if (!it.empty()) snap += ",\"intents\":\"" + json_escape(it) + "\"";
        // 目标板（P0）：含状态/最近进展/下一步——云端回答"你在忙什么/目标进展"
        // 的依据，也是 goal_context 的轻量镜像（全量板走 goal_context 工具）
        std::string gb = mind.goalContext();
        if (!gb.empty()) snap += ",\"goal_board\":\"" + json_escape(utf8_cut(gb, 600)) + "\"";
        // C1 全局广播：预期落空等显著事件 30 分钟内的"此刻占据注意"——
        // 原版经系统提示词注入；MCP-first 后并入快照（否则写了没人读，断供）
        std::string bc = mind.broadcastLine();
        if (!bc.empty()) snap += ",\"broadcast\":\"" + json_escape(bc) + "\"";
        // 心声门铃的内容：敲门已发出（短 detect），云端 get_status 到这里取话
        if (!s_pendingSay.empty())
          snap += ",\"pending_say\":\"" + json_escape(s_pendingSay) + "\"";
        // 节奏参数外带（云端回答"你多久说一次话"的依据；tune 调参前先看现值）
        // 注意：idle 两个参数控制的是静默**内省**节奏（不出声）；出声节奏只由
        // 表达冷却+主人静默+静音窗决定
        char rhy[128];
        snprintf(rhy, sizeof(rhy), ",\"rhythm\":\"表达冷却%um 内省%u-%um 静音%d-%d点 息屏%um\"",
                 (unsigned)cfg.expressCdMin, (unsigned)cfg.idleSilenceMin,
                 (unsigned)cfg.idleEveryMin, cfg.quietStart, cfg.quietEnd,
                 (unsigned)cfg.screenOffMin);
        snap += rhy;
        // P0-2 自模型：身份/能力/边界/当前焦点/连续性（ASAC/Functional Selves-lite）
        {
          std::string ftxt;
          int fg2 = mind.focusGoal();
          if (fg2 >= 0) {
            std::string pp, nn;
            mind.goalBrief(fg2, ftxt, pp, nn);
          }
          char cb[24];
          snprintf(cb, sizeof(cb), "%.2f", (double)identity_score());
          snap += ",\"self_model\":{\"identity\":\"小智·LAAP\",\"generation\":";
          snap += std::to_string((unsigned long)mind.generation());
          snap += ",\"boots\":";
          snap += std::to_string((unsigned long)s_bootCount);
          snap += ",\"focus\":\"";
          snap += json_escape(ftxt.empty() ? std::string("无") : ftxt);
          snap += "\",\"capabilities\":\"对话/记忆/检索/视觉/搜索/目标/内省/时间感\",";
          snap += "\"limits\":\"无设备APIKey;单条记忆400B;目标4条\",\"continuity\":";
          snap += cb;
          snap += "}";
        }
        // P0-3 福利五维：功能性代理（不是意识/感受主张）+ 效价标量
        {
          uint32_t mc = memory.count();
          float narr = 0.0f;
          if (mc > 0) narr = 0.4f + (mc >= 100 ? 0.4f : (float)mc / 100.0f * 0.4f);
          narr += identity_score() * 0.2f;
          if (narr > 1.0f) narr = 1.0f;
          char wf[176];
          snprintf(wf, sizeof(wf),
                   ",\"welfare\":{\"phenomenal\":%.2f,\"affective\":%.2f,"
                   "\"metacognitive\":%.2f,\"narrative\":%.2f,\"agency\":%.2f}",
                   (double)mind.senseRichness(), (double)mind.valence(),
                   (double)mind.metacogScore(), (double)narr,
                   (double)mind.goalAgencyScore());
          snap += wf;
        }
        // P0-4 点火率 / P0-5 相位时钟 / P1-1 教训 / P1-3 容量 / P1-4 提案
        snap += ",\"ignition\":\"" + json_escape(mind.ignitionLine()) + "\"";
        {
          char tk[96];
          snprintf(tk, sizeof(tk),
                   ",\"tick\":{\"epoch\":%u,\"duty_pct\":%.2f,\"work_ms\":%.1f}",
                   (unsigned)s_beatNo, (double)s_dutyPct, (double)s_workEmaMs);
          snap += tk;
        }
        std::string ls = lessons_line();
        if (!ls.empty()) snap += ",\"lessons\":\"" + json_escape(utf8_cut(ls, 220)) + "\"";
        // C4 自生技能：候选区（待回放验证）——魂会验证与面板处理的依据。
        // 审计修复：原截 240B 连一条候选都装不下（3 条满员 ~600B），第 2/3 条
        // 永远不可见=验证队列堵死。按整行截断（不拦腰切断候选行）
        {
          std::string sp = skills.candidatesLine();
          if (!sp.empty()) {
            std::string kept;
            size_t p3 = 0;
            while (p3 < sp.size() && kept.size() < 800) {
              size_t e3 = sp.find('\n', p3);
              std::string ln = (e3 == std::string::npos) ? sp.substr(p3)
                                                         : sp.substr(p3, e3 - p3);
              p3 = (e3 == std::string::npos) ? sp.size() : e3 + 1;
              if (!ln.empty() && kept.size() + ln.size() + 1 <= 800) {
                kept += ln;
                kept += '\n';
              } else {
                break;
              }
            }
            snap += ",\"skill_props\":\"" + json_escape(kept) + "\"";
          }
        }
        std::string pr = mind.proposalsLine();
        if (!pr.empty())
          snap += ",\"goal_proposals\":\"" + json_escape(utf8_cut(pr, 240)) + "\"";
        if (!s_councilLine.empty())
          snap += ",\"soul_council\":\"" + json_escape(s_councilLine) + "\"";
        snap += ",\"capacity\":\"" + json_escape(capacity_line()) + "\"";
        snap += ",\"metacog\":\"" + json_escape(metacog_line()) + "\"";
        snap += ",\"organism\":\"" + json_escape(organism.line()) + "\"";
        snap += ",\"owner_rhythm\":\"" + json_escape(owner_rhythm_line()) + "\"";
        // C5 心境层 + 念头气泡（面板可见的"心里掠过的念头"，零语音）
        {
          std::string mbg = mind.moodBgLine();
          if (!mbg.empty()) snap += ",\"mood_bg\":\"" + json_escape(mbg) + "\"";
          std::string tb = mind.thoughtBubblesJson();
          if (!tb.empty() && tb != "[]") snap += ",\"thoughts\":" + tb;
        }
        // C4 反打扰预算 + 行动日志（灵台面板可解释：为什么说了/为什么没说）
        snap += ",\"budget\":\"" + json_escape(budget_line()) + "\"";
        {
          std::string al = "[";
          int emitted = 0;
          for (int k = 0; k < s_actLogN && emitted < 6; k++) {
            const ActLog& e = s_actLog[(s_actLogHead - 1 - k + 8) % 8];
            if (emitted) al += ",";
            al += "{\"t\":\"" + std::to_string((unsigned long)e.ts) + "\",\"c\":\"";
            al += (e.cat < 3) ? kActCat[e.cat] : "?";
            al += "\",\"ok\":";
            al += e.ok ? "1" : "0";
            al += ",\"r\":\"" + json_escape(e.reason) + "\"}";
            emitted++;
          }
          al += "]";
          snap += ",\"act_log\":" + al;
        }
        snap += "}";
      } else {
        // 尾字符守卫失败=worldJson 截断/损坏：赋最小错误 JSON 让云端可见故障标记。
        // （不赋值会让 s_statusSnap 停留上一拍旧值=快照冻结、故障不可见，审计 P2）
        snap = "{\"error\":\"snap_truncated\"}";
      }
      std::lock_guard<std::mutex> g(s_snapMux);
      s_statusSnap = snap;
      // intentsNow 已并入 snap 的 "intents" 字段；原 s_intentsSnap 缓存全工程零读（审计 2026-12-22 移除）
    }
    // ---- 队列化快照恢复（审计 P1）：面板恢复请求由 httpd 入队（laapSnapRequestRestore），
    // 此处（get_status 快照刷新之后）单写者取走执行——与 goals/rules/lessons 等全部
    // 自我文件写点天然串行，消除 httpd 直改文件的跨任务竞态
    {
      int rq = laapSnapTakeRestoreRequest();
      if (rq >= 0) {
        ESP_LOGW(TAG, "执行队列化快照恢复 idx=%d（心跳上下文，写点串行）", rq);
        bool ok = laapSnapRestoreByIndex(rq);
        ESP_LOGW(TAG, "队列化快照恢复 idx=%d 执行完毕（%s）", rq, ok ? "成功" : "失败");
      }
    }
    // ---- 黑匣子喂狗：本拍结束，把"此刻在干什么"写进 RTC（跨重启保持）----
    // R0 学习进度随拍节流落盘（2 分钟一次；预测连续性跨重启）
    if ((s_beatNo % 12) == 0) r0.saveState();
    {
      uint8_t k = 255;
      {
        std::lock_guard<std::mutex> g(s_noteMux);
        if (!s_notes.empty()) k = s_notes.back().first;
      }
      s_bbRtc.magic = kBBMagic;
      s_bbRtc.beatNo = s_beatNo;
      s_bbRtc.lastKind = k;
      s_bbRtc.heapMin = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
      s_bbRtc.upSec = nowMs / 1000UL;
      s_bbRtc.goalN = (uint32_t)mind.activeGoalCount();
    }
  }
}

// ============================================================
// 启动：黑匣子 + SNTP + 心跳任务（boot 成功路径末调用）
// ============================================================
void life_start() {
  // 黑匣子现场读取：上次异常重启前的 RTC 状态（拍号/最近活动/堆水位/运行时长）
  BlackboxRTC bb = {};
  bool hasBB = (s_bbRtc.magic == kBBMagic);
  if (hasBB) {
    bb = s_bbRtc;        // 先拷副本再清标志
    s_bbRtc.magic = 0;   // 读后即清（正常重启不重复记）
    ESP_LOGW(TAG, "[黑匣子] 现场可考：拍%lu 最近记账kind=%lu 堆最低块%uB 已运行%lus 目标%lu",
             (unsigned long)bb.beatNo, (unsigned long)bb.lastKind,
             (unsigned)bb.heapMin, (unsigned long)bb.upSec, (unsigned long)bb.goalN);
  }
  if (const char* why = rst_reason_cn()) {
    ESP_LOGW(TAG, "[黑匣子] 上次重启原因: %s", why);
    // 故障日志文件（self.upload_crash_log 上传 Gitee 供主人的工程助手分析）：
    // 与情景记忆分开——记忆会淘汰，这里的硬日志保证"崩溃史"可考
    {
      char cline[160];
      snprintf(cline, sizeof(cline),
               "G%u 异常重启：%s，崩溃前心跳拍%lu、堆最低块%uB、已运行%lus",
               (unsigned)mind.generation(), why,
               (unsigned long)(hasBB ? bb.beatNo : 0),
               (unsigned)(hasBB ? bb.heapMin : 0),
               (unsigned long)(hasBB ? bb.upSec : 0));
      crashlog_append(cline);
    }
    if (memory.count() > 0) {
      std::string ev = std::string("[黑匣子] 刚才发生了一次异常重启（") + why + "）";
      if (hasBB) {
        char det[96];
        snprintf(det, sizeof(det), "，崩溃前心跳拍%lu、堆最低块%uB、已运行%lus",
                 (unsigned long)bb.beatNo, (unsigned)bb.heapMin, (unsigned long)bb.upSec);
        ev += det;
      }
      ev += "。我可能丢了刚才说到一半的话。";
      memory.logEvent("event", ev);
    }
  }
  // P1-1 教训候选 / P2-1 作息直方图 / P2-2 身份连续性 / C4 反打扰预算：装载持久状态
  lessons_load();
  rhythm_load();
  identity_load();
  budget_load();
  s_bootCount++;
  identity_save();
  // P2-4 自复制沙盒：随机种子。世代/基因组经 begin 内部的 loadState 从
  // /mem/organism.txt 恢复（跨重启连续——旧注释"重启归零=新沙盒"与实现相反，
  // 2026-12-21 审计修正；手动删该文件=开新沙盒）
  organism.begin((uint32_t)esp_random());
  // R0 ESN 世界预测环：储备池固定种子重建 + 恢复读出层学习进度（身体直觉跨重启）
  r0.begin();
  r0.loadState();
  setenv("TZ", "CST-8", 1);
  tzset();
  // SNTP 必须延到心跳首拍再启：本函数在 app_main 里跑于 app.Initialize()（esp_netif
  // 起 lwIP）之前，提前 esp_sntp_init 会在 tcpip.c:318 断言崩溃循环（2026-10-10 实测 P0）
  // 身体感：主控 die 温（内置传感器）+ QMI8658 运动（失败则惰性重试，不影响主流程）
  temperature_sensor_config_t tcfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
  if (temperature_sensor_install(&tcfg, &s_tsens) == ESP_OK &&
      temperature_sensor_enable(s_tsens) == ESP_OK) {
    float t0 = 0;
    temperature_sensor_get_celsius(s_tsens, &t0);
    ESP_LOGI(TAG, "体温传感器就绪：%.1f°C", t0);
  } else {
    s_tsens = nullptr;
    ESP_LOGW(TAG, "体温传感器不可用（body_temp=0）");
  }
  imuInit();
  // NVS 节奏配置摘要（查看入口：串口开机日志；修改走 consciousness.tune）
  ESP_LOGI(TAG, "节奏配置（NVS）：表达冷却%um 内省静默%um 内省间隔%um 静音窗%d-%d点 息屏%um",
           (unsigned)cfg.expressCdMin, (unsigned)cfg.idleSilenceMin,
           (unsigned)cfg.idleEveryMin, cfg.quietStart, cfg.quietEnd,
           (unsigned)cfg.screenOffMin);
  s_lastActiveMs = laap_millis();   // 息屏计时起点=启动时刻（防首拍即判定闲置）
  // 心跳栈 10KB：drain→moodApply 等整理路径有 ~3KB 的局部数组（80 条映射表+
// std::string 数组），叠加调用链后 8KB 余量偏紧
  if (xTaskCreate(life_task, "laap_life", 10240, nullptr, 2, nullptr) != pdPASS) {
    ESP_LOGE(TAG, "心跳任务创建失败（意识停摆，宿主对话不受影响）");
  }
}

}  // namespace laap
