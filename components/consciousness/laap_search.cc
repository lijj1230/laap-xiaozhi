#include "laap_search.h"
#include "laap_util.h"
#include "laap_skills.h"   // utf8_cut
#include <esp_log.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <ctime>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <algorithm>
#include "cJSON.h"   // Crossref JSON 解析（managed espressif__cjson）

static const char* TAG = "laap_search";
static const int SEARCH_BUDGET_MS = 8000;   // 读 body 阶段预算（调用任务阻塞上限；
                                            // 连接阶段另有独立 connect 超时兜底）
static const uint32_t HEAP_FLOOR = 20000;   // TLS 握手内部堆底线（2026-10-11 再标定：长会话后
                                            // 最大内部块会跌到 28KB——30K 门禁在带会话运行 1 小时后
                                            // 把搜索全挡（"用不了"）；mbedtls 大块已路由 PSRAM，
                                            // 20K 即可试发起，失败=优雅返回而非崩溃）
static const int BODY_MAX = 160000;         // 整页容纳：精简页 ~60KB、桌面页 ~98KB，各变体都不截断
                                            // （PSRAM 缓冲；2026-10-11 实测设备偶发拿到 >64KB 变体，
                                            //  64KB 上限时结果块被截在缓冲外→"解析无结果"）
// 精简页 UA：服务端给老手机发的页面比桌面版小一半且结果块提前（桌面 98KB/56KB 起，
// 精简 60KB/39KB 起）；format=rss 端点已被必应下线（302→首页，M6 实测）
static const char* UA = "Mozilla/5.0 (Linux; U; Android 2.3; zh-cn) AppleWebKit/533.1";

namespace laap {

LaapSearch laapSearch;

static uint32_t now_ms() { return (uint32_t)(esp_timer_get_time() / 1000LL); }

// P1-3 搜索日预算（OpenLife-lite）：web_search + paper_search 共用一本账。
// 发起即计（失败的连接也耗 TLS/带宽/阻塞）。正常主人对话一天远用不完；
// 拦的是云端循环调用类病态流量。时钟未同步时放行（无法按日切账）。
static const int SEARCH_DAY_BUDGET = 30;
static uint32_t s_schDayTs = 0;
static int s_schDayN = 0;
static bool search_budget_take() {
  time_t nowT = time(nullptr);
  if (nowT < 1700000000) return true;   // 时钟不可信：不设限
  uint32_t day = (uint32_t)(nowT / 86400);
  if (day != s_schDayTs) { s_schDayTs = day; s_schDayN = 0; }
  if (s_schDayN >= SEARCH_DAY_BUDGET) {
    ESP_LOGW(TAG, "搜索日预算用尽（%d/%d），拒绝", s_schDayN, SEARCH_DAY_BUDGET);
    return false;
  }
  s_schDayN++;
  return true;
}

// ---- HTTP GET → 调用方缓冲（预算内；30x 手动跟随——open/read 流模式不自动跟随，
//      必应 302 实测；返回 false=失败，bodyLen=有效字节数）----
// 缓冲用 malloc（判空安全）：-fno-exceptions 下 std::string 大块分配失败是 abort
static bool http_get_buf(const std::string& url, int32_t budgetMs, char* body, int bodyMax,
                         int& bodyLen) {
  std::string cur = url;
  uint32_t t0 = now_ms();
  for (int hop = 0; hop < 3; hop++) {
    // 总预算检查（含连接/重定向阶段）：timeout_ms 是逐操作超时，不设总闸时
    // DNS+connect+headers 各吃满可把阻塞叠到 ~3×budget（2026-12-21 审计 P2）
    if ((int32_t)(now_ms() - t0) > budgetMs) return false;
    esp_http_client_config_t conf = {};
    conf.url = cur.c_str();
    // 连接/头阶段用短超时（4s/操作）；body 读取前再恢复全预算
    conf.timeout_ms = 4000;
    conf.buffer_size = 4096;
    conf.keep_alive_enable = false;
    conf.crt_bundle_attach = esp_crt_bundle_attach;   // 全局 CA bundle（缺这行=mbedtls 拒建链，M6 实测）
    esp_http_client_handle_t hc = esp_http_client_init(&conf);
    if (!hc) return false;
    esp_http_client_set_header(hc, "User-Agent", UA);
    // 缺 Accept/Accept-Language 时必应回 164KB 的"内联一切"变体页（b_algo 全在
    // 脚本区、结果块结构化数据缺失）——实测根因：加标准头即回 61KB 正常精简页
    esp_http_client_set_header(hc, "Accept", "*/*");
    esp_http_client_set_header(hc, "Accept-Language", "zh-CN,zh;q=0.9");
    esp_err_t e = esp_http_client_open(hc, 0);
    if (e != ESP_OK) {
      ESP_LOGW(TAG, "http open 失败 0x%x（DNS/TCP/TLS）", e);
      esp_http_client_cleanup(hc);
      return false;
    }
    esp_http_client_set_timeout_ms(hc, (int)budgetMs);   // body 阶段恢复全预算
    esp_http_client_fetch_headers(hc);
    int code = esp_http_client_get_status_code(hc);
    if (code >= 300 && code < 400) {   // 重定向：取 Location 换 URL 重来
      char* loc = nullptr;
      bool has = esp_http_client_get_header(hc, "Location", &loc) == ESP_OK && loc && loc[0];
      // 必须在 cleanup 之前拷贝：loc 指向 client 内部缓冲，cleanup 后即失效
      std::string next = has ? std::string(loc) : std::string();
      ESP_LOGI(TAG, "http %d → %s", code, has ? next.c_str() : "(无 Location)");
      esp_http_client_close(hc);
      esp_http_client_cleanup(hc);
      if (!has) return false;
      if (next.rfind("http", 0) != 0) {   // 相对地址：按当前源补全
        size_t sp = cur.find("//");
        std::string origin = (sp == std::string::npos) ? cur : cur.substr(0, cur.find('/', sp + 2));
        next = (next[0] == '/') ? origin + next : origin + "/" + next;
      }
      cur = next;
      continue;
    }
    if (code != 200) {
      ESP_LOGW(TAG, "http 状态码 %d（非 200）", code);
      esp_http_client_close(hc);
      esp_http_client_cleanup(hc);
      return false;
    }
    bodyLen = 0;
    char buf[2048];
    int n;
    uint32_t tr = now_ms();
    while ((n = esp_http_client_read(hc, buf, sizeof(buf))) > 0) {
      if (bodyLen + n > bodyMax) {
        memcpy(body + bodyLen, buf, bodyMax - bodyLen);
        bodyLen = bodyMax;
        break;
      }
      memcpy(body + bodyLen, buf, n);
      bodyLen += n;
      if ((int32_t)(now_ms() - tr) > budgetMs) break;
    }
    esp_http_client_close(hc);
    esp_http_client_cleanup(hc);
    return bodyLen > 0;
  }
  return false;
}

// ---- URL 编码（查询词通常是中文/空格）----
static std::string url_encode(const std::string& q) {
  std::string o;
  char buf[8];
  for (unsigned char c : q) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else if (c == ' ') o += '+';
    else {
      snprintf(buf, sizeof(buf), "%%%02X", c);
      o += buf;
    }
  }
  return o;
}

// ---- HTML 内联标签剥离（<h2><strong>标题</strong></h2> → 标题）----
// maxOut=输出字节上限：畸形页的 <h2→</h2> 距离不受控（反爬页/JS 模板假块），
// 无上限会把数十 KB 灌进 std::string（>1KB 分配虽路由 PSRAM，但 PSRAM 满时
// 会回落内部堆——必须硬顶，审计 2026-12-21 P2）
static void strip_tags(const char* s, size_t n, std::string& out, size_t maxOut) {
  bool intag = false;
  for (size_t i = 0; i < n && out.size() < maxOut; i++) {
    char c = s[i];
    if (c == '<') { intag = true; continue; }
    if (c == '>') { intag = false; continue; }
    if (!intag) out += c;
  }
}

static void restore_entities(std::string& v) {
  auto repl = [&](const std::string& a, const std::string& b) {
    size_t p;
    while ((p = v.find(a)) != std::string::npos) v.replace(p, a.size(), b);
  };
  repl("&amp;", "&");
  repl("&lt;", "<");
  repl("&gt;", ">");
  repl("&quot;", "\"");
  repl("&#39;", "'");
}

// ---- 必应 HTML 结果解析：class="b_algo" 块 → <h2>标题</h2> + 摘要 ----
// 关键：h2/p 必须在**本结果块的 </li> 边界内**搜索——桌面版页面脚本区也含
// "b_algo" 字符串，无界搜索会捞到脚本噪声（实测'解析无结果'根因之一）
// 2026-10-11 质量修复（用户报"搜索不怎么准"，实测：条目截 220B 把关键数据切掉、
// 取首个 <p> 拿到站点简介而非答案、同条目重复、相关词条被排在末尾）：
//   ①摘要取块内**最长**的 <p>；②按标题去重；③条目预算 220→300B；
//   ④按 query 二字组覆盖率**相关优先排序**后再取前 maxHit 条
static const char* find_in(const char* from, const char* end, const char* needle, size_t n) {
  if (from >= end) return nullptr;
  return (const char*)memmem(from, (size_t)(end - from), needle, n);
}

static std::string extract_bing_items(const char* body, int len, const std::string& query,
                                      int maxHit, int maxLen) {
  struct Item { std::string text; float score; };
  std::vector<Item> items;
  std::vector<std::string> seenT;
  const char* p = body;
  const char* end = body + len;
  int scanned = 0;
  while (scanned < 24 && p < end) {       // 多扫几块（含卡片/广告），排序后取前 maxHit
    const char* algo = find_in(p, end, "b_algo", 6);
    if (!algo) break;
    p = algo + 6;
    scanned++;
    // 脚本区假 b_algo（页面 JS 模板里也含此串）：附近 3KB 内没有 <h2 直接跳过。
    // 老写法拿假块去算 blockEnd 会把扫描配额耗光（164KB 变体页实测"解析无结果"根因）
    const char* h2 = find_in(algo, end, "<h2", 3);
    if (!h2 || (h2 - algo) > 3000) continue;
    const char* blockEnd = find_in(h2, end, "</li>", 5);
    if (!blockEnd) blockEnd = end;          // 无闭合：以文末为界
    const char* h2e = find_in(h2, blockEnd, "</h2>", 5);
    // 假 <h2（脚本模板）到真 </h2> 距离 >4KB：非正常结果块，灌进解析只会
    // 产出垃圾长文本（strip_tags 有上限但垃圾本身无意义）——直接跳过
    if (!h2e || (h2e - h2) > 4096) continue;
    std::string title;
    strip_tags(h2, h2e - h2, title, 4096);
    restore_entities(title);
    // 摘要：块内最长的 <p>（首个常是站点简介；带数据的正文在后面的段落）
    std::string desc, cand;
    const char* sp = h2e;
    while (sp < blockEnd) {
      const char* pp = find_in(sp, blockEnd, "<p", 2);
      if (!pp) break;
      const char* pe = find_in(pp, blockEnd, "</p>", 4);
      if (!pe || (pe - pp) > 4096) break;
      cand.clear();
      strip_tags(pp, pe - pp, cand, 4096);
      if (cand.size() > desc.size()) desc = cand;
      sp = pe + 4;
    }
    restore_entities(desc);
    if (title.size() < 4 && desc.size() < 8) continue;
    if (title.size() >= 4) {               // 按标题去重（同条目常重复出现）
      bool dup = false;
      for (auto& t : seenT) if (t == title) { dup = true; break; }
      if (dup) continue;
      seenT.push_back(title);
    }
    std::string one = (title.size() >= 4 && desc.size() >= 8)
                          ? title + "：" + desc
                          : (title.size() >= 4 ? title : desc);
    if (one.size() < 4) continue;
    if (one.size() > 300) one = utf8_cut(one, 300);
    items.push_back({one, bigram_coverage(query, one)});   // query 命中度
  }
  if (items.empty()) return "";
  std::stable_sort(items.begin(), items.end(),
                   [](const Item& a, const Item& b) { return a.score > b.score; });
  std::string out;
  int hit = 0;
  for (auto& it : items) {
    if (hit >= maxHit) break;
    if (!out.empty()) out += "；";
    out += it.text;
    hit++;
    if ((int)out.size() > maxLen) break;
  }
  return sanitize_utf8(out);
}

std::string LaapSearch::search(const std::string& query, int maxHit, int maxLen) {
  // 跨任务单飞（原版 laapNetLock 同款）：协议任务（云端 web_search 工具）与
  // httpd 任务（面板 /api/websearch）可并发进入，撕裂 lastError 等成员 std::string
  // = 堆损坏/莫名重启。忙则降级"本次放弃"（不写 lastError——它正被持有者写）。
  if (!mux_.try_lock()) {
    ESP_LOGW(TAG, "搜索正忙（另一任务占用），本次放弃");
    return "";
  }
  std::lock_guard<std::mutex> g(mux_, std::adopt_lock);
  lastError.clear();
  // 堆门禁：内部堆最大块 < TLS 握手需求时不点火（软失败让云端降级回答）；
  // 日志带实际块值，便于随版本标定
  {
    uint32_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (blk < HEAP_FLOOR) {
      char e[48];
      snprintf(e, sizeof(e), "堆紧张，搜索跳过（最大块%uB）", (unsigned)blk);
      lastError = e;
      ESP_LOGW(TAG, "%s", lastError.c_str());
      return "";
    }
  }
  if (query.empty()) {
    lastError = "空查询";
    ESP_LOGW(TAG, "搜索被调但 query 为空（云端没按 schema 传参？）");
    return "";
  }
  // P1-3 日预算：超限返回说明文本（云端可读可转述，不是静默失败）。
  // 扣账放在全部门禁通过之后、实际发起 HTTP 之前——堆紧张/空查询的拒绝
  // 路径不得扣账（审计 2026-12-21 P1：旧位置门禁拒绝也扣，白烧当日额度）
  if (!search_budget_take()) {
    lastError = "今日搜索预算已用完";
    return "（搜索预算用完了，请改用自己的知识回答，明天再试检索。）";
  }
  std::string url = "https://cn.bing.com/search?q=" + url_encode(query) + "&mkt=zh-CN";
  // 响应缓冲放 PSRAM（64KB 大块不占内部堆——内部堆留给 TLS 握手；malloc 判空，
  // -fno-exceptions 下 string 大块分配失败是 abort）
  char* body = (char*)heap_caps_malloc(BODY_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (body == nullptr) body = (char*)malloc(BODY_MAX);   // 无 PSRAM 芯片的兜底
  if (body == nullptr) {
    lastError = "响应缓冲分配失败";
    ESP_LOGW(TAG, "%s", lastError.c_str());
    return "";
  }
  int bodyLen = 0;
  uint32_t t0 = now_ms();
  bool ok = http_get_buf(url, SEARCH_BUDGET_MS, body, BODY_MAX, bodyLen);
  // 必应间歇拒连（0x7002）：只对**快失败**（连接被拒，<1.5s）退避重试一次；
  // 慢超时（服务端挂起，吃满 8s）不重试——httpd 单任务会被长请求堵住，
  // 重试叠加会拖死整个面板（2026-12-20 实测：30s 级 handler 让面板 000）。
  // 最坏路径：1s 拒连 + 2s 等待 + 5s 预算 = 8s，与旧版持平。
  if (!ok && now_ms() - t0 < 1500) {
    ESP_LOGW(TAG, "首连快失败(%ums)，2s 后重试一次", (unsigned)(now_ms() - t0));
    vTaskDelay(pdMS_TO_TICKS(2000));
    ok = http_get_buf(url, 5000, body, BODY_MAX, bodyLen);
  } else if (!ok) {
    ESP_LOGW(TAG, "首连慢超时(%ums)，不重试（防堵 httpd）", (unsigned)(now_ms() - t0));
  }
  std::string out;
  if (ok && memmem(body, bodyLen, "b_algo", 6) != nullptr) {
    out = extract_bing_items(body, bodyLen, query, maxHit, maxLen);
    if (out.empty()) {
      char e[64];
      snprintf(e, sizeof(e), "解析无结果（%dB）", bodyLen);
      lastError = e;
    }
  } else if (ok) {
    char e[64];
    snprintf(e, sizeof(e), "无结果块（反爬页？%dB）", bodyLen);
    lastError = e;
  } else
    lastError = "搜索页获取失败";
  // 失败诊断：把页面头部 180B（可打印化）留给串口——区分"反爬页/重定向变体/布局变化"
  // （必须在 free(body) 之前取样）
  std::string head;
  if (out.empty()) {
    int hl = bodyLen < 180 ? bodyLen : 180;
    head.reserve((size_t)hl);
    for (int i = 0; i < hl; i++) {
      char c = body[i];
      head += (c >= 0x20 && c != 0x7F) ? c : '.';
    }
  }
  free(body);
  if (out.empty()) ESP_LOGW(TAG, "%s | 页头: %s", lastError.c_str(), head.c_str());
  else ESP_LOGI(TAG, "搜索「%s」→ %uB", query.c_str(), (unsigned)out.size());
  // 出口统一裁剪（每条 ≤300B 但分隔符+条目数会让总长超 maxLen 一条的量——
  // 与 searchPapers 同口径，审计 2026-12-21 P2）
  if ((int)out.size() > maxLen) out = utf8_cut(out, maxLen);
  return out;
}

// ================= 学术检索（Crossref，免密钥零配额）=================
// 分流语义：学习/理论/原理类目标走这里；新闻/时事先用 web_search。
// 输出每篇：标题（一作 年份）→ 摘要节选 → DOI，预算 900B。
std::string LaapSearch::searchPapers(const std::string& query, int maxPapers, int maxLen) {
  if (query.empty()) return "";
  if (!mux_.try_lock()) {
    ESP_LOGW(TAG, "论文检索正忙（另一任务占用），本次放弃");
    return "";
  }
  std::lock_guard<std::mutex> g(mux_, std::adopt_lock);
  lastError.clear();
  // 堆门禁（与 search 同款，审计 2026-12-21 P2）：内部堆最大块 < TLS 握手需求
  // 时不点火；低堆路径返回可读降级文本语义（空串+lastError），不扣预算
  {
    uint32_t blk = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (blk < HEAP_FLOOR) {
      char e[80];
      snprintf(e, sizeof(e), "堆紧张，论文检索跳过（最大块%uB）", (unsigned)blk);
      lastError = e;
      ESP_LOGW(TAG, "%s", lastError.c_str());
      return "";
    }
  }
  // P1-3 日预算（与 web_search 同账本）
  if (!search_budget_take()) {
    lastError = "今日搜索预算已用完";
    return "（检索预算用完了，请改用自己的知识回答，明天再试。）";
  }
  if (maxPapers < 1) maxPapers = 3;
  if (maxPapers > 5) maxPapers = 5;
  std::string url = "https://api.crossref.org/works?query=" + url_encode(query) +
                    "&rows=" + std::to_string(maxPapers) +
                    "&select=title,author,published,abstract,DOI&sort=relevance";
  // 3 篇+摘要的 JSON 约 6~15KB：PSRAM 缓冲（内部堆留给 TLS 握手）
  const int BODY = 48000;
  char* body = (char*)heap_caps_malloc(BODY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (body == nullptr) body = (char*)malloc(BODY);
  if (body == nullptr) {
    lastError = "响应缓冲分配失败";
    ESP_LOGW(TAG, "%s", lastError.c_str());
    return "";
  }
  int bodyLen = 0;
  uint32_t t0 = now_ms();
  bool ok = http_get_buf(url, SEARCH_BUDGET_MS, body, BODY, bodyLen);
  if (!ok && now_ms() - t0 < 1500) {   // 只对快失败重试（同 search 的防堵策略）
    ESP_LOGW(TAG, "Crossref 首连快失败，2s 后重试一次");
    vTaskDelay(pdMS_TO_TICKS(2000));
    ok = http_get_buf(url, 5000, body, BODY, bodyLen);
  }
  std::string out;
  if (ok) {
    cJSON* root = cJSON_ParseWithLength(body, (size_t)bodyLen);
    if (root != nullptr) {
      cJSON* msg = cJSON_GetObjectItem(root, "message");
      cJSON* items = msg ? cJSON_GetObjectItem(msg, "items") : nullptr;
      int n = 0;
      cJSON* it = nullptr;
      cJSON_ArrayForEach(it, items) {
        if (n >= maxPapers || out.size() >= (size_t)maxLen) break;
        std::string title;
        cJSON* tarr = cJSON_GetObjectItem(it, "title");
        if (cJSON_IsArray(tarr)) {
          cJSON* t0 = cJSON_GetArrayItem(tarr, 0);
          if (cJSON_IsString(t0) && t0->valuestring) title = t0->valuestring;
        }
        if (title.empty()) continue;
        std::string who;
        cJSON* aarr = cJSON_GetObjectItem(it, "author");
        if (cJSON_IsArray(aarr)) {
          cJSON* a0 = cJSON_GetArrayItem(aarr, 0);
          if (cJSON_IsObject(a0)) {
            cJSON* fam = cJSON_GetObjectItem(a0, "family");
            if (cJSON_IsString(fam) && fam->valuestring) who = fam->valuestring;
          }
        }
        int year = 0;
        cJSON* pub = cJSON_GetObjectItem(it, "published");
        if (cJSON_IsObject(pub)) {
          cJSON* dp = cJSON_GetObjectItem(pub, "date-parts");
          if (cJSON_IsArray(dp)) {
            cJSON* d0 = cJSON_GetArrayItem(dp, 0);
            if (cJSON_IsArray(d0)) {
              cJSON* y = cJSON_GetArrayItem(d0, 0);
              if (cJSON_IsNumber(y)) year = y->valueint;
            }
          }
        }
        std::string abs;
        cJSON* ab = cJSON_GetObjectItem(it, "abstract");
        if (cJSON_IsString(ab) && ab->valuestring) {
          // JATS XML 标签剥除（<jats:p>…</jats:p> 等只留正文）；8KB 硬顶防超长
          // 摘要在内部堆拼大串（最终只用 220B，多剥无益）
          std::string clean;
          bool inTag = false;
          for (const char* p = ab->valuestring; *p && clean.size() < 8192; p++) {
            if (*p == '<') inTag = true;
            else if (*p == '>') inTag = false;
            else if (!inTag) clean += *p;
          }
          abs = sanitize_utf8(clean);
        }
        std::string doi;
        cJSON* d = cJSON_GetObjectItem(it, "DOI");
        if (cJSON_IsString(d) && d->valuestring) doi = d->valuestring;
        n++;
        out += "【论文" + std::to_string(n) + "】" + utf8_cut(sanitize_utf8(title), 120);
        out += "（" + utf8_cut(sanitize_utf8(who), 20);
        if (year) out += " " + std::to_string(year);
        out += "）";
        if (!abs.empty()) out += "\n摘要：" + utf8_cut(abs, 220);
        if (!doi.empty()) out += "\nDOI:" + utf8_cut(doi, 60);
        out += "\n";
      }
      cJSON_Delete(root);
      if (out.empty()) lastError = "Crossref 无结果";
    } else {
      lastError = "Crossref JSON 解析失败";
    }
  } else {
    lastError = "Crossref 连接失败";
  }
  free(body);
  if (out.empty()) {
    ESP_LOGW(TAG, "论文检索「%s」失败：%s", query.c_str(), lastError.c_str());
    return "";
  }
  if ((int)out.size() > maxLen) out = utf8_cut(out, maxLen);
  ESP_LOGI(TAG, "论文检索「%s」→ %uB", query.c_str(), (unsigned)out.size());
  return out;
}

}  // namespace laap
