#pragma once
// ============================================================
// LAAP-lite 认知核心（移植自 laap-esp32 laap_cognition，语义 1:1）
//   NeedsSystem  ← 需求层（PSI 内在需求，稳态化饱和增长）
//   EmotionEngine← PAD 情绪（mood 由需求+愉悦度合成）
//   WorldModel   ← internal_world（世界模型快照 JSON）
//   Evolution    ← hebbian_learner（性格/权重随经历进化）
// 移植映射：String→std::string、millis→esp_timer、LittleFS→laap_fs、
//           ESP.getFreeHeap→esp_get_free_heap_size、Serial→ESP_LOG
// ============================================================
#include <cstdint>
#include <string>
#include <mutex>

namespace laap {

struct Needs {
  float energy = 0.30f;     // 能量/休息需求
  float curiosity = 0.40f;  // 好奇/探索需求
  float social = 0.45f;     // 社交/归属需求
  float security = 0.20f;   // 安全/秩序需求
  float expression = 0.35f; // 表达/创造需求
};

enum class Mood : uint8_t { Calm, Happy, Curious, Excited, Lonely, Anxious, Tired };

class Cognition {
public:
  void begin();                       // 加载进化状态，世代+1
  void tick(float dtMin);             // PSI 心跳：需求随时间演化
  void onUserInteraction();           // 主人说话：社交/好奇释放
  // onExpressed 已删（2026-12-21 审计：表达改走云后无本地调用点）
  void onMonologue();                 // 独白也算"说了话"（满足度低于对话）
  void onDiscovery(float gain01);     // 发现新知（active inference，gain=新颖度 0..1）

  // ---- P0-3 效价标量 + 福利自检原料（ReCoN/Mikeda-lite）----
  // valence：此刻"境况好坏"的连续标量（0=很差 0.5=中性 1=很好），由需求缺口/
  // 愉悦/信任/负反馈合成；welfare 五维在心跳侧用这些原料做**功能性**自检。
  float valence() const { return valence_; }
  void valenceNudge(float d);         // 事件级微调（目标推进/空转/落空等）
  float senseRichness() const;        // 感知通道丰富度 0..1（现象层代理）
  float metacogScore() const;         // 元认知活跃度 0..1（预期样本/广播/世代）
  float goalAgencyScore() const;      // 目标能动性 0..1（有进展会话占比）

  // ---- R3 预测-误差回环 ----
  enum : uint8_t { EXP_NONE = 0, EXP_OWNER_COME, EXP_OWNER_AWAY, EXP_WORLD_ACTIVE, EXP_WORLD_QUIET };
  void setExpectation(uint8_t cat);
  void expectOutcome(bool fulfilled);
  // P2-1 潜在世界模型：主人此刻出现的先验（0..1，来自作息直方图）。
  // 预期落空时的"惊讶代价"按先验缩放——高先验时段落空更意外，低先验时段更宽容。
  void setExpectPrior(float p01);
  uint8_t expectation() const { return expCat_; }
  uint32_t expectAtMs() const { return expAtMs_; }
  void expectEmaLoad(const uint8_t* blob);
  void expectEmaBlob(uint8_t* out);
  float expectPrecision(uint8_t cat) const;
  float expEma_[5] = {0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
  uint16_t expN_[5] = {0, 0, 0, 0, 0};

  // ---- C1 全局门控广播 ----
  // broadcastSalience 已删（2026-12-21：零调用死代码，实际广播走 submitWorkspace）
  float lastBroadcastTh() const { return bcTh_; }
  std::string broadcastLine() const;
  uint32_t bcCount() const { return bcCount_; }
  std::string metaLine(bool calm = false) const;
  int expHitPercent() const;   // P1-1：预期命中 EMA 均值×100（外部统计外化用；无样本=-1）

  // ---- P0-4 C1 工作空间竞争（GWT-lite）----
  // 候选（预期落空/目标停滞/教训/感知）先入 4 格工作空间，每拍竞争一次：
  // 最高显著度过阈者赢得全局广播；记录焦点切换数作为"点火率"可观测指标。
  void submitWorkspace(const char* kind, const std::string& text, float salience);
  void competeWorkspace();            // 心跳每拍调用（单一写者）
  std::string ignitionLine() const;   // 快照/诊断：焦点切换 N 次/时
  float wsIgnitionRate() const;

  // ---- C3 dominance 负反馈 ----
  void onNegativeFeedback(const char* src);
  void socNudge(float d);
  float expressGain() const { return negGain_; }
  void onExpressSuppressed() { n_.expression *= 0.5f; }
  float negGain_ = 1.0f;
  uint32_t negGainMs_ = 0;

  float bcTh_ = 0;
  std::string bcText_;
  uint32_t lastBcMs_ = 0;
  uint32_t bcCount_ = 0;

  std::string expectLine() const;
  void noteSurprise(float s01);

  // ---- 目标栈（PIANO goals → 目标状态机，2026-11-13 P0）----
  // 目标不再只是字符串：状态（推进中/受阻/完成）+ 最近推进 + 下一步 + 进展环。
  // 推进闭环 = add_intent 登记 → goal_context 查 → 执行一步 → goal_update 写回。
  enum : uint8_t { GST_ACTIVE = 0, GST_BLOCKED = 1, GST_DONE = 2 };
  struct Goal {
    std::string text;           // 正文 ≤60B（引号/反斜杠已消毒，行式解析安全）
    uint32_t born = 0;          // 登记时刻（wall 秒）
    uint8_t status = GST_ACTIVE;
    uint32_t lastWorked = 0;    // 最近写回时刻（0=从未推进）
    std::string next;           // 下一步 ≤60B
    std::string prog[3];        // 进展环 ≤80B（prog[0] 最旧）
    uint16_t workN = 0;         // P0-1 已结算的工作会话数（MAGELLAN-lite 分母）
    uint16_t progN = 0;         // 其中有写回进展的会话数（分子）
  };
  bool addIntent(const std::string& text, uint32_t ts);   // 登记（active；同文任意状态=拒）
  void dropIntent(int i);
  void dropStaleIntents(uint32_t nowTs);   // active>14 天→受阻；受阻>21 天→移除；done>3 天→移除
  void clearDoneGoals();                   // 完结目标出表（情景记忆已留痕）
  void resetEvolution();
  std::string intentsLine() const;         // 仅推进中（面板/persona 行，兼容旧格式）
  std::string goalContext() const;         // MCP goal_context：全量目标板
  // 锁内精确查重（任意状态）：t 与目标正文互为包含=true。add_intent 去重用
  bool goalTextExists(const std::string& t) const;
  // 写回：action 0=进展 1=下一步 2=受阻 3=完成；命中=正文全等或参数为目标正文的前缀
  // （审查 C-P3 修正注释：无反向包含——长输入内嵌短目标不命中，MCP 工具文档同口径）
  bool goalUpdate(const std::string& textOrPrefix, uint8_t action,
                  const std::string& note, uint8_t* statusOut = nullptr);
  // P0-1 会话结算：一次目标工作会话结束后记账（workedN++，有写回则 progN++）。
  // focusGoal 用 progN/(workN+1) 的学习进度斜率选题，而不是永远"最老优先"。
  void goalAttempt(int i, bool progressed);
  // 目标老化（受阻/放手）留痕缓冲：dropStaleIntents 锁内拼，takeGoalAgingLog
  // 由心跳锁外取走写情景记忆（告别痕迹，不是静默消失）
  std::string takeGoalAgingLog();
  // P1-4 自定目标提案（autotelic-lite）：云端提案先入候选区，主人确认后才进目标板
  // 返回 0=已受理 1=与现有目标重复 2=已在提案区 3=提案区满
  int proposeGoal(const std::string& text, uint32_t ts);
  int proposalCount() const;
  std::string proposalAt(int i) const;
  std::string proposalsLine() const;              // 快照用（最多 3 条，短行）
  bool acceptLatestProposal(std::string* out = nullptr, uint32_t ts = 0);  // 主人确认入板
  bool dropLatestProposal(std::string* out = nullptr);   // 主人拒绝最新一条
  int clearProposals();                           // 主人清空提案区（返回清掉几条）
  int dropStaleProposals(uint32_t nowTs);         // 7 天未确认→丢弃，返回丢弃数
  int focusGoal() const;                   // 学习进度×停滞度综合最高者（魂会/表达优先级）
  int activeGoalAt(int slot, int maxSlots) const;  // 第 slot 个活跃目标的下标（-1=越界）
  int activeGoalCount() const;             // 活跃目标数（提醒轮转用）
  bool goalBrief(int i, std::string& text, std::string& lastProg, std::string& next) const;
  uint32_t focusGoalAgeMs() const;         // 最久未推进活跃目标的滞留时长（0=无目标或时钟未同步）
  // 目标表跨任务读写（心跳/协议任务/httpd）：统一走锁 + 按值返回
  std::string intent(int i) const;
  int intentCount() const;
  void onError();
  void sense(float motion, int rssi);
  void senseBody(float tempC, int rssi, uint32_t upMs, float dtMin);
  void onVision(const std::string& description);   // 相机看见：世界模型记一笔"最近所见"
  bool onCloudEmotion(const std::string& moodKey); // D 通道：云情绪回灌（白名单，返回命中）
  // onButtonPress 已删（2026-12-21 审计：零调用死接口——按钮表达通道未建）

  // ---- 信任 ----
  float trust = 0.60f;
  void trustUpdate(float dPos, float dNeg);
  // onLetdown 已删（2026-12-21 审计：全工程零调用死接口）
  float letdown = 0;

  const Needs& needs() const { return n_; }
  Mood mood() const;
  float dominance() const;
  const char* goalCn() const;
  const char* moodKey() const;
  const char* moodCn() const;
  // ---- C5 心境层（Mood→MoodBg，InkSpirit 三层情绪借鉴）----
  // 情绪（mood）是此刻瞬时值；心境（moodBg）是 7 维情绪的 EMA（时间常数
  // ~4 小时），描述"近几小时整体是什么色彩"。只在心跳任务写（tick），
  // 读经快照组装（同任务）与 MCP 侧（加锁）。重启不持久：EMA 几拍即收敛。
  std::string moodBgLine() const;   // "近几小时整体平静，略带好奇（平静55% 好奇25%）"

  // ---- C5 念头气泡（Open-LLM-VTuber "thoughts visible but not spoken"）----
  // 工作空间竞争中显著（sal≥0.35）但未赢得广播的候选留入 3 格气泡环——
  // "心里掠过但没说出口的念头"，只在面板可见，零语音打扰。
  std::string thoughtBubblesJson() const;   // ["念头1","念头2"]（json 已转义）

  std::string worldJson() const;
  std::string traitsLine() const;

  void evolveAfterChat(int userBytes);
  void saveEvolution(bool force = false);
  void reloadEvolution() { loadEvolution(); }
  // 快照恢复 evolution/goals 后必须调（审查 D-P1）：RAM 里的 gen/性格/PSI/目标板
  // 是旧值——saveEvolution 96 拍节流一到期就把恢复结果整个覆盖回去
  void restoreReload() { loadEvolution(); loadGoals(); }
  uint32_t generation() const { return gen_; }
  uint32_t cycles() const { return cycles_; }
  uint32_t chats() const { return chats_; }
  void incCycle() { cycles_++; }

  // 世界模型字段
  float motionLevel = 0;
  int rssiDb = 0;
  uint32_t lastUserMs = 0;
  float bodyTempC = 0;
  float bodyStrain = 0;
  std::string lastSeen;        // 相机最近一次"看见"（云视觉服务的描述）
  uint32_t lastSeenMs = 0;

private:
  Needs n_;
  Needs savedN_;
  float savedPl_ = 0.5f;
  uint8_t expCat_ = 0;
  uint32_t expAtMs_ = 0;
  std::string expLastTxt_;
  float openness_ = 0.5f;
  float sociability_ = 0.5f;
  float sensitivity_ = 0.5f;
  uint32_t gen_ = 0, cycles_ = 0, chats_ = 0;
  float pleasure_ = 0.5f;
  bool evoDirty_ = false;
  uint32_t lastEvoSaveCycle_ = 0;
  std::string cloudMood_;        // 最近一条云情绪（D 通道；白名单 token）
  uint32_t cloudMoodMs_ = 0;
  Goal goals_[4];
  int goalN_ = 0;
  std::string goalAgingLog_;   // 老化留痕缓冲（intentsMux_ 保护）
  mutable std::recursive_mutex intentsMux_;   // addIntent→dropIntent 等内部再入
  void loadGoals();                        // 装载 + 旧 /mem/intents.txt 一次性迁移
  void saveGoals();                        // 调用方持锁
  bool loadEvolution();

  // P1-4 目标提案（同一把 intentsMux_ 保护；独立文件 /mem/proposals.txt）
  struct Proposal { std::string text; uint32_t ts = 0; };
  Proposal props_[3];
  int propN_ = 0;
  void loadProposals();
  void saveProposals();

  // P0-4 工作空间竞争（单一写者=心跳；锁用 intentsMux_ 防 MCP 侧偶发读）
  struct WsCand { std::string kind; std::string text; float sal = 0; uint32_t born = 0; };
  static const int WS_MAX = 4;
  WsCand ws_[WS_MAX];
  int wsN_ = 0;
  std::string wsWinnerKind_;
  std::string wsWinnerText_;
  static const int WS_RING = 12;
  uint32_t wsSwitchMs_[WS_RING] = {0};
  uint8_t wsSwitchHead_ = 0;
  uint32_t wsSwitchTotal_ = 0;

  // C5 心境 EMA（7 维与 Mood 枚举对齐：Calm Happy Curious Excited Lonely Anxious Tired）
  float moodEma_[7] = {1/7.f, 1/7.f, 1/7.f, 1/7.f, 1/7.f, 1/7.f, 1/7.f};

  // C5 念头气泡环（intentsMux_ 保护；写入只在 competeWorkspace=心跳单写者）
  struct WsLoose { std::string text; uint32_t ts = 0; };
  static const int WS_LOOSE = 3;
  WsLoose wsLoose_[WS_LOOSE];
  int wsLooseN_ = 0;

  // P0-3 效价 / P2-1 预期先验
  float valence_ = 0.55f;
  float expPrior_ = 0.5f;
};

extern Cognition mind;

// 毫秒时钟（esp_timer）
uint32_t laap_millis();

}  // namespace laap
