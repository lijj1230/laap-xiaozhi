#include "laap_skills.h"
#include "laap_fs.h"
#include "laap_util.h"   // sanitize_utf8（云端/盘上文本入库前清洗）
#include <esp_log.h>
#include <ctime>

static const char* TAG = "laap_skills";
static const char* SKILLS_PATH = "/mem/skills.txt";
static const char* PROPS_PATH = "/mem/skill_props.txt";
static const int SKILLS_MAX = 12;
static const int SELF_SKILL_MAX = 3;      // 主表内自生技能上限（试用+转正）

namespace laap {

LaapSkills skills;

// ---- 公共工具：UTF-8 字符边界截断（逐字节判断 UTF-8 首字节形态） ----
std::string utf8_cut(const std::string& s, size_t maxBytes) {
  if (s.length() <= maxBytes) return s;
  size_t cut = maxBytes;
  // 往回退到 UTF-8 首字节（0xxxxxxx / 11xxxxxx 是首字节，10xxxxxx 是续字节）
  while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
  return s.substr(0, cut);
}

// 行内清洗：分隔符与换行全部替换（防行式格式被字段内容击穿）
static void sanitize_row(std::string& v) {
  size_t p;
  const char* kSkeleton[] = {"「", "」", "→", "（自生", "已验证", "[自生技能]", "[自生"};   // 2026-12-23 对抗审查 P2：
  for (const char* tok : kSkeleton)   // promptLine 输出骨架 token（「」→、已验证标记、段落头）——
    while ((p = v.find(tok)) != std::string::npos) v.erase(p, strlen(tok));   // 敌对 LLM 可借字段内容伪造技能行/验证标记，入库前一并清除
  while ((p = v.find('|')) != std::string::npos) v[p] = ' ';
  while ((p = v.find('\n')) != std::string::npos) v[p] = ' ';
  while ((p = v.find('\r')) != std::string::npos) v[p] = ' ';
  while ((p = v.find('\x1F')) != std::string::npos) v[p] = ' ';
}

void LaapSkills::ensureLoadedLocked() {
  if (loaded_) return;
  loaded_ = true;
  std::string content;
  if (!fs_read(SKILLS_PATH, content)) return;
  size_t pos = 0;
  while (pos < content.size()) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string::npos) eol = content.size();
    std::string ln = content.substr(pos, eol - pos);
    pos = eol + 1;
    // trim
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.pop_back();
    size_t b1 = ln.find('|');
    if (b1 == std::string::npos || b1 == 0) continue;
    size_t b2 = ln.find('|', b1 + 1);
    std::string trig = sanitize_utf8(ln.substr(0, b1));   // 盘上历史毒字节：装载时清洗
    std::string instr = sanitize_utf8((b2 != std::string::npos) ? ln.substr(b1 + 1, b2 - b1 - 1)
                                                                : ln.substr(b1 + 1));
    // 装载同口径重截（teach 写入是 30/90B，防盘上被带外改出的超长行在 save 时
    // snprintf 截断产生 UTF-8 半字节污染——审计 2026-12-21 P2）
    // 审查 D-P2：装载也过 sanitize_row——2026-12-23 修复前落盘的旧毒行
    // （骨架 token 伪造技能行/验证标记）在 load→save 循环里永生，必须装载即清洗
    trig = utf8_cut(trig, 30);
    instr = utf8_cut(instr, 90);
    sanitize_row(trig);
    sanitize_row(instr);
    uint16_t hits = 0;
    if (b2 != std::string::npos) hits = (uint16_t)atoi(ln.substr(b2 + 1).c_str());
    if (trig.empty() || instr.empty()) continue;
    Skill s;
    s.trig = trig;
    s.instr = instr;
    s.hits = hits;
    // v2 行：trig|instr|hits|st|ev|rf|born|baseTs|baseTotal|baseIdle（v1 3 段兼容=正式主人教）
    if (b2 != std::string::npos) {
      std::string rest = ln.substr(b2 + 1);
      size_t c1 = rest.find('|');
      if (c1 != std::string::npos) {
        size_t c2 = rest.find('|', c1 + 1);
        if (c2 != std::string::npos) {
          size_t c3 = rest.find('|', c2 + 1);
          if (c3 != std::string::npos) {
            size_t c4 = rest.find('|', c3 + 1);
            if (c4 != std::string::npos) {
              size_t c5 = rest.find('|', c4 + 1);
              if (c5 != std::string::npos) {
                size_t c6 = rest.find('|', c5 + 1);
                if (c6 != std::string::npos) {
                  size_t c7 = rest.find('|', c6 + 1);
                  uint8_t st = (uint8_t)atoi(rest.substr(0, c1).c_str());
                  if (st <= 2) s.st = st;
                  s.ev = (uint8_t)atoi(rest.substr(c1 + 1, c2 - c1 - 1).c_str());
                  if (s.ev > 9) s.ev = 9;
                  s.rf = (uint8_t)atoi(rest.substr(c2 + 1, c3 - c2 - 1).c_str());
                  if (s.rf > 9) s.rf = 9;
                  s.born = (uint32_t)strtoul(rest.substr(c3 + 1, c4 - c3 - 1).c_str(), nullptr, 10);
                  s.baseTs = (uint32_t)strtoul(rest.substr(c4 + 1, c5 - c4 - 1).c_str(), nullptr, 10);
                  s.baseTotal = (uint16_t)atoi(rest.substr(c5 + 1, c6 - c5 - 1).c_str());
                  s.baseIdle = (uint16_t)atoi(rest.substr(c6 + 1, (c7 == std::string::npos ? rest.size() : c7) - c6 - 1).c_str());
                }
              }
            }
          }
        }
      }
    }
    if (n_ < SKILLS_MAX) {
      s_[n_++] = s;
    } else {
      // 满了：顶掉当前 hits 最低者，而不是静默丢行（v3.51 语义保留）
      int coldest = 0;
      for (int k = 1; k < n_; k++) if (s_[k].hits < s_[coldest].hits) coldest = k;
      if (hits > s_[coldest].hits) s_[coldest] = s;
    }
  }
}

bool LaapSkills::save() {
  // 原子写（laap_fs_write 内部 tmp+rename）：掉电不丢技能库
  std::string content;
  char row[320];
  for (int i = 0; i < n_; i++) {
    snprintf(row, sizeof(row), "%s|%s|%u|%u|%u|%u|%lu|%lu|%u|%u\n",
             s_[i].trig.c_str(), s_[i].instr.c_str(), (unsigned)s_[i].hits,
             (unsigned)s_[i].st, (unsigned)s_[i].ev, (unsigned)s_[i].rf,
             (unsigned long)s_[i].born, (unsigned long)s_[i].baseTs,
             (unsigned)s_[i].baseTotal, (unsigned)s_[i].baseIdle);
    content += row;
  }
  if (!fs_write(SKILLS_PATH, content)) {
    ESP_LOGE(TAG, "技能落盘失败");
    return false;
  }
  return true;
}

int LaapSkills::find(const std::string& trigger) const {
  for (int i = 0; i < n_; i++) if (s_[i].trig == trigger) return i;
  return -1;
}

int LaapSkills::selfActiveN() const {
  int c = 0;
  for (int i = 0; i < n_; i++) if (s_[i].st != 0) c++;
  return c;
}

bool LaapSkills::teach(const std::string& trigger, const std::string& instruction) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  std::string trig = utf8_cut(sanitize_utf8(trigger), 30);       // ≤10 字
  std::string instr = utf8_cut(sanitize_utf8(instruction), 90);  // ≤30 字
  sanitize_row(trig);
  sanitize_row(instr);
  if (trig.length() < 6 || instr.length() < 8) return false;   // 太短不成技能
  int i = find(trig);
  if (i >= 0) {
    s_[i].instr = instr;                        // 同触发词 = 重教 → 覆盖指令
    s_[i].st = 0;                               // 主人亲手重教=转正式（覆盖自生态）
    s_[i].ev = s_[i].rf = 0;
  } else {
    if (n_ >= SKILLS_MAX) {                     // 满：淘汰 hits 最低的
      int coldest = 0;
      for (int k = 1; k < n_; k++) if (s_[k].hits < s_[coldest].hits) coldest = k;
      s_[coldest] = s_[n_ - 1]; n_--;
    }
    s_[n_] = Skill();
    s_[n_].trig = trig;
    s_[n_].instr = instr;
    n_++;
  }
  // 返回真实持久化结果（2026-12-21 审计 P2：save 失败仍 true=重启即丢而云端
  // 无从感知）；调用方文案需提示 false=未落盘、勿盲目重试（盘满重试无益）
  return save();
}

std::string LaapSkills::hit(const std::string& userText) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  std::string trialHit;
  bool changed = false;
  for (int i = 0; i < n_; i++)
    if (!s_[i].trig.empty() && userText.find(s_[i].trig) != std::string::npos) {
      if (s_[i].hits < 60000) { s_[i].hits++; changed = true; }   // 饱和加法防 uint16 回绕
      if (s_[i].st == 1 && trialHit.empty()) trialHit = s_[i].trig;   // C4：试用命中供结算关联
      // 已饱和：不再为同一条反复落盘（旧实现每轮都 save=白磨 flash）
    }
  if (changed) save();
  return trialHit;
}

void LaapSkills::clear() {
  std::lock_guard<std::mutex> g(mux_);
  fs_remove(SKILLS_PATH);
  fs_remove(PROPS_PATH);
  n_ = 0;
  propN_ = 0;
  loaded_ = true;
  propsLoaded_ = true;
}

std::string LaapSkills::promptLine() {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  if (!n_) return "";
  std::string out = "[口令技能] 主人亲手教过你这些，触发词出现时必须照做：\n";
  for (int i = 0; i < n_; i++) {
    if (s_[i].st == 0) out += "说「" + s_[i].trig + "」→ " + s_[i].instr + "\n";
  }
  // 自生技能单独段（试用带标记——云端/主人都能看见这是它自己长出来的行为）
  std::string self;
  for (int i = 0; i < n_; i++) {
    if (s_[i].st == 1) self += "说「" + s_[i].trig + "」→ " + s_[i].instr + "（自生·试用中）\n";
    else if (s_[i].st == 2) self += "说「" + s_[i].trig + "」→ " + s_[i].instr + "（自生·已验证）\n";
  }
  if (!self.empty()) out += "[自生技能] 这些是你自己总结并验证过的做法，同样照做：\n" + self;
  return out;
}

std::string LaapSkills::text() {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  std::string out;
  for (int i = 0; i < n_; i++) {
    out += "说「" + s_[i].trig + "」→ " + s_[i].instr + "（命中" + std::to_string(s_[i].hits) + "次）";
    if (s_[i].st == 1) out += "[自生·试用 证据" + std::to_string(s_[i].ev) + "/反证" + std::to_string(s_[i].rf) + "]";
    else if (s_[i].st == 2) out += "[自生·已验证]";
    out += "\n";
  }
  return out;
}

// ================= C4 自生技能闭环 =================

void LaapSkills::ensurePropsLoadedLocked() {
  if (propsLoaded_) return;
  propsLoaded_ = true;
  std::string content;
  if (!fs_read(PROPS_PATH, content)) return;
  size_t pos = 0;
  while (pos < content.size() && propN_ < PROP_MAX) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string::npos) eol = content.size();
    std::string ln = content.substr(pos, eol - pos);
    pos = eol + 1;
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.pop_back();
    size_t b1 = ln.find('|');
    if (b1 == std::string::npos || b1 == 0) continue;
    size_t b2 = ln.find('|', b1 + 1);
    if (b2 == std::string::npos) continue;
    size_t b3 = ln.find('|', b2 + 1);
    if (b3 == std::string::npos) continue;
    SkillProp p;
    p.trig = utf8_cut(sanitize_utf8(ln.substr(0, b1)), 30);
    p.instr = utf8_cut(sanitize_utf8(ln.substr(b1 + 1, b2 - b1 - 1)), 90);
    p.why = utf8_cut(sanitize_utf8(ln.substr(b2 + 1, b3 - b2 - 1)), 80);
    sanitize_row(p.trig);   // 审查 D-P2：候选区装载同款清洗（与主表装载同口径）
    sanitize_row(p.instr);
    sanitize_row(p.why);
    p.ts = (uint32_t)strtoul(ln.substr(b3 + 1).c_str(), nullptr, 10);
    if (p.trig.empty() || p.instr.empty()) continue;
    props_[propN_++] = p;
  }
}

bool LaapSkills::saveProps() {
  std::string content;
  char row[240];
  for (int i = 0; i < propN_; i++) {
    snprintf(row, sizeof(row), "%s|%s|%s|%lu\n", props_[i].trig.c_str(),
             props_[i].instr.c_str(), props_[i].why.c_str(),
             (unsigned long)props_[i].ts);
    content += row;
  }
  return fs_write(PROPS_PATH, content);
}

void LaapSkills::dropPropLocked(int i) {
  if (i < 0 || i >= propN_) return;
  for (int k = i; k < propN_ - 1; k++) props_[k] = props_[k + 1];
  propN_--;
}

bool LaapSkills::proposeSkill(const std::string& trigger, const std::string& instruction,
                              const std::string& why, std::string& errOut) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  ensurePropsLoadedLocked();
  std::string trig = utf8_cut(sanitize_utf8(trigger), 30);
  std::string instr = utf8_cut(sanitize_utf8(instruction), 90);
  std::string w = utf8_cut(sanitize_utf8(why), 80);
  sanitize_row(trig);
  sanitize_row(instr);
  sanitize_row(w);
  if (trig.length() < 6 || instr.length() < 8) {
    errOut = "未受理：触发场景与做法都要写成一句能执行的话（触发词≥2字、做法≥3字），不要拆成关键词。";
    return false;
  }
  if (find(trig) >= 0) {
    errOut = "未受理：这个触发场景已有技能覆盖，不要重复提案。";
    return false;
  }
  for (int i = 0; i < propN_; i++) {
    if (props_[i].trig == trig) {
      errOut = "未受理：这条技能提案已在候选区等待验证，不要重复提交。";
      return false;
    }
  }
  if (propN_ >= PROP_MAX) {
    errOut = "未受理：候选区已满（3 条），等主人处理或验证后再提。";
    return false;
  }
  // C4 自指防护（v2 扩展）：做法不得引用任何"自改类"工具或元行为同义词——
  // 检索到被投毒内容时，防"提议更多提案"类自放大环经提案→自裁决进入常驻提示词。
  // trigger/why 同查（审计修复：原版只查 instruction 且仅两个字面量，同义表达可绕过）。
  static const char* kMetaBan[] = {"propose_skill", "judge_skill", "upload_insight",
                                   "record_insight", "teach_skill", "night_review",
                                   "提案", "提议", "建议", "总结为技能", "存为候选",
                                   "记为新技能", "沉淀为技能", nullptr};
  auto contains_banned = [&](const std::string& v) {
    for (int i = 0; kMetaBan[i]; i++)
      if (v.find(kMetaBan[i]) != std::string::npos) return true;
    return false;
  };
  if (contains_banned(instr) || contains_banned(trig) || contains_banned(w)) {
    errOut = "未受理：技能做法必须是直接可执行的动作（搜索/写回/回答方式等），"
             "不能是'提议/总结/沉淀'类元行为，也不能引用提案或自改类工具。";
    return false;
  }
  SkillProp p;
  p.trig = trig;
  p.instr = instr;
  p.why = w;
  p.ts = (uint32_t)time(nullptr);
  props_[propN_++] = p;
  bool ok = saveProps();
  if (!ok) { propN_--; errOut = "未受理：候选区落盘失败（盘满），稍后再试。"; return false; }
  ESP_LOGI(TAG, "技能提案入候选区：「%s」→ %s", trig.c_str(), instr.c_str());
  return true;
}

std::string LaapSkills::candidatesLine() {
  std::lock_guard<std::mutex> g(mux_);
  ensurePropsLoadedLocked();
  if (!propN_) return "";
  std::string out;
  for (int i = 0; i < propN_; i++) {
    out += std::to_string(i + 1) + ". 「" + props_[i].trig + "」→ " + props_[i].instr;
    if (!props_[i].why.empty()) out += "（" + props_[i].why + "）";
    out += "\n";
  }
  return out;
}

int LaapSkills::candidatesN() {
  std::lock_guard<std::mutex> g(mux_);
  ensurePropsLoadedLocked();
  return propN_;
}

std::string LaapSkills::judgeCandidate(int idx, bool good, int curTotalN, int curIdleN) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  ensurePropsLoadedLocked();
  if (idx < 1 || idx > propN_) return "";
  SkillProp p = props_[idx - 1];
  if (!good) {
    dropPropLocked(idx - 1);
    if (!saveProps()) {
      // 落盘失败：恢复内存候选（重启复活问题——审计修复）
      for (int k = propN_; k > idx - 1; k--) props_[k] = props_[k - 1];
      props_[idx - 1] = p;
      propN_++;
      return "失败（盘满，候选区落盘失败，请稍后重试）";
    }
    ESP_LOGI(TAG, "技能候选回放未通过，弃：「%s」", p.trig.c_str());
    return "弃";
  }
  if (find(p.trig) >= 0) {   // 竞态防御：主表已出现同触发词（主人恰好教了）
    dropPropLocked(idx - 1);
    saveProps();
    return "弃（主表已有同触发词）";
  }
  if (selfActiveN() >= SELF_SKILL_MAX) {
    return "拒（自生技能已满 " + std::to_string(SELF_SKILL_MAX) + " 条，先退役一条）";
  }
  // 审计修复（2026-12-23 对抗审查 P1）：这里此前有一段"先淘汰再插入"的非事务写法——
  // 它先把最冷技能顶掉（n_--），导致下方事务化分支的 n_>=SKILLS_MAX 恒假、evicted
  // 备份永不生效；save() 失败时回滚只弹出新条，被顶掉的技能静默丢失且会在下次成功
  // save 时固化。删除该段，唯一写入路径就是下方带完整回滚的事务化分支。
  Skill s;
  s.trig = p.trig;
  s.instr = p.instr;
  s.st = 1;
  s.born = (uint32_t)time(nullptr);
  s.baseTs = s.born;
  // Level2 基线：启用时刻的目标会话账（回放验证通过点=干预前基准）
  if (curTotalN >= 0 && curTotalN < 60000) s.baseTotal = (uint16_t)curTotalN;
  if (curIdleN >= 0 && curIdleN < 60000) s.baseIdle = (uint16_t)curIdleN;
  // 审计修复（原版先删候选后落盘，盘满时候选索引左移=同一 idx 重试裁到另一条）：
  // 先备份可能被淘汰的槽位 → 写入内存 → skills 落盘成功 → 再删候选 → 落盘候选区。
  // 任何一步失败都把内存恢复到调用前，候选区序号保持稳定。
  Skill evicted;
  bool hadEvicted = false;
  int evictedIdx = -1;
  if (n_ >= SKILLS_MAX) {
    // 审查 D-P2：淘汰只在自生槽（st!=0）里选——主人教的技能（st==0）有最终
    // 控制权，不得被回放通过的自生技能静默顶掉（settleByTrig/retireByTrig 同款约束）
    int coldest = -1;
    for (int k = 0; k < n_; k++) {
      if (s_[k].st == 0) continue;
      if (coldest < 0 || s_[k].hits < s_[coldest].hits) coldest = k;
    }
    if (coldest < 0) return "拒（技能库全为主人所教，自生技能无空位；请主人先退役一条）";
    evicted = s_[coldest];
    evictedIdx = coldest;
    hadEvicted = true;
    s_[coldest] = s;
  } else {
    s_[n_++] = s;
  }
  if (!save()) {
    // skills 落盘失败：回滚内存（新增则弹出；替换则恢复旧条目），候选区未动
    if (hadEvicted) s_[evictedIdx] = evicted;
    else n_--;
    return "失败（盘满，技能库落盘失败，请稍后重试；候选保留，同一序号可重试）";
  }
  dropPropLocked(idx - 1);
  if (!saveProps()) {
    // 技能已生效（skills.txt 已写成功），候选区删除失败=候选残留——无害：
    // 下次对同一 idx 的 judge 会命中"主表已有同触发词"→ 弃（安全方向）
    return "转试用（候选区清理落盘失败，下次验证会按重复自动弃掉）";
  }
  ESP_LOGI(TAG, "技能候选回放通过 → 试用：「%s」→ %s", s.trig.c_str(), s.instr.c_str());
  // 返回串带实际裁到的触发词：面板/云端可核对与自己预期的是否同一条（候选区
  // 并发删改时 idx 会漂移——审查 P2-3 的缓解），不符即重查 get_status
  return "转试用：「" + s.trig + "」→ " + s.instr;
}

std::string LaapSkills::settleByTrig(const std::string& trigger, bool good) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  int i = find(trigger);
  if (i < 0 || s_[i].st != 1) return "";
  uint8_t oldEv = s_[i].ev, oldRf = s_[i].rf;
  uint8_t oldSt = s_[i].st;
  bool retired = false;
  std::string trig, instr;
  Skill back;
  if (good) {
    if (s_[i].ev < 9) s_[i].ev++;
  } else {
    if (s_[i].rf < 9) s_[i].rf++;
  }
  if (good && s_[i].ev >= 2) {
    s_[i].st = 2;
  } else if (!good && s_[i].rf >= 2) {
    retired = true;
    trig = s_[i].trig;
    instr = s_[i].instr;
    back = s_[i];   // 整结构备份（2026-12-23 对抗审查 P1：只回填 trig/instr/st/ev/rf
                    // 会把左移时抄来的邻居技能的 hits/born/base* 留在复活槽里）
    for (int k = i; k < n_ - 1; k++) s_[k] = s_[k + 1];
    n_--;
  }
  // 审计修复：落盘失败要回滚内存并如实回报（原版忽略 save 返回值，
  // 盘满时"转正/退役"只在内存生效，重启回退=与留痕日志矛盾）
  if (!save()) {
    if (retired) {
      for (int k = n_; k > i; k--) s_[k] = s_[k - 1];
      s_[i] = back;   // 整结构一次还原（含账目字段）
      n_++;
    }
    s_[i].st = oldSt;
    s_[i].ev = oldEv;
    s_[i].rf = oldRf;
    return "失败（盘满，结算未落盘，下次会话重新结算）";
  }
  if (retired) {
    ESP_LOGI(TAG, "自生技能反证退役：「%s」", trig.c_str());
    return "退役：" + trig + " → " + instr;
  }
  if (good && s_[i].st == 2) {
    ESP_LOGI(TAG, "自生技能转正：「%s」（证据×2）", s_[i].trig.c_str());
    return "转正";
  }
  return good ? "证据+1" : "反证+1";
}

// 主人手动退役：直接出表（主人的最终控制权高于试用期计数——审计修复：
// 原版复用 settleByTrig(false) 要点两次才退役，与控制权语义矛盾）
std::string LaapSkills::retireByTrig(const std::string& trigger) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  int i = find(trigger);
  if (i < 0) return "";
  if (s_[i].st == 0) return "";   // 主人教的技能不走此通道（重教覆盖/clear）
  std::string trig = s_[i].trig, instr = s_[i].instr;
  Skill back = s_[i];   // 整结构备份（同 settleByTrig 修复：回滚不得丢 ev/rf/born/base*）
  for (int k = i; k < n_ - 1; k++) s_[k] = s_[k + 1];
  n_--;
  if (!save()) {
    for (int k = n_; k > i; k--) s_[k] = s_[k - 1];
    s_[i] = back;
    n_++;
    return "失败（盘满，退役未落盘，请稍后重试）";
  }
  ESP_LOGI(TAG, "技能手动退役：「%s」", trig.c_str());
  return "退役：" + trig + " → " + instr;
}

std::string LaapSkills::abRetireCheck(int curTotalN, int curIdleN, int refuteStreak) {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  time_t now = time(nullptr);
  if (now <= 1700000000) return "";
  // 粗归因声明：多技能并发启用时无法精确归因到单条——本检查把"自生技能在场的
  // 情况下整体成事率显著退化"记到最活跃（hits 最高）的自生技能头上并退役。
  // 保守性：退役留痕可从快照恢复；宁可错杀一条候选能力，不养病态行为。
  int victim = -1;
  for (int i = 0; i < n_; i++) {
    const Skill& s = s_[i];
    if (s.st == 0 || s.born == 0) continue;
    if ((uint32_t)now < s.born + 3UL * 86400UL) continue;      // 启用<3 天：观察期
    if (s.hits < 3) continue;                                   // 暴露不足
    bool degrade = false;
    // 审计修复：重启后 s_smTotal 从零起算，一两个空转就会把 curRate 压到 ≈0，
    // 与三天前的高基线相减轻松过 20pt 门槛 → 首次日检误杀。成事率对比要求
    // 当前样本 ≥10 会话；样本不足时只信 refuteStreak 判据
    if (s.baseTotal > 0 && curTotalN >= 10) {
      float baseRate = (float)(s.baseTotal - s.baseIdle) / (float)s.baseTotal;
      float curRate = (float)(curTotalN - curIdleN) / (float)curTotalN;
      if (baseRate - curRate >= 0.20f) degrade = true;          // 成事率降 ≥20pt
    }
    if (refuteStreak >= 2) degrade = true;                      // 教训连翻=行为依据出错
    if (degrade && (victim < 0 || s_[i].hits > s_[victim].hits)) victim = i;
  }
  if (victim < 0) return "";
  std::string trig = s_[victim].trig, instr = s_[victim].instr;
  Skill back = s_[victim];   // 整结构备份（2026-12-23 对抗审查 P2：回滚若重置 born/丢 hits，
                             // 两条日检判据（3 天观察窗+hits≥3）都被自己关死=该技能长期豁免退役）
  for (int k = victim; k < n_ - 1; k++) s_[k] = s_[k + 1];
  n_--;
  if (!save()) {
    // 落盘失败：放回（下拍日检重试），不留痕不假装退役（审计修复）
    for (int k = n_; k > victim; k--) s_[k] = s_[k - 1];
    back.st = 1;   // 退化判据同样适用于转正技能；放回按试用态继续观察
    back.rf = 2;   // 保持 rf≥2：下次日检 refuteStreak 判据仍可命中
    s_[victim] = back;
    n_++;
    return "";
  }
  ESP_LOGW(TAG, "Level2 A/B 退役自生技能：「%s」", trig.c_str());
  return "「" + trig + "」→ " + instr + "（启用期指标退化，自动退役）";
}

}  // namespace laap

