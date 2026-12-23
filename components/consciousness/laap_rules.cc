#include "laap_rules.h"
#include "laap_fs.h"
#include "laap_skills.h"   // utf8_cut
#include "laap_util.h"     // bigram_coverage（合并语义的相似判定）
#include <esp_log.h>

static const char* TAG = "laap_rules";
static const char* RULES_PATH = "/mem/rules.txt";
static const int RULES_MAX = 6;
// 2026-12-19：90→160B。旧 90B（≈30 汉字）会把"收到心声或魂会指令时必须先查状态
// 领取任务再行动"这类复合规则截尾——语义丢了模型就照做一半。160B≈53 汉字够一句
// 完整复合规则；总预算 6×160=960B，快照/提示词注入可控。
static const size_t RULE_BYTES = 160;

namespace laap {

LaapRules rules;   // 全局实例（头文件 extern 声明；M5 心跳注入系统提示词首次使用）

void LaapRules::ensureLoadedLocked() {
  if (loaded_) return;
  loaded_ = true;
  fs_read(RULES_PATH, cache_);
  cache_ = sanitize_utf8(cache_);   // 盘上历史毒字节：装载时清洗（进 JSON 前必须合法 UTF-8）
  while (!cache_.empty() && (cache_.back() == '\n' || cache_.back() == '\r' || cache_.back() == ' ')) cache_.pop_back();
}

std::string LaapRules::text() {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  return cache_;
}

int LaapRules::count() {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  if (cache_.empty()) return 0;
  int n = 1;
  for (char c : cache_) if (c == '\n') n++;
  return n;
}

std::string LaapRules::promptLine() {
  std::lock_guard<std::mutex> g(mux_);
  ensureLoadedLocked();
  if (cache_.empty()) return "";
  std::string s = cache_;
  std::string out;
  size_t start = 0;
  while (start < s.size()) {                       // 每行带列表符
    size_t nl = s.find('\n', start);
    if (nl == std::string::npos) nl = s.size();
    out += "- " + s.substr(start, nl - start) + "\n";
    start = nl + 1;
  }
  return "[行为规则（自我进化沉淀，必须遵守）]\n" + out;
}

bool LaapRules::apply(const std::string& llmOutput) {
  std::lock_guard<std::mutex> g(mux_);            // 跨任务串行（apply 后紧跟 text() 读，同锁分次取）
  // ===== 合并语义（2026-10-11 数据事故修复）=====
  // 旧语义=整表替换：云端一次"部分提交"（用户说'不要重复说'→只提交那一条）就把
  // 6 条规则清成 1 条（实测发生并被用户发现）。现改为逐行合并——完全相同的跳过、
  // 相似的（bigram 双向覆盖 ≥0.16）就地更新、全新且有余位则追加、满 6 条则写入
  // 最相近的一条。**保证：任何提交都不会删除本次未涉及的规则，绝不清空。**
  std::string picked[RULES_MAX];
  int n = 0;
  size_t start = 0;
  while (start < llmOutput.size() && n < RULES_MAX) {
    size_t nl = llmOutput.find('\n', start);
    std::string ln = (nl == std::string::npos) ? llmOutput.substr(start) : llmOutput.substr(start, nl - start);
    start = (nl == std::string::npos) ? llmOutput.size() : nl + 1;
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r' || ln.front() == '\t')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r' || ln.back() == '\t')) ln.pop_back();
    if (ln.empty()) continue;
    if (ln[0] == '-' || ln[0] == '*') { ln.erase(ln.begin()); }
    else if (ln.rfind("•", 0) == 0) { ln = ln.substr(strlen("•")); }
    else if (ln[0] >= '0' && ln[0] <= '9') {
      // 数字必须紧跟 ". / 、 )" 才算序号（"12点睡觉"不被啃成"点睡觉"）
      size_t d = 0;
      while (d < ln.size() && ln[d] >= '0' && ln[d] <= '9') d++;
      if (d > 0 && d < ln.size() && d <= 3 &&
          (ln[d] == '.' || ln[d] == (char)0xE3 /*、*/ || ln[d] == ')')) {
        // 顿号'、'=3 字节（E3 80 81）：只剥首字节会剩孤立续字节开头的半截字符
        ln = ln.substr(d + ((unsigned char)ln[d] == 0xE3 ? 3 : 1));
      }
    }
    else if ((unsigned char)ln[0] == 0xE2 && ln.size() > 3) { ln = ln.substr(3); }   // ① 等 U+2000-2FFF 3B 起
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r' || ln.front() == '\t')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r' || ln.back() == '\t')) ln.pop_back();
    if (ln.length() < 8 || ln.length() > 160) continue;
    if (ln.rfind("规则", 0) == 0 || ln.rfind("输出", 0) == 0 || ln.rfind("以下", 0) == 0 || ln.rfind("好的", 0) == 0) continue;
    picked[n++] = utf8_cut(sanitize_utf8(ln), RULE_BYTES);
  }
  if (!n) return false;
  ensureLoadedLocked();
  // 现有规则切槽
  std::string slots[RULES_MAX];
  int sc = 0;
  {
    size_t pos = 0;
    while (sc < RULES_MAX && pos <= cache_.size() && !cache_.empty()) {
      size_t nl = cache_.find('\n', pos);
      std::string l = (nl == std::string::npos) ? cache_.substr(pos) : cache_.substr(pos, nl - pos);
      if (!l.empty()) slots[sc++] = l;
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
  }
  bool changed = false;
  for (int i = 0; i < n; i++) {
    const std::string& line = picked[i];
    int best = -1;
    float bestSim = -1;
    bool exact = false;
    for (int j = 0; j < sc; j++) {
      if (slots[j] == line) { exact = true; break; }
      float c1 = bigram_coverage(slots[j], line);
      float c2 = bigram_coverage(line, slots[j]);
      float m = c1 < c2 ? c1 : c2;   // 双向取 min 作相似度（审查 D-P3）
      if (m > bestSim) { bestSim = m; best = j; }
    }
    if (exact) continue;                                    // 已有同款：跳过
    // 审查 D-P3：相似判定改双向都 ≥0.16 且只在满表时才允许就地替换——单向 max
    // 会把"开会时不要发消息"与"睡觉时不要发消息"判成同一条（共享 bigram 达标），
    // 未满表时本可追加却撞掉旧规则（隐性丢数据）
    bool similar = best >= 0 && bestSim >= 0.16f;
    if (similar && sc >= RULES_MAX) {                       // 相似且无空位：就地更新
      if (slots[best] != line) { slots[best] = line; changed = true; }
    } else if (sc < RULES_MAX) {                            // 全新（或空位够）：追加
      slots[sc++] = line;
      changed = true;
    } else if (best >= 0 && slots[best] != line) {          // 满：写最相近的一条（不删不扩）
      slots[best] = line;
      changed = true;
    }
  }
  if (!changed) return false;
  std::string merged;
  for (int j = 0; j < sc; j++) { if (j) merged += '\n'; merged += slots[j]; }
  if (merged == cache_) return false;                       // 无变化不写盘（省磨损）
  if (!fs_write(RULES_PATH, merged)) { ESP_LOGE(TAG, "规则落盘失败"); return false; }
  cache_ = merged;
  return true;
}

void LaapRules::clear() {
  std::lock_guard<std::mutex> g(mux_);
  fs_remove(RULES_PATH);
  cache_.clear();
}

}  // namespace laap
