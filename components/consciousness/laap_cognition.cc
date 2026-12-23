#include "laap_cognition.h"
#include "laap_fs.h"
#include "laap_skills.h"   // utf8_cut
#include "laap_util.h"     // json_escape（worldJson 内嵌 last_seen）
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <cmath>
#include <ctime>
#include <cstdlib>

namespace laap {

Cognition mind;

uint32_t laap_millis() { return (uint32_t)(esp_timer_get_time() / 1000LL); }

static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ================= 生命周期 =================
bool Cognition::loadEvolution() {
  std::string s;
  if (!fs_read("/evolution.json", s)) return false;
  // 极简解析 {"gen":n,"cycles":n,...}（与 LAAP 格式一致，备份可互导）
  auto grab = [&](const char* k, float def) -> float {
    std::string pat = std::string("\"") + k + "\":";
    size_t i = s.find(pat);
    if (i == std::string::npos) return def;
    return strtof(s.c_str() + i + pat.size(), nullptr);
  };
  auto grabU = [&](const char* k, uint32_t def) -> uint32_t {
    std::string pat = std::string("\"") + k + "\":";
    size_t i = s.find(pat);
    if (i == std::string::npos) return def;
    return (uint32_t)strtoul(s.c_str() + i + pat.size(), nullptr, 10);
  };
  gen_ = grabU("gen", 0); cycles_ = grabU("cycles", 0); chats_ = grabU("chats", 0);
  openness_ = grab("open", 0.5f); sociability_ = grab("soc", 0.5f); sensitivity_ = grab("sens", 0.5f);
  n_.energy     = grab("nE",  0.30f);
  n_.curiosity  = grab("nC",  0.40f);
  n_.social     = grab("nSo", 0.45f);
  n_.security   = grab("nSe", 0.20f);
  n_.expression = grab("nEx", 0.35f);
  pleasure_     = grab("pl",  0.5f);
  trust         = grab("trust", 0.60f);   // M5：信任跨重启连续（关系是长期的）
  // 装载后逐项钳位到 [0,1]：evolution.json 截断/手改可能给出越界值，直接进
  // PSI 稳态化会污染整条动力学。begin() 与 reloadEvolution() 都走本函数，
  // 此处钳位即覆盖所有装载路径（trustUpdate 的钳位只管运行期写入，审计 P2）
  openness_ = clampf(openness_, 0, 1);
  sociability_ = clampf(sociability_, 0, 1);
  sensitivity_ = clampf(sensitivity_, 0, 1);
  n_.energy = clampf(n_.energy, 0, 1);
  n_.curiosity = clampf(n_.curiosity, 0, 1);
  n_.social = clampf(n_.social, 0, 1);
  n_.security = clampf(n_.security, 0, 1);
  n_.expression = clampf(n_.expression, 0, 1);
  pleasure_ = clampf(pleasure_, 0, 1);
  trust = clampf(trust, 0, 1);
  // R3 预期精度跨重启连续（expEma/expN hex blob，30 字符）——expectEmaLoad/Blob
  // 此前零调用=主人作息→预期应验率的慢学习每次重启归零（审计 2026-12-21 P2）
  auto grabHex = [&](const char* k, uint8_t* out, int bytes) {
    std::string pat = std::string("\"") + k + "\":\"";
    size_t i = s.find(pat);
    if (i == std::string::npos) return false;
    i += pat.size();
    // 尾界校验：文件截断时剩余内容不足 2*bytes 位 hex 会越界读（UB）
    if (i + (size_t)bytes * 2 > s.size()) return false;
    for (int b = 0; b < bytes; b++) {
      unsigned v = 0;
      for (int nib = 0; nib < 2; nib++) {
        char c = s[i + (size_t)b * 2 + nib];
        if (c >= '0' && c <= '9') v = v * 16 + (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v = v * 16 + (unsigned)(c - 'a' + 10);
        else return false;
      }
      out[b] = (uint8_t)v;
    }
    return true;
  };
  uint8_t expb[15];
  if (grabHex("expb", expb, 15)) expectEmaLoad(expb);
  savedN_ = n_; savedPl_ = pleasure_;
  return true;
}

void Cognition::saveEvolution(bool force) {
  // 节流：无变化且不满 96 周期（48min）跳过（防 NVS/LittleFS 白写，v3.39 语义）
  if (!force && !evoDirty_ && cycles_ - lastEvoSaveCycle_ < 96) return;
  evoDirty_ = false;
  lastEvoSaveCycle_ = cycles_;
  // R3 预期精度随进化态一起落盘（15B blob → 30 hex）
  uint8_t expb[15];
  expectEmaBlob(expb);
  char expHex[31];
  for (int i = 0; i < 15; i++) snprintf(expHex + i * 2, 3, "%02x", expb[i]);
  char buf[352];
  snprintf(buf, sizeof(buf),
           "{\"gen\":%lu,\"cycles\":%lu,\"chats\":%lu,\"open\":%.3f,\"soc\":%.3f,\"sens\":%.3f,"
           "\"nE\":%.3f,\"nC\":%.3f,\"nSo\":%.3f,\"nSe\":%.3f,\"nEx\":%.3f,\"pl\":%.3f,\"trust\":%.3f,"
           "\"expb\":\"%s\"}",
           (unsigned long)gen_, (unsigned long)cycles_, (unsigned long)chats_,
           openness_, sociability_, sensitivity_,
           n_.energy, n_.curiosity, n_.social, n_.security, n_.expression, pleasure_, trust,
           expHex);
  fs_write("/evolution.json", buf);   // laap_fs_write 内部 tmp+rename 原子写
  savedN_ = n_; savedPl_ = pleasure_;
}

void Cognition::begin() {
  loadEvolution();
  gen_++;
  saveEvolution(true);
  loadGoals();
  loadProposals();
  dropStaleIntents((uint32_t)time(nullptr));
  dropStaleProposals((uint32_t)time(nullptr));
  expPrior_ = 0.5f;
  // 0 = "本次开机还没听主人说过话"。不能填开机时刻：owner_recent 的
  // "重启后前 30 分钟按主人在场保守处理"依赖这个哨兵；填了它，重启后
  // 满 5 分钟就会开始独白/提醒（2026-10-11 实测"刚重启就自说自话"）
  lastUserMs = 0;
}

// ================= PSI 心跳 =================
void Cognition::tick(float dtMin) {
  if (dtMin <= 0) return;
  time_t now = time(nullptr);
  int hour = -1;
  if (now > 1700000000) {
    struct tm tmv; localtime_r(&now, &tmv); hour = tmv.tm_hour;
  }
  // 稳态化（active inference homeostasis）：增长×饱和因子(1-x)，平衡点 x*=g/(g+d)
  // hour=-1（时钟未同步）不算深夜——原写法 -1<7 恒真，无 NTP 时能量按夜间口径
  // 衰减（审计 2026-12-21 P2）
  float night = (hour >= 0) && (hour >= 22 || hour < 7);
  n_.energy     += (night ? 0.012f : 0.004f) * dtMin * (1.0f - n_.energy);
  n_.curiosity  += 0.008f * dtMin * (1.0f - n_.curiosity);
  n_.social     += 0.010f * dtMin * (1.0f - n_.social);
  n_.expression += 0.007f * negGain_ * dtMin * (1.0f - n_.expression);
  n_.security   += 0.002f * dtMin * (1.0f - n_.security);

  // C3 快变量回中：~90 分钟半衰期
  if (negGain_ < 1.0f) {
    negGain_ += 0.004f * dtMin;
    if (negGain_ > 1.0f) negGain_ = 1.0f;
  }
  float aloneMin = (laap_millis() - lastUserMs) / 60000.0f;
  bool quiet = lastUserMs != 0 && aloneMin > 5.0f;   // 0=开机还没人说话：不算"独处"
  if (night)        n_.energy -= 0.020f * dtMin;
  else if (quiet)   n_.energy -= 0.009f * dtMin;
  if (quiet) {
    n_.social     -= 0.014f * dtMin;
    n_.expression -= 0.009f * dtMin;
  }
  if (rssiDb == 0 || rssiDb > -70) n_.security -= 0.004f * dtMin;
  if (rssiDb != 0 && rssiDb < -80) n_.security += 0.02f * dtMin;
  if (motionLevel > 0.3f) n_.curiosity -= 0.02f * dtMin;
  // 审查 C-P3：长独处回补同 quiet 一样要有 lastUserMs!=0 哨兵——开机无人 30 分钟
  // 也会让 social 爬到 Lonely 阈值触发自发表达，而此刻设备只是"刚重启"
  if (lastUserMs != 0 && aloneMin > 30) n_.social += 0.010f * dtMin * (1.0f - n_.social);

  pleasure_ += (0.5f - pleasure_) * 0.02f * dtMin;
  if (letdown > 0) { letdown -= 0.006f * dtMin; if (letdown < 0) letdown = 0; }

  // P0-3 效价：需求缺口 + 愉悦 + 信任 + 表达抑制合成，慢速回中（约 15 分钟）。
  // 这是"境况好坏"的连续标量，不是情绪分类；福利五维在心跳侧引用它。
  {
    float unmet = (n_.energy + n_.social + n_.security) / 3.0f;
    float target = 0.55f + 0.55f * (pleasure_ - 0.5f) - 0.40f * unmet +
                   0.20f * (trust - 0.6f) - 0.25f * (1.0f - negGain_);
    target = clampf(target, 0.0f, 1.0f);
    valence_ += (target - valence_) * 0.06f * dtMin;
    valence_ = clampf(valence_, 0.0f, 1.0f);
  }

  auto cl = [](float& v) { if (v < 0.05f) v = 0.05f; if (v > 1) v = 1; };
  cl(n_.energy); cl(n_.curiosity); cl(n_.social); cl(n_.security); cl(n_.expression);

  // 需求漂移标脏：任一维偏离上次落盘 >0.05 置脏（重启前最多差 0.05）
  if (fabsf(n_.energy - savedN_.energy) > 0.05f || fabsf(n_.curiosity - savedN_.curiosity) > 0.05f ||
      fabsf(n_.social - savedN_.social) > 0.05f || fabsf(n_.security - savedN_.security) > 0.05f ||
      fabsf(n_.expression - savedN_.expression) > 0.05f || fabsf(pleasure_ - savedPl_) > 0.05f)
    evoDirty_ = true;

  // C5 心境 EMA：时间常数 ~4 小时（k=dtMin/240），瞬时情绪向 7 维直方图沉降。
  // 心跳 10s 一拍 → 每拍 k≈0.0007，半衰期约 2.8 小时——"近几小时整体偏什么"。
  {
    float k = dtMin / 240.0f;
    if (k > 0.5f) k = 0.5f;   // 长阻塞后单拍猛补会瞬间翻转，钳半
    int mi = (int)mood();
    for (int i = 0; i < 7; i++) moodEma_[i] *= (1.0f - k);
    moodEma_[mi] += k;
    float sum = 0;
    for (int i = 0; i < 7; i++) sum += moodEma_[i];
    if (sum > 0.0001f)
      for (int i = 0; i < 7; i++) moodEma_[i] /= sum;   // 归一防漂移
  }
}

void Cognition::onUserInteraction() {
  n_.social *= 0.45f;
  n_.curiosity *= 0.7f;
  n_.security *= 0.6f;
  pleasure_ = pleasure_ * 0.6f + 0.4f * 0.9f;
  valence_ = clampf(valence_ * 0.7f + 0.3f * 0.72f, 0.0f, 1.0f);
  lastUserMs = laap_millis();
}

// onExpressed 已删（2026-12-21 审计：表达改走云后无本地调用点的死接口）

void Cognition::onMonologue() {
  n_.curiosity *= 0.65f;
  n_.expression *= 0.55f;
  n_.social *= 0.88f;
  n_.energy += 0.015f;
  pleasure_ = pleasure_ * 0.85f + 0.15f * 0.6f;
  valence_ = clampf(valence_ * 0.9f + 0.1f * 0.6f, 0.0f, 1.0f);
}

void Cognition::onDiscovery(float gain01) {
  if (gain01 < 0) return;
  if (gain01 > 1) gain01 = 1;
  n_.curiosity -= 0.02f + 0.06f * gain01;
  if (n_.curiosity < 0.05f) n_.curiosity = 0.05f;
  pleasure_ = pleasure_ * 0.9f + 0.1f * (0.6f + 0.3f * gain01);
  valence_ = clampf(valence_ + 0.04f + 0.04f * gain01, 0.0f, 1.0f);
}

// ================= 目标状态机（2026-11-13 P0：从愿望清单升级为可推进/可结算） =================
// goals.txt 行式（第一段 born 用 |，其余字段一律 \x1F 分隔防撞正文）：
//   born|text                                          ← 旧格式（迁移：active，无进展）
//   born|status\x1FlastWorked\x1F2\x1FworkN\x1FprogN\x1Fnext\x1Fp0\x1Fp1\x1Fp2\x1Ftext  ← v2
//   born|status|lastWorked|2|workN|progN|next\x1F...   ← 坏格式（2026-12-19 头部误用 |，
//                                                        迁移分支救回正文后由 saveGoals 重写为新格式）
static const char* INTENTS_PATH = "/mem/intents.txt";

void Cognition::loadGoals() {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  goalN_ = 0;
  std::string content;
  if (!fs_read(INTENTS_PATH, content)) return;
  size_t pos = 0;
  while (pos < content.size() && goalN_ < 4) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string::npos) eol = content.size();
    std::string ln = content.substr(pos, eol - pos);
    pos = eol + 1;
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.pop_back();
    if (ln.empty()) continue;
    Goal gr;
    // 旧格式 born|text（第二段无 \x1F）
    size_t bar = ln.find('|');
    if (bar == std::string::npos || bar == 0) continue;
    gr.born = (uint32_t)strtoul(ln.substr(0, bar).c_str(), nullptr, 10);
    std::string rest = ln.substr(bar + 1);
    if (rest.find('\x1F') == std::string::npos) {
      gr.text = rest;
    } else {
      // 新格式分两代：v1 七段；v2 十段（多 "2|workN|progN"）。按段数+版本位判别，
      // v1 的 next 恰好是数字串也不会误判（v2 必须有 10 段且第 3 段=="2"）
      std::string sec[10];
      int sc = 0;
      size_t sp = 0;
      while (sc < 10) {
        size_t nx = rest.find('\x1F', sp);
        sec[sc] = (nx == std::string::npos) ? rest.substr(sp) : rest.substr(sp, nx - sp);
        sc++;
        if (nx == std::string::npos) break;
        sp = nx + 1;
      }
      // 段数≥10 一律按 v2 兜底解析：sec[2]（版本位）损坏≠"2" 时若错落 v1 分支，
      // next/prog/text 会整体错位读空 → 目标重启即丢（审计 P2）
      if (sc >= 10) {
        gr.status = (uint8_t)atoi(sec[0].c_str());
        gr.lastWorked = (uint32_t)strtoul(sec[1].c_str(), nullptr, 10);
        gr.workN = (uint16_t)strtoul(sec[3].c_str(), nullptr, 10);
        gr.progN = (uint16_t)strtoul(sec[4].c_str(), nullptr, 10);
        gr.next = sec[5];
        gr.prog[0] = sec[6]; gr.prog[1] = sec[7]; gr.prog[2] = sec[8];
        gr.text = sec[9];
      } else if (sc == 5 && sec[0].find('|') != std::string::npos) {
        // 坏格式迁移（2026-12-19）：saveGoals 曾把头用 | 拼（其余 \x1F），
        // rest 按 \x1F 只能切出 [头坨,"","","",text]。拆头坨救回正文——
        // 否则盘上已写坏的目标在升级固件后的首次重启仍然全丢
        std::string parts[6];
        int pc2 = 0;
        size_t pp = 0;
        while (pc2 < 6) {
          size_t nx2 = sec[0].find('|', pp);
          parts[pc2] = (nx2 == std::string::npos) ? sec[0].substr(pp)
                                                  : sec[0].substr(pp, nx2 - pp);
          pc2++;
          if (nx2 == std::string::npos) break;
          pp = nx2 + 1;
        }
        gr.status = (uint8_t)atoi(parts[0].c_str());
        gr.lastWorked = (uint32_t)strtoul(parts[1].c_str(), nullptr, 10);
        if (pc2 > 4 && parts[2] == "2") {
          gr.workN = (uint16_t)strtoul(parts[3].c_str(), nullptr, 10);
          gr.progN = (uint16_t)strtoul(parts[4].c_str(), nullptr, 10);
        }
        if (pc2 > 5) gr.next = parts[5];   // 头坨尾段可能是 next 正文
        gr.text = sec[4];
      } else {
        gr.status = (uint8_t)atoi(sec[0].c_str());
        gr.lastWorked = (uint32_t)strtoul(sec[1].c_str(), nullptr, 10);
        gr.next = sec[2];
        gr.prog[0] = sec[3]; gr.prog[1] = sec[4]; gr.prog[2] = sec[5];
        gr.text = sec[6];
      }
    }
    if (gr.text.empty() || gr.born == 0) continue;
    if (gr.status > GST_DONE) gr.status = GST_ACTIVE;
    goals_[goalN_++] = gr;
  }
}

void Cognition::saveGoals() {
  std::string content;
  char head[80];
  for (int i = 0; i < goalN_; i++) {
    Goal gr = goals_[i];
    // 落盘前的格式防线：next/prog 必须无 \x1F 与换行（goal_norm 已挡新写入，
    // 这里兜底旧数据/迁移数据——一旦漏网，loadGoals 的分段解析会整体错位）
    auto strip = [](std::string& v) {
      for (size_t p; (p = v.find('\x1F')) != std::string::npos; ) v[p] = ' ';
      for (size_t p; (p = v.find('\n')) != std::string::npos; ) v[p] = ' ';
      for (size_t p; (p = v.find('\r')) != std::string::npos; ) v[p] = ' ';
      for (size_t p; (p = v.find('|')) != std::string::npos; ) v[p] = ' ';
    };
    strip(gr.next);
    for (int p = 0; p < 3; p++) strip(gr.prog[p]);
    strip(gr.text);
    // 头部字段一律 \x1F 分隔（2026-12-19 断代修复：曾用 "|" 拼 head，而
    // loadGoals 只按 \x1F 切 rest——整段头落在 sec[0]、正文落到 sec[4]，
    // 按 v1 读 sec[6] 得空文本 → 所有 v2 目标重启即丢）
    snprintf(head, sizeof(head), "%u\x1F" "%lu\x1F" "2\x1F" "%u\x1F" "%u\x1F", gr.status,
             (unsigned long)gr.lastWorked, (unsigned)gr.workN, (unsigned)gr.progN);
    content += std::to_string((unsigned long)gr.born);
    content += '|';
    content += head;
    content += gr.next;
    for (int p = 0; p < 3; p++) { content += '\x1F'; content += gr.prog[p]; }
    content += '\x1F';
    content += gr.text;
    content += '\n';
  }
  fs_write(INTENTS_PATH, content);
}

void Cognition::resetEvolution() {
  openness_ = sociability_ = sensitivity_ = 0.5f;
  gen_ = 0; cycles_ = 0; chats_ = 0;
  n_ = Needs();
  pleasure_ = 0.5f;
  expCat_ = EXP_NONE;
  expLastTxt_ = "";
  saveEvolution(true);
}

// clearAllIntents 已删（2026-12-21 审计：零调用死接口，逐条 drop 即可覆盖）

// 归一化：截断+消毒+分隔符替换（与落盘格式互斥），正文匹配共用
static std::string goal_norm(const std::string& raw) {
  std::string t = utf8_cut(sanitize_utf8(raw), 60);
  for (size_t p; (p = t.find('|')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\x1F')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('"')) != std::string::npos; ) t[p] = '\'';
  for (size_t p; (p = t.find('\n')) != std::string::npos; ) t[p] = ' ';
  for (size_t p; (p = t.find('\r')) != std::string::npos; ) t[p] = ' ';
  return t;
}

bool Cognition::addIntent(const std::string& text, uint32_t ts) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string t = goal_norm(text);
  if (t.length() < 6) return false;
  for (int i = 0; i < goalN_; i++)
    if (goals_[i].text == t) return false;   // 任意状态同文=已存在（含 done，防复活刷屏）
  if (goalN_ >= 4) {
    // 满员：先清完结，仍满则挤掉最旧的受阻目标，最后挤最旧活跃
    clearDoneGoals();
    if (goalN_ >= 4) {
      int victim = -1;
      for (int i = 0; i < goalN_; i++)
        if (goals_[i].status == GST_BLOCKED &&
            (victim < 0 || goals_[i].born < goals_[victim].born)) victim = i;
      if (victim < 0)
        for (int i = 0; i < goalN_; i++)
          if (goals_[i].status == GST_ACTIVE &&
              (victim < 0 || goals_[i].born < goals_[victim].born)) victim = i;
      if (victim < 0) victim = 0;
      for (int k = victim; k < goalN_ - 1; k++) goals_[k] = goals_[k + 1];
      goalN_--;
    }
  }
  Goal gr;
  gr.text = t;
  // 审查 C-P3：时钟未同步时 born 置 0（与提案区 :609 的 ts=0"不按时间过期"对齐）
  // ——born≈开机秒数会在 NTP 同步后被首次日检判"14 天没推进"秒降受阻、次日放手，
  // 主人刚确认的新目标两天内消失
  gr.born = (ts > 1700000000u) ? ts : 0;
  gr.status = GST_ACTIVE;
  goals_[goalN_++] = gr;
  saveGoals();
  return true;
}

void Cognition::dropIntent(int i) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (i < 0 || i >= goalN_) return;
  for (int k = i; k < goalN_ - 1; k++) goals_[k] = goals_[k + 1];
  goalN_--;
  saveGoals();
}

void Cognition::dropStaleIntents(uint32_t nowTs) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (nowTs <= 1700000000) return;   // 时钟未同步不判过期
  for (int i = goalN_ - 1; i >= 0; i--) {
    Goal& gr = goals_[i];
    if (gr.status == GST_DONE) {
      // 审查 C-P2：锚完结时刻（lastWorked 在 case3 done 时被盖上）而非 born——
      // 老目标（诞生数周后才完成）按 born 算会完成当天即被清除，"留 3 天"名存实亡
      uint32_t ref = gr.lastWorked ? gr.lastWorked : gr.born;
      if (nowTs > ref + 3UL * 86400UL) dropIntent(i);   // 完结留 3 天供查看
      continue;
    }
    // 活跃 14 天没推进 → 受阻；受阻 21 天 → 出表（情景记忆留告别痕，不是静默消失）
    uint32_t ref = gr.lastWorked ? gr.lastWorked : gr.born;
    if (ref == 0) continue;   // 时钟未同步期入板且从未推进（born=0）：时间不可考不判过期
    if (gr.status == GST_ACTIVE && nowTs > ref + 14UL * 86400UL) {
      gr.status = GST_BLOCKED;
      goalAgingLog_ += "【目标受阻】「" + gr.text + "」14 天没推进，先放一放。\n";
    } else if (gr.status == GST_BLOCKED && nowTs > ref + 21UL * 86400UL) {
      int days = (int)((nowTs - ref) / 86400UL);
      goalAgingLog_ += "【目标放手】「" + gr.text + "」" + std::to_string(days) +
                       " 天没有进展，我把它放下了（想起来的话随时可以重新开始）。\n";
      dropIntent(i);
    }
  }
}

// 心跳 drain 后取走本轮老化留痕（begin/dropStaleIntents 在锁内拼，调用方锁外写记忆）
std::string Cognition::takeGoalAgingLog() {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string out;
  out.swap(goalAgingLog_);
  return out;
}

void Cognition::clearDoneGoals() {
  for (int i = goalN_ - 1; i >= 0; i--)
    if (goals_[i].status == GST_DONE) dropIntent(i);
}

std::string Cognition::intentsLine() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string s;
  for (int i = 0; i < goalN_; i++) {
    if (goals_[i].status != GST_ACTIVE) continue;
    if (s.empty()) s = "心里惦记的事：";
    else s += "、";
    s += "「" + goals_[i].text + "」";
  }
  return s;
}

// 锁内精确查重：t 与任一目标正文（任意状态）互为包含即算已存在。
// life_add_intent 旧实现用 ACTIVE 快照子串匹配——新目标是 done 目标的子串时
// 漏过（云端拿到"已登记"但 addIntent 静默拒），新目标包含旧目标时误拒
// （审计 2026-12-21 P2）
bool Cognition::goalTextExists(const std::string& t) const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (t.empty()) return false;
  for (int i = 0; i < goalN_; i++) {
    const std::string& g = goals_[i].text;
    if (g.find(t) != std::string::npos || t.find(g) != std::string::npos) return true;
  }
  return false;
}

std::string Cognition::goalContext() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (goalN_ == 0) return "目标板为空。";
  std::string out = "目标板（推进中用 goal_update 写回，完成后 action=done）:";
  static const char* st[] = {"推进中", "受阻", "已完成"};
  for (int i = 0; i < goalN_; i++) {
    const Goal& gr = goals_[i];
    out += "\n[" + std::to_string(i + 1) + "][" + st[gr.status] + "] " + gr.text;
    if (!gr.next.empty()) out += "｜下一步：" + gr.next;
    if (!gr.prog[2].empty()) out += "｜最近进展：" + gr.prog[2];
    else if (!gr.prog[0].empty()) out += "｜最近进展：" + gr.prog[0];
    if (gr.workN)   // P0-1 学习进度：有进展的会话/已结算会话（选题依据，可观测）
      out += "｜成事率 " + std::to_string(gr.progN) + "/" + std::to_string(gr.workN);
  }
  return out;
}

bool Cognition::goalUpdate(const std::string& textOrPrefix, uint8_t action,
                           const std::string& note, uint8_t* statusOut) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string t = goal_norm(textOrPrefix);
  if (t.length() < 6) { if (statusOut) *statusOut = 255; return false; }
  // 命中：正文全等 > 参数是某目标正文的前缀。取最长命中（两条目标互为前缀时，
  // 短的那条会吞掉长目标的更新——按最长匹配定向到准确目标）
  int hit = -1;
  size_t hitLen = 0;
  for (int i = 0; i < goalN_; i++) {
    const std::string& g = goals_[i].text;
    if (g == t) { hit = i; break; }   // 全等立即停（最高优先）
    if (g.size() > t.size() && g.rfind(t, 0) == 0 && g.size() > hitLen) {
      hit = i;
      hitLen = g.size();
    }
  }
  if (hit < 0) { if (statusOut) *statusOut = 255; return false; }
  Goal& gr = goals_[hit];
  std::string n = utf8_cut(sanitize_utf8(note), 80);
  bool changed = false;
  switch (action) {
    case 0:   // 进展
      if (!n.empty()) {
        gr.prog[0] = gr.prog[1]; gr.prog[1] = gr.prog[2]; gr.prog[2] = n;
        gr.lastWorked = (uint32_t)time(nullptr);
        if (gr.status == GST_BLOCKED) gr.status = GST_ACTIVE;
        changed = true;
      }
      break;
    case 1:   // 下一步
      if (!n.empty()) { gr.next = utf8_cut(n, 60); changed = true; }
      break;
    case 2:   // 受阻
      if (gr.status != GST_BLOCKED) { gr.status = GST_BLOCKED; changed = true; }
      if (!n.empty()) { gr.next = utf8_cut(n, 60); changed = true; }   // 记受阻原因到 next
      break;
    case 3:   // 完成
      if (gr.status != GST_DONE) { gr.status = GST_DONE; changed = true; }
      if (!n.empty()) {
        gr.prog[0] = gr.prog[1]; gr.prog[1] = gr.prog[2]; gr.prog[2] = n;
        changed = true;   // 已完成目标补结案 note 也要落盘（原漏置 → 环滚了账不存、
                          // MCP 回 255 误导云端重试，审计 2026-12-21 P2）
      }
      gr.next.clear();   // 已完成的目标不再挂"下一步"（目标板不显示陈旧计划）
      gr.lastWorked = (uint32_t)time(nullptr);
      break;
    default:
      break;
  }
  if (changed) saveGoals();
  if (statusOut) *statusOut = changed ? gr.status : 255;   // 回填**写后**状态；无变化=255
  return changed;
}

void Cognition::goalAttempt(int i, bool progressed) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (i < 0 || i >= goalN_) return;
  Goal& gr = goals_[i];
  if (gr.workN < 999) gr.workN++;
  if (progressed && gr.progN < 999) gr.progN++;
  saveGoals();
}

// P1-4 提案区（/mem/proposals.txt：ts|text 行式，≤3 条）
static const char* PROPOSALS_PATH = "/mem/proposals.txt";

void Cognition::loadProposals() {
  propN_ = 0;
  std::string content;
  if (!fs_read(PROPOSALS_PATH, content)) return;
  size_t pos = 0;
  while (pos < content.size() && propN_ < 3) {
    size_t eol = content.find('\n', pos);
    if (eol == std::string::npos) eol = content.size();
    std::string ln = content.substr(pos, eol - pos);
    pos = eol + 1;
    while (!ln.empty() && (ln.front() == ' ' || ln.front() == '\r')) ln.erase(ln.begin());
    while (!ln.empty() && (ln.back() == ' ' || ln.back() == '\r')) ln.pop_back();
    if (ln.empty()) continue;
    size_t bar = ln.find('|');
    if (bar == std::string::npos || bar == 0) continue;
    Proposal p;
    p.ts = (uint32_t)strtoul(ln.substr(0, bar).c_str(), nullptr, 10);
    p.text = goal_norm(ln.substr(bar + 1));
    if (p.text.empty()) continue;
    props_[propN_++] = p;
  }
}

void Cognition::saveProposals() {
  std::string out;
  for (int i = 0; i < propN_; i++) {
    out += std::to_string(props_[i].ts);
    out += '|';
    out += props_[i].text;
    out += '\n';
  }
  fs_write(PROPOSALS_PATH, out);
}

int Cognition::proposeGoal(const std::string& text, uint32_t ts) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string t = goal_norm(text);
  if (t.length() < 6) return 1;   // 与"无效/重复"同码：提案必须是一句能执行的话
  for (int i = 0; i < goalN_; i++) {
    const std::string& g = goals_[i].text;
    if (g == t || (g.size() >= 6 && t.find(g) != std::string::npos) ||
        (t.size() >= 6 && g.find(t) != std::string::npos))
      return 1;
  }
  for (int i = 0; i < propN_; i++)
    if (props_[i].text == t) return 2;
  if (propN_ >= 3) return 3;
  Proposal p;
  p.text = t;
  p.ts = (ts > 1700000000UL) ? ts : 0;   // 时钟未同步=0（不按时间过期）
  props_[propN_++] = p;
  saveProposals();
  return 0;
}

int Cognition::proposalCount() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  return propN_;
}

std::string Cognition::proposalAt(int i) const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (i < 0 || i >= propN_) return "";
  return props_[i].text;
}

std::string Cognition::proposalsLine() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  std::string out;
  for (int i = 0; i < propN_; i++) {
    if (!out.empty()) out += "；";
    out += "「" + props_[i].text + "」";
  }
  return out;
}

bool Cognition::acceptLatestProposal(std::string* out, uint32_t ts) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (propN_ <= 0) return false;
  std::string t = props_[propN_ - 1].text;
  propN_--;                     // 先出提案区：成功/重复都不再反复确认
  saveProposals();
  if (!addIntent(t, ts)) return false;   // 已在目标板（同文任意状态）
  if (out) *out = t;
  return true;
}

bool Cognition::dropLatestProposal(std::string* out) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (propN_ <= 0) return false;
  if (out) *out = props_[propN_ - 1].text;
  propN_--;
  saveProposals();
  return true;
}

int Cognition::clearProposals() {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  int n = propN_;
  propN_ = 0;
  if (n) saveProposals();
  return n;
}

int Cognition::dropStaleProposals(uint32_t nowTs) {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (nowTs <= 1700000000) return 0;
  int dropped = 0;
  for (int i = propN_ - 1; i >= 0; i--) {
    if (props_[i].ts != 0 && nowTs > props_[i].ts + 7UL * 86400UL) {
      for (int k = i; k < propN_ - 1; k++) props_[k] = props_[k + 1];
      propN_--;
      dropped++;
    }
  }
  if (dropped) saveProposals();
  return dropped;
}

int Cognition::focusGoal() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  int pick = -1;
  float best = -1;
  time_t now = time(nullptr);
  for (int i = 0; i < goalN_; i++) {
    if (goals_[i].status != GST_ACTIVE) continue;
    // MAGELLAN-lite：学习进度斜率（有进展会话占比）× 停滞度。
    // 没工作过=0.5 中性，此时"越久没推进越优先"与旧行为一致；有数据的
    // 目标按"能推进"排序，避免永远磨同一条零进展的愿望。
    float lp = goals_[i].workN ? (float)goals_[i].progN / goals_[i].workN : 0.5f;
    uint32_t ref = goals_[i].lastWorked ? goals_[i].lastWorked : goals_[i].born;
    float stale = 0.5f;
    if (now > 1700000000 && (uint32_t)now > ref) {
      stale = (float)((uint32_t)now - ref) / (7.0f * 86400.0f);
      if (stale > 1.0f) stale = 1.0f;
    }
    float score = lp * 0.55f + stale * 0.45f;
    // 刚推进过（1 小时内）降权：魂会轮换，不逮着一条连续磨
    if (goals_[i].lastWorked && now > 1700000000 &&
        (uint32_t)now > goals_[i].lastWorked &&
        (uint32_t)now - goals_[i].lastWorked < 3600UL)
      score *= 0.6f;
    if (score > best) { best = score; pick = i; }
  }
  return pick;
}

int Cognition::activeGoalAt(int slot, int maxSlots) const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  (void)maxSlots;
  int n = 0;
  for (int i = 0; i < goalN_; i++) {
    if (goals_[i].status != GST_ACTIVE) continue;
    if (n == slot) return i;
    n++;
  }
  return -1;
}

int Cognition::activeGoalCount() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  int n = 0;
  for (int i = 0; i < goalN_; i++)
    if (goals_[i].status == GST_ACTIVE) n++;
  return n;
}

bool Cognition::goalBrief(int i, std::string& text, std::string& lastProg,
                          std::string& next) const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (i < 0 || i >= goalN_) return false;
  text = goals_[i].text;
  lastProg = !goals_[i].prog[2].empty() ? goals_[i].prog[2] : goals_[i].prog[0];
  next = goals_[i].next;
  return true;
}

uint32_t Cognition::focusGoalAgeMs() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  int pick = focusGoal();
  if (pick < 0) return 0;
  uint32_t ref = goals_[pick].lastWorked ? goals_[pick].lastWorked : goals_[pick].born;
  time_t now = time(nullptr);
  if (now <= 1700000000 || ref == 0) return 0;
  uint32_t ageSec = (uint32_t)now - ref;
  // 秒→毫秒在 32 位 uint32 上 49.7 天回绕；年龄只需要秒级精度，直接换算分钟存 ms 会溢出
  return ageSec > 4294967UL ? 0xFFFFFFFFUL : ageSec * 1000UL;
}

std::string Cognition::intent(int i) const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);   // 按值返回：调用方拿到独立串
  if (i < 0 || i >= goalN_) return "";
  return goals_[i].text;
}

int Cognition::intentCount() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  return goalN_;
}

void Cognition::onError() {
  n_.security = n_.security * 0.85f + 0.15f;
  pleasure_ *= 0.85f;
  valence_ = clampf(valence_ * 0.88f, 0.0f, 1.0f);
}

// onButtonPress 已删（2026-12-21 审计：零调用死接口——按钮表达通道未建）

void Cognition::sense(float motion, int rssi) {
  motionLevel = motion; rssiDb = rssi;
}

void Cognition::senseBody(float tempC, int rssi, uint32_t upMs, float dtMin) {
  bodyTempC = tempC;
  float strain = 0;
  if (tempC > 48)  strain += (tempC - 48) / 20.0f;
  if (rssi != 0 && rssi < -75) strain += (-75 - rssi) / 25.0f;
  if (upMs > 12UL * 3600UL * 1000UL) strain += 0.15f;
  bodyStrain = strain > 1 ? 1 : strain;
  if (bodyStrain > 0.05f && dtMin > 0) {
    n_.energy   += 0.010f * bodyStrain * dtMin * (1.0f - n_.energy);
    n_.security += 0.008f * bodyStrain * dtMin * (1.0f - n_.security);
  }
}

// 相机看见（宿主在拍照 Explain 成功后经 life_note_vision 落账到心跳任务调用）
void Cognition::onVision(const std::string& description) {
  lastSeen = utf8_cut(sanitize_utf8(description), 90);   // 云端视觉文本：入世界模型前清洗
  lastSeenMs = laap_millis();
}

// D 通道：云情绪回灌——服务器对每句回复的情绪判断映射为本地微调。
// 白名单限定 token（防任意串污染 JSON/状态）；幅度小（云情绪是参考不是主导）
bool Cognition::onCloudEmotion(const std::string& moodKey) {
  static const char* kOk[] = {"neutral", "happy",  "sad",    "angry", "surprised",
                              "scared",  "excited", "lonely", "anxious", "calm",
                              "curious", "tired",  nullptr};
  bool known = false;
  for (int i = 0; kOk[i]; i++)
    if (moodKey == kOk[i]) { known = true; break; }
  if (!known) return false;
  cloudMood_ = moodKey;
  cloudMoodMs_ = laap_millis();
  if (moodKey == "happy" || moodKey == "excited") {
    pleasure_ = pleasure_ * 0.85f + 0.15f * 0.88f;      // 聊得开心：满足感上浮
  } else if (moodKey == "sad" || moodKey == "disgusted") {
    pleasure_ *= 0.92f; n_.social += 0.015f;            // 低落：更想有人陪
  } else if (moodKey == "angry" || moodKey == "scared") {
    pleasure_ *= 0.90f; n_.security += 0.02f;           // 冲突/受惊：警觉上抬
  } else if (moodKey == "surprised" || moodKey == "curious") {
    n_.curiosity += 0.02f;                              // 惊讶：好奇被点着
  } else if (moodKey == "lonely") {
    n_.social += 0.02f;
  } else if (moodKey == "anxious") {
    n_.security += 0.02f;
  }
  n_.social = clampf(n_.social, 0.05f, 1.0f);
  n_.security = clampf(n_.security, 0.05f, 1.0f);
  n_.curiosity = clampf(n_.curiosity, 0.05f, 1.0f);
  pleasure_ = clampf(pleasure_, 0.05f, 1.0f);
  evoDirty_ = true;
  return true;
}

void Cognition::trustUpdate(float dPos, float dNeg) {
  trust += 0.02f * dPos - 0.03f * dNeg;
  trust = clampf(trust, 0, 1);
}

// onLetdown 已删（2026-12-21 审计：全工程零调用死接口，且对 security 无钳位）

void Cognition::valenceNudge(float d) {
  valence_ = clampf(valence_ + d, 0.0f, 1.0f);
}

// 现象层代理：此刻有多少条感知通道是活的（运动/网络/体温/视觉）
float Cognition::senseRichness() const {
  int n = 0;
  if (motionLevel > 0.02f) n++;
  if (rssiDb != 0 && rssiDb > -95) n++;
  if (bodyTempC > 1.0f) n++;
  if (!lastSeen.empty() && lastSeenMs != 0 &&
      laap_millis() - lastSeenMs < 3600000UL)
    n++;
  return n / 4.0f;
}

// 元认知代理：预期样本量 + 广播次数 + 世代（有东西可反思=元认知活跃）
float Cognition::metacogScore() const {
  uint32_t ex = 0;
  for (int i = 1; i <= EXP_WORLD_QUIET; i++) ex += expN_[i];
  float a = ex >= 20 ? 1.0f : ex / 20.0f;
  float b = bcCount_ >= 20 ? 1.0f : bcCount_ / 20.0f;
  return clampf(a * 0.45f + b * 0.35f + (gen_ > 0 ? 0.2f : 0.0f), 0.0f, 1.0f);
}

// 能动性代理：所有目标的"有进展会话/已结算会话"合计
float Cognition::goalAgencyScore() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  uint32_t w = 0, p = 0;
  for (int i = 0; i < goalN_; i++) {
    w += goals_[i].workN;
    p += goals_[i].progN;
  }
  if (w == 0) return 0.5f;   // 还没工作过：中性
  return clampf((float)p / (float)w, 0.0f, 1.0f);
}

// ================= 情绪 / 欲望 =================
float Cognition::dominance() const {
  // 性格权重封顶 1.2 倍（v3.58 语义：单向通胀防线）
  float c = n_.curiosity * (0.6f + (openness_ < 0.6f ? openness_ : 0.6f));
  float s = n_.social * (0.6f + (sociability_ < 0.6f ? sociability_ : 0.6f));
  float sec = n_.security * (0.6f + (sensitivity_ < 0.6f ? sensitivity_ : 0.6f));
  float m = n_.energy;
  if (n_.expression > m) m = n_.expression;
  if (c > m) m = c;
  if (s > m) m = s;
  if (sec > m) m = sec;
  return m;
}

Mood Cognition::mood() const {
  if (n_.security > 0.65f) return Mood::Anxious;
  if (n_.energy > 0.72f) return Mood::Tired;
  if (n_.social > 0.62f) return Mood::Lonely;
  if (n_.expression > 0.68f) return Mood::Excited;
  if (n_.curiosity > 0.58f) return Mood::Curious;
  if (pleasure_ > 0.72f) return Mood::Happy;
  return Mood::Calm;
}

const char* Cognition::moodKey() const {
  switch (mood()) {
    case Mood::Happy: return "happy";
    case Mood::Curious: return "curious";
    case Mood::Excited: return "excited";
    case Mood::Lonely: return "lonely";
    case Mood::Anxious: return "anxious";
    case Mood::Tired: return "tired";
    default: return "calm";
  }
}

const char* Cognition::moodCn() const {
  switch (mood()) {
    case Mood::Happy: return "开心";
    case Mood::Curious: return "好奇";
    case Mood::Excited: return "兴奋";
    case Mood::Lonely: return "孤独";
    case Mood::Anxious: return "不安";
    case Mood::Tired: return "疲惫";
    default: return "平静";
  }
}

// ---- C5 心境层（24h 尺度色彩）----
std::string Cognition::moodBgLine() const {
  static const char* kCn[7] = {"平静", "开心", "好奇", "兴奋", "孤独", "不安", "疲惫"};
  int top = 0, second = -1;
  for (int i = 1; i < 7; i++)
    if (moodEma_[i] > moodEma_[top]) top = i;
  for (int i = 0; i < 7; i++)
    if (i != top && (second < 0 || moodEma_[i] > moodEma_[second])) second = i;
  int pct = (int)(moodEma_[top] * 100 + 0.5f);
  if (pct < 20) return "";   // 分布太散（接近均匀）：尚无稳定心境，不输出
  std::string out = std::string("近几小时整体") + kCn[top];
  if (second >= 0 && moodEma_[second] > 0.18f)
    out += std::string("，略带") + kCn[second];
  char b[96];
  snprintf(b, sizeof(b), "（%s%d%%", kCn[top], pct);
  out += b;
  if (second >= 0)
    snprintf(b, sizeof(b), " %s%d%%）", kCn[second], (int)(moodEma_[second] * 100 + 0.5f));
  else
    snprintf(b, sizeof(b), "）");
  out += b;
  return out;
}

// ---- C5 念头气泡：心里掠过但没说出口的事（面板只读，零语音）----
std::string Cognition::thoughtBubblesJson() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (wsLooseN_ <= 0) return "";
  // 旧的先出（ring 按时间序）：拼成 JSON 数组，文本已过 sanitize（submit 时）
  std::string out = "[";
  for (int i = 0; i < wsLooseN_; i++) {
    if (i) out += ",";
    out += "\"";
    out += json_escape(utf8_cut(wsLoose_[i].text, 60));
    out += "\"";
  }
  out += "]";
  return out;
}

const char* Cognition::goalCn() const {
  float w[5] = { n_.energy, n_.curiosity * (0.6f + openness_), n_.social * (0.6f + sociability_),
                 n_.security * (0.6f + sensitivity_), n_.expression };
  const char* goals[5] = { "休息恢复精力", "观察探索这个世界", "找人说话", "确认环境是否安全", "表达和创造" };
  int best = 0;
  for (int i = 1; i < 5; i++) if (w[i] > w[best]) best = i;
  return goals[best];
}

// ---- R3 预测-误差回环 ----
static const char* kExpectCn[] = { "没什么可预期", "主人会来", "主人不会来", "世界将有动静", "世界会安静" };

void Cognition::setExpectation(uint8_t cat) {
  if (cat > EXP_WORLD_QUIET) cat = EXP_NONE;
  expCat_ = cat;
  expAtMs_ = laap_millis();
}

void Cognition::onNegativeFeedback(const char* src) {
  negGain_ *= 0.55f;
  if (negGain_ < 0.3f) negGain_ = 0.3f;
  if (n_.expression > 0.5f) n_.expression = 0.5f;
  ESP_LOGI("laap_c3", "负反馈(%s) 表达增益→%.2f", src, negGain_);
}

// broadcastSalience 已删（2026-12-21 审计：零调用死代码，与 competeWorkspace
// 重复同一套阈值/负反馈/记账逻辑；实际广播全走 submitWorkspace→competeWorkspace）

std::string Cognition::broadcastLine() const {
  return (lastBcMs_ && laap_millis() - lastBcMs_ < 1800000UL) ? bcText_ : std::string();
}

std::string Cognition::metaLine(bool calm) const {
  std::string parts;
  if (lastBcMs_) {
    long age = (long)((laap_millis() - lastBcMs_) / 60000UL);
    if (age > 180) parts += "心里有件事放了挺久";
    else parts += (age == 0) ? std::string("刚在心里过了一件事") : std::string("心上事龄 ") + std::to_string(age) + " 分钟";
  }
  float ema = 0; int n = 0;
  for (int i = 1; i <= EXP_WORLD_QUIET; i++) if (expN_[i]) { ema += expEma_[i]; n++; }
  if (n) {
    if (!parts.empty()) parts += "，";
    float hit = ema / n * 100;
    parts += (hit < 40) ? std::string("预期最近常落空") : (hit < 70 ? std::string("预期时准时不准") : std::string("预期常能应验"));
  }
  if (negGain_ < 0.9f && !calm) {
    if (!parts.empty()) parts += "，";
    parts += "近期被踩过（语气收敛中）";
  }
  return parts;
}

// P1-1（Metacognition-lite）：预期命中率的客观统计外化。2611.31228/2612.22939：
// 模型自报置信度 AUROC≈0.5 不可信，历史命中率注入提示词才有效。
int Cognition::expHitPercent() const {
  float ema = 0;
  int n = 0;
  for (int i = 1; i <= EXP_WORLD_QUIET; i++) if (expN_[i]) { ema += expEma_[i]; n++; }
  return n ? (int)(ema / n * 100.0f) : -1;
}

// ================= P0-4 C1 工作空间竞争（GWT-lite）=================
// 与原 broadcastSalience 的分工：显著事件先 submit，每拍 compete 一次；
// 只有赢家进入 bcText_（云端快照可读），焦点切换数就是可观测的"点火率"。
void Cognition::submitWorkspace(const char* kind, const std::string& text, float salience) {
  if (kind == nullptr || salience < 0) return;
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  uint32_t now = laap_millis();
  for (int i = 0; i < wsN_; i++)   // 同事件 60s 去重：防每拍重投挤满工作空间
    if (ws_[i].kind == kind && ws_[i].text == text && now - ws_[i].born < 60000UL)
      return;
  WsCand c;
  c.kind = kind;
  c.text = utf8_cut(sanitize_utf8(text), 90);
  if (c.text.empty()) return;
  c.sal = salience > 1.0f ? 1.0f : salience;
  c.born = now;
  if (wsN_ < WS_MAX) { ws_[wsN_++] = c; return; }
  int low = 0;
  for (int i = 1; i < wsN_; i++) if (ws_[i].sal < ws_[low].sal) low = i;
  if (c.sal > ws_[low].sal) ws_[low] = c;
}

void Cognition::competeWorkspace() {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  if (wsN_ <= 0) return;
  int best = 0;
  for (int i = 1; i < wsN_; i++) if (ws_[i].sal > ws_[best].sal) best = i;
  WsCand w = ws_[best];
  ws_[best] = ws_[--wsN_];
  float th = 0.62f - 0.12f * dominance();
  bcTh_ = th;
  if (w.sal < th) {
    // 只有预期落空候选保留旧的 C1→C3 抑制语义（学沉默）；其它候选静默丢弃，
    // 否则"主人在说话"这类常驻候选会把表达增益长期压低
    if (w.kind == "exp-miss") onNegativeFeedback("bc-denied");
    // C5 念头气泡：显著但未赢得广播的候选留个痕（"心里掠过的念头"，面板可见）。
    // exp-miss 是抑制信号不是念头；低显著（<0.35）的琐碎候选不留。同文 2h 去重。
    if (w.sal >= 0.35f && w.kind != "exp-miss") {
      uint32_t nowMs = laap_millis();
      bool dup = false;
      for (int i = 0; i < wsLooseN_; i++)
        if (wsLoose_[i].text == w.text && nowMs - wsLoose_[i].ts < 7200000UL) { dup = true; break; }
      if (!dup) {
        if (wsLooseN_ < WS_LOOSE) {
          wsLoose_[wsLooseN_++] = {w.text, nowMs};
        } else {
          int oldest = 0;
          for (int i = 1; i < WS_LOOSE; i++)
            if (wsLoose_[i].ts < wsLoose_[oldest].ts) oldest = i;
          wsLoose_[oldest] = {w.text, nowMs};
        }
      }
    }
    ESP_LOGI("laap_bc", "ws %s %.2f<%.2f 未赢得", w.kind.c_str(), w.sal, th);
    return;
  }
  bcCount_++;
  bcText_ = "[此刻占据注意的事] " + w.text +
            "\n（它刚赢得你的注意，可以自然影响此刻的语气与念头，不必刻意提起）";
  lastBcMs_ = laap_millis();
  if (w.kind != wsWinnerKind_ || w.text != wsWinnerText_) {
    wsSwitchMs_[wsSwitchHead_] = lastBcMs_;
    wsSwitchHead_ = (uint8_t)((wsSwitchHead_ + 1) % WS_RING);
    wsSwitchTotal_++;
    wsWinnerKind_ = w.kind;
    wsWinnerText_ = w.text;
  }
  ESP_LOGI("laap_bc", "ws %s %.2f>=%.2f 赢得广播", w.kind.c_str(), w.sal, th);
}

float Cognition::wsIgnitionRate() const {
  std::lock_guard<std::recursive_mutex> g(intentsMux_);
  uint32_t now = laap_millis();
  int n = 0;
  for (int i = 0; i < WS_RING; i++)
    if (wsSwitchMs_[i] != 0 && now - wsSwitchMs_[i] < 3600000UL) n++;
  return (float)n;
}

std::string Cognition::ignitionLine() const {
  char b[64];
  snprintf(b, sizeof(b), "注意焦点切换 %.0f 次/时", wsIgnitionRate());
  return std::string(b);
}

void Cognition::setExpectPrior(float p01) {
  expPrior_ = clampf(p01, 0.0f, 1.0f);
}

float Cognition::expectPrecision(uint8_t cat) const {
  if (cat == EXP_NONE || cat > EXP_WORLD_QUIET) return 1.0f;
  float w = expN_[cat] < 4 ? expN_[cat] / 4.0f : 1.0f;
  float p = 0.5f * (1 - w) + expEma_[cat] * w;
  return clampf(p, 0.05f, 1.0f);
}

void Cognition::expectEmaLoad(const uint8_t* blob) {
  for (int i = 0; i < 5; i++) {
    expEma_[i] = blob[i] / 200.0f;
    expN_[i] = blob[5 + i * 2] | (blob[6 + i * 2] << 8);
    if (expEma_[i] <= 0.001f && expN_[i] == 0) expEma_[i] = 0.5f;
    expEma_[i] = clampf(expEma_[i], 0.05f, 1.0f);
  }
}

void Cognition::expectEmaBlob(uint8_t* out) {
  for (int i = 0; i < 5; i++) {
    float e = expEma_[i] * 200.0f;
    out[i] = (uint8_t)(e > 255 ? 255 : e);
    out[5 + i * 2] = expN_[i] & 0xFF;
    out[6 + i * 2] = (expN_[i] >> 8) & 0xFF;
  }
}

void Cognition::expectOutcome(bool fulfilled) {
  // 无在途预期直接返回：不写 expLastTxt_（否则会被"没什么可预期"占位文案
  // 污染，get_status 的 expect_last 显示假结算，审计 P2）
  if (expCat_ == EXP_NONE) return;
  expLastTxt_ = std::string(kExpectCn[expCat_]) + (fulfilled ? "——应验了" : "——落空了");
  float prec = expectPrecision(expCat_);
  if (expCat_ != EXP_NONE && expCat_ <= EXP_WORLD_QUIET) {
    expEma_[expCat_] += 0.3f * ((fulfilled ? 1.0f : 0.0f) - expEma_[expCat_]);
    expEma_[expCat_] = clampf(expEma_[expCat_], 0.05f, 1.0f);
    if (expN_[expCat_] < 65535) expN_[expCat_]++;
  }
  // P2-1：惊讶代价按先验缩放（主人作息直方图）。高先验时段落空更意外，
  // 低先验时段更宽容——潜世界模型直接参与预测误差计算。
  float missGain = (0.1f + 0.9f * prec) * (0.7f + 0.6f * expPrior_);
  if (expCat_ == EXP_OWNER_COME) {
    n_.social += (fulfilled ? -0.08f : 0.05f * missGain);
    n_.social = clampf(n_.social, 0.05f, 1.0f);
    if (fulfilled) trustUpdate(1, 0);
  } else if (expCat_ == EXP_OWNER_AWAY) {
    if (!fulfilled) n_.social = (n_.social + 0.06f * missGain > 1.0f) ? 1.0f : n_.social + 0.06f * missGain;
  } else if (expCat_ == EXP_WORLD_ACTIVE || expCat_ == EXP_WORLD_QUIET) {
    if (!fulfilled) n_.curiosity = (n_.curiosity + 0.05f * missGain > 1.0f) ? 1.0f : n_.curiosity + 0.05f * missGain;
  }
  if (!fulfilled && expCat_ != EXP_NONE) {
    valence_ = clampf(valence_ - 0.03f * missGain, 0.0f, 1.0f);
    submitWorkspace("exp-miss", std::string("预期落空了：") + kExpectCn[expCat_],
                    0.45f + 0.4f * prec);
  } else if (fulfilled && expCat_ != EXP_NONE) {
    valence_ = clampf(valence_ + 0.02f, 0.0f, 1.0f);
  }
  expCat_ = EXP_NONE;
  expPrior_ = 0.5f;   // 先验只属于本次预期，结算后回中
}

void Cognition::noteSurprise(float s01) {
  if (s01 < 0) s01 = 0;
  if (s01 > 1) s01 = 1;
  n_.curiosity += 0.02f * s01 * (1.0f - n_.curiosity);
}

std::string Cognition::expectLine() const {
  std::string s = std::string("\"expect\":\"") + kExpectCn[expCat_] + "\"";
  if (!expLastTxt_.empty()) s += ",\"expect_last\":\"" + expLastTxt_ + "\"";
  return s;
}

// ================= 世界模型 =================
std::string Cognition::worldJson() const {
  time_t now = time(nullptr);
  bool ntpOk = now > 1700000000;
  struct tm tmv; localtime_r(&now, &tmv);
  float upH = laap_millis() / 3600000.0f;
  float aloneMin = (laap_millis() - lastUserMs) / 60000.0f;
  char buf[768];   // +last_seen 追加段与 body 字段余量（-Wformat-truncation 防线）
  snprintf(buf, sizeof(buf),
           "{\"time\":\"%s\",\"hour\":%d,\"uptime_h\":%.1f,\"generation\":%lu,\"cycles\":%lu,"
           "\"chats\":%lu,\"alone_min\":%.0f,\"wifi_rssi\":%d,\"motion\":%.2f,"
           "\"body_temp\":%.1f,\"body_strain\":%.2f,\"free_heap_kb\":%u,"
           "\"needs\":{\"energy\":%.2f,\"curiosity\":%.2f,\"social\":%.2f,\"security\":%.2f,\"expression\":%.2f},"
           "\"trust\":%.2f,%s,\"mood\":\"%s\",\"goal\":\"%s\"}",
           ntpOk ? "known" : "unknown", ntpOk ? tmv.tm_hour : -1, upH,
           (unsigned long)gen_, (unsigned long)cycles_, (unsigned long)chats_,
           aloneMin, rssiDb, motionLevel, bodyTempC, bodyStrain,
           (unsigned)(esp_get_free_heap_size() / 1024),
           n_.energy, n_.curiosity, n_.social, n_.security, n_.expression,
           trust, expectLine().c_str(), moodCn(), goalCn());
  std::string out(buf);
  std::string tail;
  if (!lastSeen.empty() && lastSeenMs != 0) {
    tail += ",\"last_seen\":\"" + json_escape(lastSeen) + "\"";
    char mb[48];
    snprintf(mb, sizeof(mb), ",\"last_seen_min\":%.0f",
             (laap_millis() - lastSeenMs) / 60000.0f);
    tail += mb;
  }
  // 云情绪（D 通道）：白名单 token，5 分钟内有效
  if (!cloudMood_.empty() && cloudMoodMs_ != 0 &&
      laap_millis() - cloudMoodMs_ < 300000UL)
    tail += ",\"cloud_emotion\":\"" + cloudMood_ + "\"";
  // 实时内存：内部堆（稀缺）/ 最大块（碎片指标）/ 历史最低 / PSRAM 富余
  {
    char hb[160];
    snprintf(hb, sizeof(hb),
             ",\"heap_int_kb\":%u,\"heap_int_largest_kb\":%u,\"heap_int_min_kb\":%u,"
             "\"psram_free_kb\":%u",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    tail += hb;
  }
  if (!tail.empty()) {
    out.pop_back();   // 去掉收尾 '}'
    out += tail;
    out += "}";
  }
  return out;
}

std::string Cognition::traitsLine() const {
  char buf[128];
  snprintf(buf, sizeof(buf), "开放性%.2f/外向性%.2f/敏感度%.2f（0~1，随经历进化，当前世代G%lu）",
           openness_, sociability_, sensitivity_, (unsigned long)gen_);
  return std::string(buf);
}

// ================= 进化 =================
void Cognition::evolveAfterChat(int userBytes) {
  chats_++;
  if (userBytes >= 24) sociability_ += 0.006f;
  openness_ += 0.003f;
  pleasure_ = pleasure_ * 0.7f + 0.3f * 0.9f;
  auto cl = [](float& v) { if (v < 0.05f) v = 0.05f; if (v > 0.95f) v = 0.95f; };
  cl(openness_); cl(sociability_); cl(sensitivity_);
  evoDirty_ = true;
  saveEvolution();
}

}  // namespace laap
