#include "laap_memory.h"
#include "laap_fs.h"
#include "laap_cognition.h"
#include "laap_skills.h"     // utf8_cut
#include "laap_util.h"
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <cmath>
#include <ctime>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <deque>

static const char* TAG = "laap_mem";

namespace laap {

MemorySystem memory;

static const char* EP_PATH = "/mem/episodes.jsonl";
static const int  EP_MAX   = 300;
static const char* REL_PATH = "/mem/relations.jsonl";
static const int  REL_MAX  = 40;
static const size_t FILE_CAP = 2 * 1024 * 1024;   // 整读上限（PSRAM；当前淘汰机制下远达不到）
[[maybe_unused]] static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---- PSRAM 输出缓冲：大文件重写结果在 PSRAM 拼装 ----
// std::string 增长要求连续内部堆；长会话后最大块仅 ~28KB，几十 KB 的文件重写
// 必然分配失败，而 -fno-exceptions 下 = abort（panic）。所有整文件重写都走这里。
struct PsBuf {
  char* p = nullptr;
  size_t cap = 0, len = 0;
  bool ok = false;
  bool alloc(size_t n) {
    p = (char*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) p = (char*)malloc(n);   // 无 PSRAM 芯片兜底
    cap = p ? n : 0;
    ok = (p != nullptr);
    return ok;
  }
  void add(const char* s, size_t n) {
    if (!ok || n == 0) return;
    if (len + n > cap) { ok = false; return; }
    memcpy(p + len, s, n);
    len += n;
  }
  void add(const std::string& s) { add(s.data(), s.size()); }
  ~PsBuf() { free(p); }
};

// 流式逐行读工具：File API 无 Arduino readStringUntil，自实现
//（向量删除后当前无调用方；二期夜间任务链接回时复用）
[[maybe_unused]] static bool read_line(FILE* f, std::string& out) {
  out.clear();
  int c;
  while ((c = fgetc(f)) != EOF && c != '\n') out += (char)c;
  return c != EOF || !out.empty();
}

// ---- 行内工具：抽 w 与时间戳 → (w, 新鲜度 0..1) ----
static void parse_wt(const std::string& l, float& w, float& fresh) {
  w = 1.0f; fresh = 0.5f;
  size_t wp = l.find("\"w\":");
  if (wp != std::string::npos) w = strtof(l.c_str() + wp + 4, nullptr);
  time_t now = time(nullptr);
  if (now <= 1700000000) return;
  size_t tp = l.find("\"t\":");
  if (tp == std::string::npos) return;
  uint32_t t = (uint32_t)strtoul(l.c_str() + tp + 4, nullptr, 10);
  if (t == 0) return;
  float ageDay = (t > (uint32_t)now) ? 0 : ((uint32_t)now - t) / 86400.0f;   // 时钟回拨=新鲜
  fresh = 1.0f / (1.0f + ageDay);
}

// P1-2 行内重要性（旧记录没有 "i" 字段=2，向后兼容）
static int parse_imp(const std::string& l) {
  size_t ip = l.find("\"i\":");
  if (ip == std::string::npos) return 2;
  int v = atoi(l.c_str() + ip + 4);
  return (v < 1 || v > 5) ? 2 : v;
}

// 目标标签（仅目标工作事件有；无标签返回空）
// 值结束扫描必须跳过 \" 转义对：目标含英文双引号时，裸 find('"') 取半截
// 还带尾随反斜杠 → gtag 打分错位（2026-12-21 审计 P2）
static size_t json_str_end(const std::string& l, size_t vs) {
  size_t ve = vs;
  while (ve < l.size()) {
    if (l[ve] == '\\') { ve += 2; continue; }
    if (l[ve] == '"') return ve;
    ve++;
  }
  return std::string::npos;
}

static std::string parse_gtag(const std::string& l) {
  size_t gp = l.find("\"g\":\"");
  if (gp == std::string::npos) return "";
  size_t vs = gp + 5, ve = json_str_end(l, vs);
  if (ve == std::string::npos || ve == vs) return "";
  return sanitize_utf8(l.substr(vs, ve - vs));
}

static std::string parse_mood(const std::string& l) {
  size_t mp = l.find("\"m\":\"");
  if (mp == std::string::npos) return "";
  size_t vs = mp + 5, ve = json_str_end(l, vs);
  if (ve == std::string::npos) return "";
  return l.substr(vs, ve - vs);
}

// ---- C4 记忆分级（Generative Agents importance + InkSpirit 事件分级借鉴）----
// 'M'ajor=永久保护（淘汰加分）/ 'N'=常规（默认，旧行无字段）/ 'X'=噪音（不召回、
// 淘汰降权）。写时由 logGoalEvent 按角色+重要性派生，整理可经 tidyOps op:grade 改。
static char parse_gr(const std::string& l) {
  // 对抗审查 P2：锚定顶层键——正文里主人说的 "gr":"X" 经转义落盘为 \"gr\":\"X\"，
  // find 会命中其转义后半 → 幻影噪音档让该条记忆被召回永久跳过。顶层键前一字符必为 { 或 ,
  size_t gp = 0;
  while ((gp = l.find("\"gr\":\"", gp)) != std::string::npos) {
    if (gp > 0 && (l[gp - 1] == '{' || l[gp - 1] == ',')) {
      char c = l[gp + 6];
      return (c == 'M' || c == 'X') ? c : 'N';
    }
    gp += 6;
  }
  return 'N';
}

// ---- C4 tombstone（Graphiti "不删除只标失效"借鉴）----
// 整理删除不再物理抹行，改插 "x1":<失效时刻>。x1 行=已失效：不进召回、不进
// 整理素材（行号口径除名）、不进工作环，但物理保留（成长史可考）——淘汰重写
// 时 score×0.4 加速自然遗忘，最终仍会被淘汰机制收走（墓碑不是永生）。
static long parse_x1(const std::string& l) {
  // 同 parse_gr：锚定顶层键（正文 "x1":123 转义后的幻影命中=静默吞记忆）
  size_t xp = 0;
  while ((xp = l.find("\"x1\":", xp)) != std::string::npos) {
    if (xp > 0 && (l[xp - 1] == '{' || l[xp - 1] == ','))
      return strtol(l.c_str() + xp + 5, nullptr, 10);
    xp += 5;
  }
  return 0;
}

// 有效行 = 非空（首尾空白/CR 已裁）且非 tombstone。行号口径的唯一定义——
// episodicNumberedTail / applyTidyOps / moodApply / onRestored 四处必须一致
static bool line_effective(std::string& l) {
  while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
  while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
  return !l.empty() && parse_x1(l) == 0;
}

// 在行首 {"t":… 后插入 "x1":<ts>,（tombstone 标记；行不变长则返回原行）
static std::string tombstone_line(const std::string& l, uint32_t ts) {
  size_t tp = l.find("\"t\":");
  if (tp == std::string::npos) return l;
  size_t comma = l.find(',', tp);
  if (comma == std::string::npos) return l;
  return l.substr(0, comma + 1) + "\"x1\":" + std::to_string(ts) + "," + l.substr(comma + 1);
}

static std::string extract_x(const std::string& line) {
  size_t xp = line.find("\"x\":\"");
  if (xp == std::string::npos) return "";
  std::string x = line.substr(xp + 5);
  size_t xe = x.rfind('"');
  if (xe == std::string::npos || xe == 0) return "";
  x = x.substr(0, xe);
  // 常见转义还原
  auto repl = [&](const std::string& a, const std::string& b) {
    size_t p;
    while ((p = x.find(a)) != std::string::npos) x.replace(p, a.size(), b);
  };
  repl("\\n", " "); repl("\\t", " "); repl("\\\"", "\"");
  return sanitize_utf8(x);
}

// ================= begin：残尾修复/计数/净化/对齐/重建工作环 =================
bool MemorySystem::begin() {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (!fs_begin()) return false;
  // fopen 不建目录：/mem 必须显式建（真机 M6 实测：缺目录时 episodes/skills/
  // rules/relations/intents 全部静默写失败，只报"盘满？"误导）
  if (!fs_mkdir("/mem")) ESP_LOGW(TAG, "/mem 目录创建失败");
  fs_append("/mem/.keep", "");   // 目录探针（失败在下述各写入处自然暴露）
  // 掉电残尾修复 + 逐行净化：整文件走 PSRAM，行内 sanitize 只占小串
  size_t sz = fs_size(EP_PATH);
  count_ = 0;
  if (sz > 0) {
    size_t len = 0;
    char* buf = fs_read_alloc(EP_PATH, FILE_CAP, len);
    if (buf != nullptr) {
      bool changed = false;
      // 无换行尾行截断（防与新记录拼成损坏行）
      if (len > 0 && buf[len - 1] != '\n') {
        size_t cut = len;
        while (cut > 0 && buf[cut - 1] != '\n') cut--;
        len = cut;
        changed = true;
        ESP_LOGW(TAG, "修复掉电残尾：截断未写完的最后一行");
      }
      PsBuf out;
      out.alloc(len + 64);
      size_t pos = 0;
      while (pos < len) {
        size_t eol = pos;
        while (eol < len && buf[eol] != '\n') eol++;
        std::string ln(buf + pos, eol - pos);
        pos = eol + 1;
        // 空行/纯空白行：跳过不计数、顺手清掉（口径与 applyTidyOps/NumberedTail
        // 的非空行一致——无条件 count_++ 会虚高、淘汰提前触发，审计 2026-12-21 P2）
        std::string trim = ln;
        while (!trim.empty() && (trim.front() == ' ' || trim.front() == '\r')) trim.erase(trim.begin());
        while (!trim.empty() && (trim.back() == ' ' || trim.back() == '\r')) trim.pop_back();
        if (trim.empty()) { changed = true; continue; }
        std::string clean = sanitize_utf8(ln);
        if (clean.size() != ln.size()) changed = true;
        out.add(clean);
        out.add("\n", 1);
        // 对抗审查 P2：计数用 line_effective 口径（非空+非墓碑）——墓碑行物理保留
        // 但不计数。此前按"非空"计数，重启后 count_ 虚高（与 onRestored 口径分叉）
        std::string eff = ln;
        if (line_effective(eff)) count_++;
      }
      if (changed) {
        if (out.ok) {
          fs_write_buf(EP_PATH, out.p, out.len);
          ESP_LOGW(TAG, "episodes 净化/修复：%uB → %uB", (unsigned)sz, (unsigned)out.len);
        } else {
          ESP_LOGE(TAG, "episodes 净化失败：PSRAM 缓冲不足，保留原文件");
        }
      }
      heap_caps_free(buf);
    }
  }
  reloadWork();
  return true;
}

// ================= append（残尾检查+清洗+写失败不计数，v3.76e 语义） =================
// 调用方持锁（logEvent）。单条落盘上限 400B：一条超长语音识别文本曾能把整文件
// 推进入不必要的大文件区间——记忆要的是要点，不是逐字稿。
void MemorySystem::appendEpisodic(const char* role, const std::string& rawText,
                                  uint8_t imp, const std::string& goal, char grade) {
  // 残尾检查：上次断电的无换行半行会让本条拼接成损坏行
  // （fs_last_char 只读末 1 字节——原全文件读每条消息 70KB+，心跳任务高频路径）
  {
    if (fs_size(EP_PATH) > 0 && fs_last_char(EP_PATH) != '\n')
      fs_append(EP_PATH, "\n");
  }
  std::string text = sanitize_utf8(utf8_cut(rawText, 400));
  if (imp < 1) imp = 1;
  if (imp > 5) imp = 5;
  if (grade != 'M' && grade != 'X') grade = 'N';
  time_t now = time(nullptr);
  uint32_t t = (now > 1700000000) ? (uint32_t)now : 0;
  std::string rec = std::string("{\"t\":") + std::to_string(t) + ",\"r\":\"" + role +
                    "\",\"w\":1.0,\"m\":\"" + mind.moodKey() + "\",\"i\":" +
                    std::to_string((unsigned)imp) + ",";
  if (grade != 'N')
    rec += std::string("\"gr\":\"") + grade + "\",";
  if (!goal.empty()) {
    std::string g = sanitize_utf8(utf8_cut(goal, 24));
    rec += "\"g\":\"" + json_escape(g) + "\",";
  }
  rec += "\"x\":\"" + json_escape(text) + "\"}\n";
  if (!fs_append(EP_PATH, rec)) {
    ESP_LOGE(TAG, "episode 写入失败（盘满？）");
    return;
  }
  count_++;
  // 晨间整理行号保护窗口（setRewriteSuspend）：素材行号 → apply 提交之间
  // 不许重写，否则行号前移=云端按旧行号删错行（审计 2026-12-21 P2）
  if (count_ > (uint32_t)EP_MAX + 50 && !rewriteSuspend_.load(std::memory_order_relaxed))
    rewriteEpisodicByScore();
}

// ================= 权重淘汰（w×0.7 + 新鲜×0.3，丢最低分） =================
void MemorySystem::rewriteEpisodicByScore() {
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return;
  struct Rec { size_t off; size_t len; float score; bool drop; };
  std::vector<Rec> recs;
  time_t nowT = time(nullptr);
  (void)nowT;
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    size_t off = pos, len = eol - pos;
    pos = eol + 1;
    if (len == 0) continue;
    std::string l(all + off, len);
    float w, fr;
    parse_wt(l, w, fr);
    float score = w * 0.7f + fr * 0.3f;
    // C4 分级保留：major 永久保护（加分）；噪音加速让位。
    // tombstone 行 ×0.4：已失效的记忆尽快被淘汰机制收走（墓碑不是永生）
    char gr = parse_gr(l);
    if (gr == 'M') score += 0.8f;
    else if (gr == 'X') score *= 0.55f;
    if (parse_x1(l) != 0) score *= 0.4f;
    recs.push_back({off, len, score, false});
  }
  if (recs.size() <= (size_t)EP_MAX) {
    // C4 审计修复：早期返回也要按有效行口径更新 count_（含墓碑的物理行数
    // 会把"已删除"的记忆算成活记忆，污染面板/整理门槛/淘汰触发）
    size_t eff = 0;
    for (auto& r : recs)
      if (parse_x1(std::string(all + r.off, r.len)) == 0) eff++;
    count_ = (uint32_t)eff;
    heap_caps_free(all);
    return;
  }
  size_t drop = recs.size() - EP_MAX;
  for (size_t d = 0; d < drop; d++) {
    size_t worst = 0;
    bool found = false;
    for (size_t i = 0; i < recs.size(); i++) {
      if (recs[i].drop) continue;
      if (!found || recs[i].score < recs[worst].score) { worst = i; found = true; }
    }
    if (!found) break;
    recs[worst].drop = true;
  }
  PsBuf out;
  out.alloc(allLen + 64);
  size_t kept = 0;
  for (auto& r : recs)
    if (!r.drop) {
      out.add(all + r.off, r.len);
      out.add("\n", 1);
      // count_ 口径=有效行（tombstone 行不算"记忆条数"）
      if (parse_x1(std::string(all + r.off, r.len)) == 0) kept++;
    }
  if (out.ok) {
    fs_write_buf(EP_PATH, out.p, out.len);
    count_ = (uint32_t)kept;
  } else {
    ESP_LOGE(TAG, "episodes 淘汰重写失败：PSRAM 缓冲不足，保留原文件");
  }
  heap_caps_free(all);
}

// ================= logEvent / recentContext / recentTurns =================
// P1-2 写时重要性：不调 LLM、不额外读盘，只看角色和事件标记（1..5）。
// 检索时 importance 与新鲜度/关键词并列加权，夜间淘汰也可按 i 提权。
// C4 精化（Generative Agents importance 借鉴）：主人话里的明确指令/提问
// 比寒暄重要——指令词=5（"记住这条"），问句=4（求答案的话要能被想起）。
static uint8_t importance_of(const char* role, const std::string& text) {
  uint8_t imp = 2;
  if (std::strcmp(role, "user") == 0) {
    imp = 3;
    static const char* kCmd[] = {"帮我", "记住", "重要", "别忘了", "一定要", "必须", nullptr};
    for (int i = 0; kCmd[i]; i++)
      if (text.find(kCmd[i]) != std::string::npos) { imp = 5; break; }
    if (imp < 5) {
      size_t n = text.size();
      if (n >= 3) {
        // 尾字符问句探测：'?'（半角）或 0xEF（"？"EF BC 9F 三字节的首字节）；
        // 语气助词与串中问号一并覆盖
        bool q = text[n - 1] == '?' || (unsigned char)text[n - 1] == 0xEF ||
                 text.find("？") != std::string::npos ||
                 text.find("吗") != std::string::npos || text.find("呢") != std::string::npos;
        if (q) imp = 4;
      }
    }
  }
  if (text.find("【黑匣子】") != std::string::npos) imp = 5;
  else if (text.find("【进化提案】") != std::string::npos) imp = 5;   // PC 侧收割目标，永不低分
  else if (text.find("【研究笔记】") != std::string::npos) imp = 4;   // C4：研究结论是核心资产，禁止噪音化（审计修复）
  else if (text.find("【技能转正】") != std::string::npos ||
           text.find("【技能退役】") != std::string::npos ||
           text.find("【技能提案】") != std::string::npos) imp = 4;   // C4：自生技能里程碑（噪音化教训继承）
  else if (text.find("【目标推进】") != std::string::npos ||
           text.find("【目标空转】") != std::string::npos ||
           text.find("【目标入板】") != std::string::npos ||
           text.find("【看见】") != std::string::npos) imp = 4;
  else if (text.find("【主人要我记住】") != std::string::npos ||
           text.find("【内省】") != std::string::npos ||
           text.find("【心声留痕】") != std::string::npos ||
           text.find("【教训转正】") != std::string::npos) imp = 3;
  return imp;
}

void MemorySystem::logEvent(const char* role, const std::string& text) {
  logGoalEvent(role, text, "");
}

void MemorySystem::logGoalEvent(const char* role, const std::string& text,
                                const std::string& goal) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string tmp = std::string(role) + ":" + sanitize_utf8(text);
  if (tmp.length() > 160) tmp = utf8_cut(tmp, 160);
  work_[workHead_] = tmp;
  workHead_ = (workHead_ + 1) % WORK_MAX;
  if (workLen_ < WORK_MAX) workLen_++;
  uint8_t imp = importance_of(role, text);
  if (!goal.empty() && imp < 3) imp = 3;   // 带目标标签的事件至少中等重要
  lastImp.store((int)imp, std::memory_order_relaxed);
  // C4 写时分级（InkSpirit 事件分级）：major=高重要（黑匣子/进化提案等 imp5）；
  // noise=低价值例行事件（魂议/意图留痕/预算这类 imp≤2 的 event——可压缩）；
  // 其余常规。对话主体（user/aris）恒常规。
  char grade = 'N';
  if (imp >= 5) grade = 'M';
  else if (std::strcmp(role, "event") == 0 && imp <= 2) grade = 'X';
  appendEpisodic(role, text, imp, goal, grade);
}

std::string MemorySystem::recentContext(int maxChars) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string out;
  out.reserve(256);
  for (int i = 0; i < workLen_ && (int)out.length() < maxChars; i++) {
    int idx = (workHead_ - 1 - i + WORK_MAX * 2) % WORK_MAX;
    out = work_[idx] + "\n" + out;
  }
  return out;
}

// recentContextExcluding / recentTurns 已删（2026-12-21 审计：零调用死接口，
// recentContext 与 episodicNumberedTail 覆盖其场景；git 历史可找回）

// ================= recallSmart（关键词通道+关系事实，资源适配度调制深度） =================
// P0-2 稀有度加权（IMPRINT-lite，2026-12 调研 arXiv 2612.30095）：查询切词
//（CJK 相邻双字 bigram + ASCII 词），对召回缓冲 memmem 实扫文档频率 df，
// 稀有词（df≤0.25）按 (1-df/0.25)² 加权进命中行总分——无嵌入/无索引/无训练。
// 召回=整句精确或任一稀有词命中；精确命中+0.45 保底（放宽召回才有稀有度区分度）。
static const char* RARE_STOP[] = {
    "the", "and", "for", "with", "that", "this", "from", "have", "are", "was",
    "will", "what", "when", "how", "why", "who", "you", "your", "not", "but"};
static constexpr size_t RARE_MAX = 64;              // 词数上限（控最坏扫描量）
static constexpr size_t RARE_SCAN_CAP = 512 * 1024; // df 实扫字节预算（常态 episodes 远小于此）

static void rare_push(std::vector<std::string>& ts, const std::string& t) {
  for (auto& e : ts) if (e == t) return;
  if (ts.size() < RARE_MAX) ts.push_back(t);
}

static void rare_terms(const std::string& q, std::vector<std::string>& ts) {
  std::vector<size_t> starts;
  collect_char_starts(q, starts);
  for (size_t i = 0; i + 1 < starts.size(); i++) {
    size_t a = starts[i], b = starts[i + 1];
    if (b - a == 6 && (unsigned char)q[a] >= 0x80 && (unsigned char)q[a + 3] >= 0x80)
      rare_push(ts, q.substr(a, 6));   // 相邻两个 CJK 字的双字 bigram
  }
  size_t i = 0;
  while (i < q.size()) {
    if (isalnum((unsigned char)q[i])) {
      size_t j = i;
      std::string w;
      while (j < q.size() && isalnum((unsigned char)q[j])) {
        w += (char)tolower((unsigned char)q[j]);
        j++;
      }
      i = j;
      if (w.size() >= 3) {
        bool stop = false;
        for (auto* s : RARE_STOP) if (w == s) { stop = true; break; }
        if (!stop) rare_push(ts, w);
      }
    } else i++;
  }
}

std::string MemorySystem::recallSmart(const std::string& query, int maxChars, bool allowNet) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  // hits 只存缓冲内偏移（不复制整行）——大文件读进 PSRAM，内部堆零整块负担
  struct Hit { size_t off; size_t len; bool exact; float score; };
  std::vector<Hit> hits;

  int effChars = maxChars;
  {
    uint32_t maxblk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    float depth = 1.0f;
    if (maxblk < 45000) depth -= 0.3f;
    if (mind.bodyStrain >= 0.30f) depth -= 0.3f;
    if (depth < 0.4f) depth = 0.4f;
    effChars = (int)(maxChars * depth);
    if (effChars < 120) effChars = 120;
  }
  // 当前焦点目标（MAGELLAN-lite 选题）：召回按目标标签加权，而不只是 intent(0)
  int fg = mind.focusGoal();
  std::string it0 = fg >= 0 ? mind.intent(fg) : mind.intent(0);
  std::string curMood = mind.moodKey();
  std::string rel = relationsFor(query, it0, 2);

  if (query.size() < 2) return rel;
  size_t allLen = 0;
  // 上限对齐 FILE_CAP（缓冲在 PSRAM）：旧 200KB 上限超限时保留的是文件**头部**=
  // 最旧记录，恰好把最新记忆截在召回可见范围之外（审计 2026-12-21 P2）
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return rel;

  // P0-2：查询切词 + 逐行 df 统计（稀有词在少量行出现→加分权重高）
  std::vector<std::string> rts;
  rare_terms(query, rts);
  std::vector<uint16_t> dfc;
  std::vector<float> rw;
  if (!rts.empty()) { dfc.assign(rts.size(), 0); rw.assign(rts.size(), 0.0f); }
  size_t lineTotal = 0;

  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    size_t off = pos;
    pos = eol + 1;
    // C4：噪音行与 tombstone 行不进召回（低价值/已失效的记忆不该被想起）
    {
      std::string trim = l;
      while (!trim.empty() && (trim.front() == ' ' || trim.front() == '\r')) trim.erase(trim.begin());
      while (!trim.empty() && (trim.back() == ' ' || trim.back() == '\r')) trim.pop_back();
      if (trim.empty() || parse_x1(trim) != 0 || parse_gr(trim) == 'X') continue;
    }
    if (!rts.empty() && !l.empty() && pos <= RARE_SCAN_CAP) {
      lineTotal++;
      for (size_t t = 0; t < rts.size(); t++)
        if (l.find(rts[t]) != std::string::npos) dfc[t]++;
    }
    // 召回门槛（审计 2026-12-21 P1）：整句精确命中，或含任一稀有词。旧门槛
    // "整句包含"下命中行必然全含稀有词（稀有词是 query 的子串），稀有度加分
    // 对所有 hits 是同一常数、排序无效；放宽后 rare-only 行才让 df 加分有区分度
    bool exact = l.find(query) != std::string::npos;
    bool rareHit = false;
    if (!exact && !rts.empty()) {
      for (size_t t = 0; t < rts.size(); t++)
        if (l.find(rts[t]) != std::string::npos) { rareHit = true; break; }
    }
    if (l.empty() || (!exact && !rareHit)) continue;
    float fw, fr;
    parse_wt(l, fw, fr);
    float wn = (fw > 3 ? 3 : fw) / 3.0f;
    float iw = (parse_imp(l) - 1) / 4.0f;   // 0..1：写时重要性（P1-2）
    float ib = bigram_mostly_in(it0, l) ? 0.10f : 0.0f;
    float mb = (curMood != "calm" && parse_mood(l) == curMood) ? 0.06f : 0.0f;
    // 目标标签命中：这条记忆属于当前焦点目标（无需 LLM 的 goal 域检索）
    std::string gt = parse_gtag(l);
    float gb = (!it0.empty() && !gt.empty() && bigram_mostly_in(gt, it0)) ? 0.10f : 0.0f;
    // recency×importance×relevance 三项加权（旧权重 0.5/0.5，新增重要性维度）
    hits.push_back({off, l.size(), exact,
                    wn * 0.35f + fr * 0.35f + iw * 0.30f + ib + mb + gb});
  }
  // P0-2：df→权重→命中行稀有度加分（行内稀词越多越靠前，钳 0..1 再乘系数）
  if (lineTotal > 0) {
    for (size_t t = 0; t < rts.size(); t++) {
      float df = (float)dfc[t] / (float)lineTotal;
      if (df > 0.0f && df <= 0.25f) { float x = 1.0f - df / 0.25f; rw[t] = x * x; }
    }
    for (auto& h : hits) {
      std::string hl(all + h.off, h.len);
      float s = 0;
      for (size_t t = 0; t < rts.size(); t++)
        if (rw[t] > 0.0f && hl.find(rts[t]) != std::string::npos) s += rw[t];
      if (s > 1.0f) s = 1.0f;
      // 精确命中+0.45 保底（优先于稀有度）；rare-only 行的 s 此时才有区分度
      h.score += (h.exact ? 0.45f : 0.0f) + s * 0.40f;
    }
  }
  if (hits.empty()) {
    heap_caps_free(all);
    return rel;
  }

  std::string out;
  for (int round = 0; round < 3 && !hits.empty(); round++) {
    size_t best = 0;
    for (size_t i = 1; i < hits.size(); i++) if (hits[i].score > hits[best].score) best = i;
    std::string line(all + hits[best].off, hits[best].len);
    std::string x = extract_x(line);
    if (!x.empty() && out.find(x) == std::string::npos &&
        !(x == query || (query.size() >= 8 && x.find(query) != std::string::npos)))
      out = out.length() ? out + "\n" + x : x;
    hits[best] = hits.back(); hits.pop_back();
    if ((int)out.length() >= effChars) break;
  }
  heap_caps_free(all);
  if (!rel.empty()) out = out.length() ? out + "\n" + rel : rel;
  return out;
}

// ================= 关系记忆 =================
static bool rel_parse(const std::string& l, std::string& k, std::string& x) {
  size_t xp = l.find("\"x\":\"");
  if (xp == std::string::npos) return false;
  x = l.substr(xp + 5);
  size_t xe = x.rfind('"');
  if (xe == std::string::npos || xe == 0) return false;
  x = x.substr(0, xe);
  size_t kp = l.find("\"k\":\"");
  if (kp != std::string::npos) {
    size_t ke = l.find('"', kp + 5);
    if (ke != std::string::npos && ke > kp + 5) k = l.substr(kp + 5, ke - kp - 5);
  }
  return true;
}

std::string MemorySystem::relationsFor(const std::string& query, const std::string& goal, int maxLines) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (maxLines < 1) maxLines = 1;
  if (maxLines > 4) maxLines = 4;
  std::string all;
  if (!fs_read(REL_PATH, all)) return "";
  std::string picked[4];
  int n = 0;
  size_t pos = 0;
  while (pos < all.size()) {
    size_t eol = all.find('\n', pos);
    if (eol == std::string::npos) eol = all.size();
    std::string l = all.substr(pos, eol - pos);
    pos = eol + 1;
    std::string k, x;
    if (!rel_parse(l, k, x)) continue;
    if (k.empty()) k = "记着";
    bool hit = (query.size() >= 6 && bigram_mostly_in(query, x)) ||
               (goal.size() >= 6 && bigram_mostly_in(goal, x));
    if (!hit) continue;
    picked[n % maxLines] = "【" + k + "】" + x;
    n++;
  }
  std::string out;
  for (int i = (n > maxLines ? n - maxLines : 0); i < n; i++) {
    if (!out.empty()) out += "\n";
    out += picked[i % maxLines];
  }
  return out;
}

int MemorySystem::relationsApply(const std::string& llmText) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string existing;
  int lines = 0;
  fs_read(REL_PATH, existing);
  for (char c : existing) if (c == '\n') lines++;
  // 残尾修复
  if (!existing.empty() && existing.back() != '\n') fs_append(REL_PATH, "\n");
  int added = 0;
  size_t start = 0;
  while (start < llmText.size()) {
    size_t e = llmText.find('\n', start);
    std::string ln = (e == std::string::npos) ? llmText.substr(start) : llmText.substr(start, e - start);
    start = (e == std::string::npos) ? llmText.size() : e + 1;
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.pop_back();
    if (ln.size() > 1 && ln[0] == '-') { ln = ln.substr(1); }
    size_t bar = ln.find('|');
    if (bar == std::string::npos || bar == 0) continue;
    std::string k = sanitize_utf8(ln.substr(0, bar));
    k = utf8_cut(k, 12);
    std::string x = sanitize_utf8(ln.substr(bar + 1));
    x = utf8_cut(x, 80);
    if (k.find("偏好") == std::string::npos && k.find("承诺") == std::string::npos && k.find("边界") == std::string::npos) continue;
    std::string xesc = json_escape(x);
    if (x.size() < 6 || existing.find(xesc) != std::string::npos) continue;
    time_t now = time(nullptr);
    std::string rec = std::string("{\"t\":") + std::to_string(now > 1700000000 ? (uint32_t)now : 0) +
                      ",\"k\":\"" + json_escape(k) + "\",\"x\":\"" + xesc + "\"}\n";
    fs_append(REL_PATH, rec);
    existing += xesc + "\n";
    lines++; added++;
  }
  if (lines > REL_MAX) {   // 封顶：保最近 REL_MAX 条
    std::string all;
    if (!fs_read(REL_PATH, all)) return added;
    std::string keep;
    int n2 = 0;
    size_t pos = 0;
    while (pos < all.size()) {
      size_t eol = all.find('\n', pos);
      if (eol == std::string::npos) eol = all.size();
      std::string l = all.substr(pos, eol - pos);
      pos = eol + 1;
      std::string k2, x2;
      if (l.empty() || !rel_parse(l, k2, x2)) continue;
      keep += l + "\n";
      if (++n2 > REL_MAX) {
        size_t first = keep.find('\n');
        keep = keep.substr(first + 1);
        n2--;
      }
    }
    fs_write(REL_PATH, keep);
  }
  return added;
}

std::string MemorySystem::relationsText() const {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string all;
  if (!fs_read(REL_PATH, all)) return "";
  std::string out;
  size_t pos = 0;
  while (pos < all.size()) {
    size_t eol = all.find('\n', pos);
    if (eol == std::string::npos) eol = all.size();
    std::string l = all.substr(pos, eol - pos);
    pos = eol + 1;
    std::string k, x;
    if (!rel_parse(l, k, x)) continue;
    if (k.empty()) k = "记着";
    if (!out.empty()) out += "\n";
    out += "【" + k + "】" + x;
  }
  return out;
}

// ================= 情绪精标注（流式重写，行数不变） =================
static bool set_line_mood(std::string& l, const std::string& mood) {
  size_t mp = l.find("\"m\":\"");
  if (mp != std::string::npos) {
    size_t vs = mp + 5, ve = l.find('"', vs);
    if (ve == std::string::npos) return false;
    l = l.substr(0, vs) + mood + l.substr(ve);
    return true;
  }
  size_t wp = l.find("\"w\":");
  if (wp == std::string::npos) return false;
  size_t comma = l.find(',', wp);
  if (comma == std::string::npos) return false;
  l = l.substr(0, comma + 1) + "\"m\":\"" + mood + "\"," + l.substr(comma + 1);
  return true;
}

int MemorySystem::moodApply(const std::string& llmText) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  static const char* kVocab[] = { "calm", "happy", "curious", "excited", "lonely", "anxious", "tired" };
  int ln[80];
  std::string mo[80];
  int nMap = 0;
  size_t start = 0;
  while (start < llmText.size() && nMap < 80) {
    size_t e = llmText.find('\n', start);
    std::string line = (e == std::string::npos) ? llmText.substr(start) : llmText.substr(start, e - start);
    start = (e == std::string::npos) ? llmText.size() : e + 1;
    while (!line.empty() && (line.front() == ' ' || line.front() == '\r')) line.erase(line.begin());
    while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.pop_back();
    if (line.size() > 1 && line[0] == '-') line = line.substr(1);
    size_t bar = line.find('|');
    if (bar == std::string::npos || bar == 0) continue;
    long no = strtol(line.substr(0, bar).c_str(), nullptr, 10);
    std::string mood = line.substr(bar + 1);
    bool okMood = false;
    for (auto k : kVocab) if (mood == k) { okMood = true; break; }
    if (no < 1 || !okMood) continue;
    ln[nMap] = (int)no; mo[nMap] = mood; nMap++;
  }
  if (!nMap) return 0;
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return 0;
  size_t nl = 0;
  for (size_t i = 0; i < allLen; i++) if (all[i] == '\n') nl++;
  // 缺 "m" 字段的行要插入 ~20B，按行长上限预留
  PsBuf out;
  out.alloc(allLen + nl * 24 + 64);
  int lineno = 0, applied = 0, kept = 0;
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    // 行号口径=有效行（line_effective，与 episodicNumberedTail/applyTidyOps 一致）
    if (!line_effective(l)) {
      std::string trim = l;
      while (!trim.empty() && (trim.front() == ' ' || trim.front() == '\r')) trim.erase(trim.begin());
      while (!trim.empty() && (trim.back() == ' ' || trim.back() == '\r')) trim.pop_back();
      if (!trim.empty()) { out.add(trim); out.add("\n", 1); }
      continue;
    }
    lineno++;
    for (int i = 0; i < nMap; i++)
      if (ln[i] == lineno && set_line_mood(l, mo[i])) applied++;
    out.add(l);
    out.add("\n", 1);
    kept++;
  }
  if (applied) {
    if (out.ok) {
      fs_write_buf(EP_PATH, out.p, out.len);
      count_ = (uint32_t)kept;
    } else {
      ESP_LOGE(TAG, "情绪标注重写失败：PSRAM 缓冲不足");
    }
  }
  heap_caps_free(all);
  return applied;
}

// ================= rememberBoost（两遍流式语义，w+0.5 上限 5） =================
void MemorySystem::rememberBoost(const std::string& fragment) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (fragment.length() < 2) return;
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return;
  if (memmem(all, allLen, fragment.data(), fragment.size()) == nullptr ||
      memmem(all, allLen, "\"w\":", 4) == nullptr) {
    heap_caps_free(all);
    return;
  }
  PsBuf out;
  // w 文本可能变长（"1.0"→"1.50"），命中多行时按行预留余量
  size_t nl = 0;
  for (size_t i = 0; i < allLen; i++) if (all[i] == '\n') nl++;
  out.alloc(allLen + nl * 4 + 64);
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
    while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
    if (l.empty()) continue;
    if (l.find(fragment) != std::string::npos) {
      size_t wp = l.find("\"w\":");
      if (wp != std::string::npos) {
        float w = strtof(l.c_str() + wp + 4, nullptr) + 0.5f;
        if (w > 5) w = 5;
        size_t comma = l.find(',', wp);
        if (comma != std::string::npos)
          l = l.substr(0, wp + 4) + std::to_string(w).substr(0, 4) + l.substr(comma);
      }
    }
    out.add(l);
    out.add("\n", 1);
  }
  if (out.ok) fs_write_buf(EP_PATH, out.p, out.len);
  else ESP_LOGE(TAG, "记忆强化重写失败：PSRAM 缓冲不足");
  heap_caps_free(all);
}

// ================= semantic / episodicTail =================
std::string MemorySystem::semantic() const {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string s;
  fs_read("/mem/semantic.txt", s);
  s = sanitize_utf8(s);
  if (s.length() > 400) s = utf8_cut(s, 400);
  return s;
}

void MemorySystem::setSemantic(const std::string& s) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  fs_write("/mem/semantic.txt", utf8_cut(sanitize_utf8(s), 400));
}

// episodicTail 已删（2026-12-21 审计：零调用死符号，被 episodicNumberedTail 取代；
// 且其把残尾半截行直接拼进 "[...]" 会产出非法 JSON）

std::string MemorySystem::episodicNumberedTail(int n, size_t maxBytes, bool includeTombstones) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (n < 1) return "";
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return "";
  // 号码口径 = 有效行（line_effective：非空裁剪 + 非 tombstone）。tombstone 行
  // 已失效退场：不占行号（云端/面板看不见已删除的记忆，行号也不因此跳号）。
  // applyTidyOps/moodApply/onRestored 与此同口径（2026-12-22 C4 改版）。
  // includeTombstones=true（星图通道）：墓碑行额外输出、行号 0，前端画虚影
  int total = 0;
  {
    size_t p2 = 0;
    while (p2 < allLen) {
      size_t e2 = p2;
      while (e2 < allLen && all[e2] != '\n') e2++;
      std::string l2(all + p2, e2 - p2);
      if (line_effective(l2)) total++;
      p2 = e2 + 1;
    }
  }
  int startNo = total - n + 1;
  if (startNo < 1) startNo = 1;
  std::deque<std::string> tail;
  size_t bytes = 0;
  int lineno = 0;
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    if (!line_effective(l)) {
      if (includeTombstones) {   // 星图：墓碑行以行号 0 输出（画虚影用）
        std::string row = "0. " + l;
        bytes += row.size() + 1;
        tail.push_back(std::move(row));
        while (bytes > maxBytes && tail.size() > 1) {
          bytes -= tail.front().size() + 1;
          tail.pop_front();
        }
      }
      continue;
    }
    lineno++;
    if (lineno < startNo) continue;
    std::string row = std::to_string(lineno) + ". " + l;
    bytes += row.size() + 1;
    tail.push_back(std::move(row));
    // 超预算丢最旧行：调用方（面板/晨间整理）要的是最近记忆，不是整本账
    while (bytes > maxBytes && tail.size() > 1) {
      bytes -= tail.front().size() + 1;
      tail.pop_front();
    }
  }
  heap_caps_free(all);
  std::string out;
  out.reserve(bytes);
  for (auto& row : tail) { out += row; out += '\n'; }
  if (out.size() > maxBytes) out = utf8_cut(out, maxBytes);
  return out;
}

// ================= applyTidyOps（有效行口径；C4 改版：del=tombstone + op:grade） =================
// C4（Graphiti 借鉴）：删除不再物理抹行——插 "x1":<ts> 墓碑后保留在文件里
//（召回/素材/工作环除名，淘汰时 ×0.4 加速遗忘）。派生删除同墓碑化。
// 新增 op:grade：[{"n":行号,"op":"grade","g":"M|N|X"}] 让云 LLM 整理时升级/
// 降级记忆的保留档（major 保护 / noise 加速让位）。
static bool set_line_gr(std::string& l, char g) {
  size_t gp = l.find("\"gr\":\"");
  if (gp != std::string::npos) {
    l[gp + 6] = g;
    return true;
  }
  size_t ip = l.find("\"i\":");
  if (ip == std::string::npos) return false;
  size_t comma = l.find(',', ip);
  if (comma == std::string::npos) return false;
  l = l.substr(0, comma + 1) + "\"gr\":\"" + std::string(1, g) + "\"," + l.substr(comma + 1);
  return true;
}

void MemorySystem::applyTidyOps(const std::string& opsJson) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return;
  // 第一遍：号码口径 = 有效行（line_effective 与 episodicNumberedTail 一致）
  int total = 0;
  {
    size_t pos = 0;
    while (pos < allLen) {
      size_t eol = pos;
      while (eol < allLen && all[eol] != '\n') eol++;
      std::string l(all + pos, eol - pos);
      pos = eol + 1;
      if (line_effective(l)) total++;
    }
  }
  if (!total) { heap_caps_free(all); return; }
  std::vector<char> del(total, 0);
  std::vector<char> grTo(total, 0);   // 0=不改，否则 'M'/'N'/'X'
  int cnt = 0, gcnt = 0;
  size_t pos = 0;
  while (cnt + gcnt < 12) {
    size_t np = opsJson.find("\"n\":", pos);
    if (np == std::string::npos) break;
    size_t ob = opsJson.find('}', np);
    std::string chunk = opsJson.substr(np, (ob == std::string::npos ? opsJson.size() : ob) - np);
    pos = (ob == std::string::npos) ? opsJson.size() : ob + 1;
    std::string numStr;
    for (size_t k = 4; k < chunk.size(); k++) {
      char c = chunk[k];
      if (c == ',' || c == '}') break;
      if (c >= '0' && c <= '9') numStr += c;
    }
    if (numStr.empty()) continue;
    long n = strtol(numStr.c_str(), nullptr, 10);
    if (n < 1 || n > total) continue;
    // op:del——精确匹配（旧 "del" 模糊匹配会被 "del":false 等注释性字样误触发）
    if (chunk.find("\"op\":\"del\"") != std::string::npos) {
      if (!del[n - 1]) { del[n - 1] = 1; cnt++; }
      continue;
    }
    // op:grade——{"n":x,"op":"grade","g":"M|N|X"}
    if (chunk.find("\"op\":\"grade\"") != std::string::npos) {
      size_t gp = chunk.find("\"g\":\"");
      char gc = (gp != std::string::npos) ? chunk[gp + 5] : 0;
      if (gc != 'M' && gc != 'N' && gc != 'X') continue;
      if (!grTo[n - 1]) { grTo[n - 1] = gc; gcnt++; }
    }
  }
  if (!cnt && !gcnt) {
    ESP_LOGI(TAG, "整理：模型无可整理项");
    heap_caps_free(all);
    return;
  }

  // P1-4 溯源（LangState/Uproot-lite）：被删行的正文与目标标签。主事实失效后，
  // 同目标下几乎是它复述的行（双向 bigram 覆盖≥0.5）一并墓碑化——防"孤儿复述"
  // 继续传播已删除的说法（2612.14093 破坏性覆盖悬崖：删除必须保守）
  struct DelSeed { std::string x, g; };
  std::vector<DelSeed> seeds;
  {
    int ln = 0;
    size_t p2 = 0;
    while (p2 < allLen) {
      size_t e2 = p2;
      while (e2 < allLen && all[e2] != '\n') e2++;
      std::string l(all + p2, e2 - p2);
      p2 = e2 + 1;
      if (!line_effective(l)) continue;
      ln++;
      if (ln <= total && del[ln - 1]) {
        DelSeed s;
        s.x = utf8_cut(extract_x(l), 80);
        s.g = parse_gtag(l);
        if (!s.x.empty()) seeds.push_back(std::move(s));
      }
    }
  }

  size_t nl = 0;
  for (size_t i = 0; i < allLen; i++) if (all[i] == '\n') nl++;
  PsBuf out;
  out.alloc(allLen + nl * 24 + 64);   // tombstone/grade 行内插字段的余量
  uint32_t xts = (time(nullptr) > 1700000000) ? (uint32_t)time(nullptr) : 1;
  int lineno = 0, tmb = 0, graded = 0, keptEff = 0, keptAll = 0;
  pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    if (!line_effective(l)) {   // 空行清掉；已有墓碑的行原样保留
      std::string trim = l;
      while (!trim.empty() && (trim.front() == ' ' || trim.front() == '\r')) trim.erase(trim.begin());
      while (!trim.empty() && (trim.back() == ' ' || trim.back() == '\r')) trim.pop_back();
      if (!trim.empty()) { out.add(trim); out.add("\n", 1); keptAll++; }
      continue;
    }
    lineno++;
    bool stone = false;
    if (lineno <= total && del[lineno - 1]) {
      stone = true;   // 显式删除 → 墓碑化（物理保留）
    } else if (!seeds.empty()) {
      // 派生墓碑：与某条被删行同源（g 标签相同）且正文高度重叠
      std::string gx = parse_gtag(l);
      if (!gx.empty()) {
        std::string lx = utf8_cut(extract_x(l), 80);
        if (!lx.empty()) {
          for (auto& sd : seeds) {
            if (sd.g.empty() || sd.g != gx) continue;
            float cov = (bigram_coverage(sd.x, lx) + bigram_coverage(lx, sd.x)) * 0.5f;
            if (cov >= 0.5f) { stone = true; break; }
          }
        }
      }
    }
    if (stone) {
      std::string st = tombstone_line(l, xts);
      if (st == l) {
        // 行缺 "t": 键无法插入墓碑（审查 B-P3）：若仍计删除，这条记忆下次
        // 还会被判有效——"删了却复活"。保留原文、不进墓碑统计，记警告暴露格式损坏
        ESP_LOGW(TAG, "行 %d 墓碑化失败（缺 \"t\": 键），按保留处理", lineno);
        out.add(l);
        out.add("\n", 1);
        keptAll++;
        keptEff++;
        continue;
      }
      out.add(st);
      out.add("\n", 1);
      keptAll++;
      tmb++;
      continue;
    }
    if (lineno <= total && grTo[lineno - 1] && set_line_gr(l, grTo[lineno - 1])) graded++;
    out.add(l);
    out.add("\n", 1);
    keptAll++;
    keptEff++;
  }
  heap_caps_free(all);
  if (out.ok) {
    fs_write_buf(EP_PATH, out.p, out.len);
    count_ = (uint32_t)keptEff;
    ESP_LOGI(TAG, "整理完成：墓碑 %d 条（本轮显式删 %d），改档 %d，有效剩 %d 条",
             tmb, cnt, graded, keptEff);
    // C4 审计修复：墓碑行的清理依赖淘汰重写，而原触发条件只看有效行数——
    // 低活跃期（有效行 < EP_MAX）墓碑会无限积压占盘。物理行数超限时立即重写，
    // 墓碑（score×0.4）会被优先收走
    if (keptAll > EP_MAX + 50) {
      ESP_LOGI(TAG, "物理行数 %d 超限（含墓碑），触发淘汰重写", keptAll);
      rewriteEpisodicByScore();
    }
    // C4 审计修复：墓碑化后同步工作环——RAM 里的最近 40 条若还留着已删除的
    // 原文，任何工作环消费者（recentContext/未来路径）会把"已删除"记忆继续
    // 喂给云端，直到重启才消失
    reloadWork();
  } else {
    // 失败不再打成功账（审计 P2）：写入失败本轮变更未生效，只报警告不给统计
    ESP_LOGW(TAG, "晨间整理写入失败（盘满/内存），本轮未生效");
  }
}

// ================= noveltyOf（关键词基线：片段与已有记忆的字面重复度越低越新颖） =================
float MemorySystem::noveltyOf(const std::string& text) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (text.size() < 4) return -1;   // 无法评估
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return 0.5f;   // 没有记忆=全新世界
  float cov = bigram_coverage(utf8_cut(text, 60), all, allLen);
  heap_caps_free(all);
  float novelty = 1.0f - cov;
  if (novelty < 0) novelty = 0;
  return novelty;
}


// MemorySystem::clearAll 已删（2026-12-21 审计：零调用死接口——批量清空走
// 删除 conscious 分区文件后重启即可；防误触把自我一键清零）

void MemorySystem::onRestored() {
  std::lock_guard<std::recursive_mutex> g(mux_);
  reloadWork();
  count_ = 0;
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all != nullptr) {
    // 与 episodicNumberedTail/applyTidyOps/moodApply 同口径：有效行
    //（line_effective=非空裁剪 + 非 tombstone）计数
    size_t p = 0;
    while (p < allLen) {
      size_t e = p;
      while (e < allLen && all[e] != '\n') e++;
      std::string l(all + p, e - p);
      p = e + 1;
      if (line_effective(l)) count_++;
    }
    heap_caps_free(all);
  }
}

uint32_t MemorySystem::count() const {
  std::lock_guard<std::recursive_mutex> g(mux_);
  return count_;
}

void MemorySystem::reloadWork() {
  std::lock_guard<std::recursive_mutex> g(mux_);
  workLen_ = 0; workHead_ = 0;
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return;
  std::deque<std::string> tail;
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    if (!line_effective(l)) continue;   // 墓碑行不回工作环（已失效的记忆不再被"想起"）
    if (l.find("\"r\":\"") == std::string::npos || l.find("\"x\":\"") == std::string::npos) continue;
    tail.push_back(std::move(l));
    if ((int)tail.size() > WORK_MAX) tail.pop_front();
  }
  heap_caps_free(all);
  for (auto& l : tail) {
    size_t rp = l.find("\"r\":\"");
    std::string role = l.substr(rp + 5, l.find('"', rp + 5) - (rp + 5));
    std::string x = extract_x(l);
    std::string entry = role + ":" + x;
    if (entry.length() > 160) entry = utf8_cut(entry, 160);
    work_[workHead_] = entry;
    workHead_ = (workHead_ + 1) % WORK_MAX;
    if (workLen_ < WORK_MAX) workLen_++;
  }
}

}  // namespace laap
