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
static std::string parse_gtag(const std::string& l) {
  size_t gp = l.find("\"g\":\"");
  if (gp == std::string::npos) return "";
  size_t vs = gp + 5, ve = l.find('"', vs);
  if (ve == std::string::npos || ve == vs) return "";
  return sanitize_utf8(l.substr(vs, ve - vs));
}

static std::string parse_mood(const std::string& l) {
  size_t mp = l.find("\"m\":\"");
  if (mp == std::string::npos) return "";
  size_t vs = mp + 5, ve = l.find('"', vs);
  if (ve == std::string::npos) return "";
  return l.substr(vs, ve - vs);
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
        std::string clean = sanitize_utf8(ln);
        if (clean.size() != ln.size()) changed = true;
        out.add(clean);
        out.add("\n", 1);
        count_++;
        pos = eol + 1;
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
                                  uint8_t imp, const std::string& goal) {
  // 残尾检查：上次断电的无换行半行会让本条拼接成损坏行
  // （fs_last_char 只读末 1 字节——原全文件读每条消息 70KB+，心跳任务高频路径）
  {
    if (fs_size(EP_PATH) > 0 && fs_last_char(EP_PATH) != '\n')
      fs_append(EP_PATH, "\n");
  }
  std::string text = sanitize_utf8(utf8_cut(rawText, 400));
  if (imp < 1) imp = 1;
  if (imp > 5) imp = 5;
  time_t now = time(nullptr);
  uint32_t t = (now > 1700000000) ? (uint32_t)now : 0;
  std::string rec = std::string("{\"t\":") + std::to_string(t) + ",\"r\":\"" + role +
                    "\",\"w\":1.0,\"m\":\"" + mind.moodKey() + "\",\"i\":" +
                    std::to_string((unsigned)imp) + ",";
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
  if (count_ > (uint32_t)EP_MAX + 50) rewriteEpisodicByScore();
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
    float w, fr;
    parse_wt(std::string(all + off, len), w, fr);
    recs.push_back({off, len, w * 0.7f + fr * 0.3f, false});
  }
  if (recs.size() <= (size_t)EP_MAX) { count_ = (uint32_t)recs.size(); heap_caps_free(all); return; }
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
    if (!r.drop) { out.add(all + r.off, r.len); out.add("\n", 1); kept++; }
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
static uint8_t importance_of(const char* role, const std::string& text) {
  uint8_t imp = 2;
  if (std::strcmp(role, "user") == 0) imp = 3;
  if (text.find("【黑匣子】") != std::string::npos) imp = 5;
  else if (text.find("【进化提案】") != std::string::npos) imp = 5;   // PC 侧收割目标，永不低分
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
  appendEpisodic(role, text, imp, goal);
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

std::string MemorySystem::recentContextExcluding(int maxChars, const std::string& exclude) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  std::string out;
  for (int i = 0; i < workLen_ && (int)out.length() < maxChars; i++) {
    int idx = (workHead_ - 1 - i + WORK_MAX * 2) % WORK_MAX;
    if (!exclude.empty() && work_[idx].find(exclude) != std::string::npos) continue;
    out = work_[idx] + "\n" + out;
  }
  return out;
}

int MemorySystem::recentTurns(std::string* out, uint8_t* roles, int max) const {
  std::lock_guard<std::recursive_mutex> g(mux_);
  int n = 0;
  for (int i = workLen_ - 1; i >= 0 && n < max; i--) {
    int idx = (workHead_ - 1 - i + WORK_MAX * 2) % WORK_MAX;
    const std::string& e = work_[idx];
    bool isUser = e.rfind("user:", 0) == 0;
    bool isAris = e.rfind("aris:", 0) == 0;
    if (!isUser && !isAris) continue;
    out[n] = e.substr(e.find(':') + 1);
    if (out[n].length() > 160) out[n] = utf8_cut(out[n], 160);
    if (roles) roles[n] = isAris ? 1 : 0;
    n++;
  }
  for (int a = 0, b = n - 1; a < b; a++, b--) {   // 翻转为远→近（对话时序）
    std::swap(out[a], out[b]);
    if (roles) std::swap(roles[a], roles[b]);
  }
  return n;
}

// ================= recallSmart（关键词通道+关系事实，资源适配度调制深度） =================
std::string MemorySystem::recallSmart(const std::string& query, int maxChars, bool allowNet) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  // hits 只存缓冲内偏移（不复制整行）——大文件读进 PSRAM，内部堆零整块负担
  struct Hit { size_t off; size_t len; float score; };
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
  char* all = fs_read_alloc(EP_PATH, 200 * 1024, allLen);
  if (all == nullptr) return rel;

  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    size_t off = pos;
    pos = eol + 1;
    if (l.empty() || l.find(query) == std::string::npos) continue;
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
    hits.push_back({off, l.size(),
                    wn * 0.35f + fr * 0.35f + iw * 0.30f + ib + mb + gb});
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
    while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
    while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
    if (l.empty()) continue;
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

std::string MemorySystem::episodicTail(int n) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return "[]";
  std::deque<std::string> lines;   // 只保留末尾 n 行（整文件大串会撑爆内部堆）
  size_t bytes = 0;
  size_t pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    if (!l.empty()) {
      std::string clean = sanitize_utf8(l);
      bytes += clean.size() + 1;
      lines.push_back(std::move(clean));
      while ((int)lines.size() > n || bytes > 16000) {
        bytes -= lines.front().size() + 1;
        lines.pop_front();
      }
    }
  }
  heap_caps_free(all);
  std::string out = "[";
  bool first = true;
  for (auto& l : lines) {
    if (!first) out += ",";
    out += l;
    first = false;
  }
  return out + "]";
}

std::string MemorySystem::episodicNumberedTail(int n, size_t maxBytes) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  if (n < 1) return "";
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return "";
  int total = 0;
  for (size_t i = 0; i < allLen; i++) if (all[i] == '\n') total++;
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
    while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
    while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
    if (l.empty()) continue;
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

// ================= applyTidyOps（非空行口径；emb 同步压缩或作废） =================
void MemorySystem::applyTidyOps(const std::string& opsJson) {
  std::lock_guard<std::recursive_mutex> g(mux_);
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all == nullptr) return;
  // 第一遍：号码口径 = 非空行（前后空白/CR 已裁）——必须与 episodicNumberedTail 一致
  int total = 0;
  {
    size_t pos = 0;
    while (pos < allLen) {
      size_t eol = pos;
      while (eol < allLen && all[eol] != '\n') eol++;
      std::string l(all + pos, eol - pos);
      pos = eol + 1;
      while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
      while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
      if (!l.empty()) total++;
    }
  }
  if (!total) { heap_caps_free(all); return; }
  std::vector<char> del(total, 0);
  int cnt = 0;
  size_t pos = 0;
  while (cnt < 12) {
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
    if (n < 1 || n > total || chunk.find("\"del\"") == std::string::npos) continue;
    if (!del[n - 1]) { del[n - 1] = 1; cnt++; }
  }
  if (!cnt) {
    ESP_LOGI(TAG, "整理：模型无可整理项");
    heap_caps_free(all);
    return;
  }

  PsBuf out;
  out.alloc(allLen + 64);
  int lineno = 0, kept = 0;
  pos = 0;
  while (pos < allLen) {
    size_t eol = pos;
    while (eol < allLen && all[eol] != '\n') eol++;
    std::string l(all + pos, eol - pos);
    pos = eol + 1;
    // 与第一遍同一裁剪口径（旧实现这里不裁，CRLF/纯空白行会让行号整体错位→删错记忆）
    while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
    while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
    if (l.empty()) continue;
    lineno++;
    if (lineno <= total && del[lineno - 1]) continue;
    out.add(l);
    out.add("\n", 1);
    kept++;
  }
  if (out.ok) {
    fs_write_buf(EP_PATH, out.p, out.len);
    count_ = (uint32_t)kept;
  } else {
    ESP_LOGE(TAG, "整理重写失败：PSRAM 缓冲不足");
  }
  heap_caps_free(all);

  ESP_LOGI(TAG, "整理完成：删 %d 条，剩 %d 条", cnt, kept);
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


void MemorySystem::clearAll() {
  std::lock_guard<std::recursive_mutex> g(mux_);
  fs_remove(EP_PATH);
  fs_remove("/mem/semantic.txt");
  fs_remove(REL_PATH);
  fs_remove("/mem/intents.txt");
  fs_remove("/mem/proposals.txt");
  fs_remove("/mem/feedback.jsonl");
  count_ = 0; workLen_ = 0; workHead_ = 0;
}

void MemorySystem::onRestored() {
  std::lock_guard<std::recursive_mutex> g(mux_);
  reloadWork();
  count_ = 0;
  size_t allLen = 0;
  char* all = fs_read_alloc(EP_PATH, FILE_CAP, allLen);
  if (all != nullptr) {
    for (size_t i = 0; i < allLen; i++) if (all[i] == '\n') count_++;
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
    while (!l.empty() && (l.front() == ' ' || l.front() == '\r')) l.erase(l.begin());
    while (!l.empty() && (l.back() == ' ' || l.back() == '\r')) l.pop_back();
    if (l.empty()) continue;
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
