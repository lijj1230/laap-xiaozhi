#pragma once
// ============================================================
// LAAP-lite 口令技能库（移植自 laap-esp32 laap_skills，语义 1:1）
//   Voyager 式：用户亲手教的。对它说「以后每当我说 X 你就 Y」
//   → 后台 LLM 提取 触发词|指令 → 存 /mem/skills.txt（conscious 分区）。
//   生效：注入 system prompt，由 LLM 模糊匹配触发词。
//   hits 只做热度记录（满 12 条淘汰最冷）。截断全部走 utf8_cut。
//
//   C4 自生技能闭环（2026-12-22，Level 1+2）：
//   候选区 /mem/skill_props.txt（云 LLM propose_skill 提案，≤3 条）
//     → 回放验证（云 LLM judge_skill 判 ≥ 有用 → 进主表"试用"）
//     → 试用结算（目标会话写回=证据 ev+1，空转=反证 rf+1；ev≥2 转正、
//        rf≥2 退役）→ Level 2 指标 A/B 日检自动退役。
//   状态：st=0 主人教正式 / 1 自生试用 / 2 自生转正；退役即出表（记忆留痕）。
// ============================================================
#include <string>
#include <mutex>
#include <cstdint>

namespace laap {

class LaapSkills {
public:
  std::string promptLine();                 // 注入段（空表返回空串）
  std::string text();                       // 人读文本
  // 教学落库：触发词 2~10 字、指令 ≤30 字；同触发词=替换；满 12 条淘汰 hits 最低
  bool teach(const std::string& trigger, const std::string& instruction);
  // 命中计数（主人话含触发词）；返回命中的**试用**技能触发词（空=无）——
  // 供会话结算关联（目标会话写回→试用技能证据/反证）
  std::string hit(const std::string& userText);
  void clear();

  // 快照恢复后调用：置脏下次访问重读盘（对抗审查 P2-5——loaded_ 不失效时
  // RAM 旧表会在下次 save() 时把恢复静默撤销，"后悔药"变假药）
  void invalidateCache() {
    std::lock_guard<std::mutex> g(mux_);
    loaded_ = false;
    propsLoaded_ = false;
  }

  // ---- C4 自生技能闭环 ----
  // 云 LLM 提案入候选区（≤3 条，同触发词任意处=拒）。errOut 回填拒绝原因
  //（云端拿到明确句子才会停止重复调用——add_intent 同教训）
  bool proposeSkill(const std::string& trigger, const std::string& instruction,
                    const std::string& why, std::string& errOut);
  std::string candidatesLine();             // 候选区一行式（快照/面板；空=无）
  int candidatesN();
  // 回放验证裁决：good=true 候选进主表试用态（记录 Level2 基线），false 弃。
  // 返回人读结果（含拒绝原因）；idx 越界返回空串。写入点由调用方先拍快照。
  std::string judgeCandidate(int idx, bool good, int curTotalN, int curIdleN);
  // 试用结算：good=证据 ev+1（≥2 转正），反证 rf+1（≥2 退役出表）。
  // 返回人读结果（空=无此试用技能或非试用态）；留痕由调用方落记忆。
  std::string settleByTrig(const std::string& trigger, bool good);
  // 主人/面板手动退役：自生技能直接出表（不走反证计数，主人的最终控制权）。
  // 空=无此技能；主人教技能（st=0）不归此通道，返回空由调用方提示。
  std::string retireByTrig(const std::string& trigger);
  // Level 2 指标 A/B 日检：对自生技能（born≥3 天 && hits≥3 && 有基线）判定
  // 成事率降幅≥20pt 或 refuteStreak≥2 → 自动退役。curTotal/curIdle=当前会话账。
  // 返回退役描述（空=无退役）；粗归因=退化记到 hits 最高的活跃自生技能（混杂
  // 变量局限见实现注释）。
  std::string abRetireCheck(int curTotalN, int curIdleN, int refuteStreak);

private:
  struct Skill {
    std::string trig;
    std::string instr;
    uint16_t hits = 0;
    uint8_t st = 0;         // 0=主人教 1=自生试用 2=自生转正（v1 行=0）
    uint8_t ev = 0, rf = 0; // 试用证据/反证
    uint32_t born = 0;      // 进表时刻（秒；0=旧数据未知）
    uint32_t baseTs = 0;    // Level2 基线时刻
    uint16_t baseTotal = 0, baseIdle = 0;   // 基线会话账（0=无基线）
  };
  static const int SKILLS_MAX = 12;
  Skill s_[SKILLS_MAX];
  int n_ = 0;
  bool loaded_ = false;
  // 跨任务串行：心跳（hit/teach/promptLine）与 httpd 面板（promptLine）、
  // 协议任务（可能读）并发；std::string 成员无锁并发读写=堆损坏
  std::mutex mux_;
  void ensureLoadedLocked();
  bool save();   // false=落盘失败（盘满/IO），调用方决定是否告警
  int find(const std::string& trigger) const;
  int selfActiveN() const;   // 主表内自生技能数（试用+转正）

  // ---- C4 候选区（同一把 mux_ 保护；独立文件） ----
  struct SkillProp { std::string trig, instr, why; uint32_t ts = 0; };
  static const int PROP_MAX = 3;
  SkillProp props_[PROP_MAX];
  int propN_ = 0;
  bool propsLoaded_ = false;
  void ensurePropsLoadedLocked();
  bool saveProps();
  void dropPropLocked(int i);
};

extern LaapSkills skills;

// UTF-8 字符边界截断（substring 半截汉字 = 请求体 400，LAAP 教训×2）——公共工具
std::string utf8_cut(const std::string& s, size_t maxBytes);

}  // namespace laap
