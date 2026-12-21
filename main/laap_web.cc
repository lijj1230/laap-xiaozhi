// ============================================================
// LAAP 局域网 Web 面板（main 侧粘合层，与 laap_mcp_tools 同定位）
//   http://<设备IP>:8080 —— 状态 / 需求 / 实时内存 / NVS 节奏配置 /
//   记忆搜索 / 设备联网搜索 / 最近记忆 / 技能·规则·目标
// 端口 8080：配网模式（WifiConfigurationAp）独占 80，避开冲突
// 线程契约：全部走 laap_life/记忆的只读快照或既有 MCP 同款接口；
//   配置写与 consciousness.tune 同路径（cfg + NVS，字段级原子读）
// ============================================================
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cctype>
#include <string>

#include "laap_config.h"
#include "laap_life.h"
#include "laap_memory.h"
#include "laap_skills.h"
#include "laap_rules.h"
#include "laap_cognition.h"
#include "laap_search.h"
#include "laap_snap.h"
#include "laap_util.h"

#include "application.h"
#include "wifi_manager.h"

#define TAG "laap_web"

static httpd_handle_t s_server = nullptr;

// ---------------- 页面（纯内联，无外网依赖） ----------------
static const char* PAGE_HTML = R"HTML(<!doctype html><html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Aris · 状态面板</title><style>
:root{--bg:#0f1115;--card:#181b21;--line:#262a33;--fg:#e8eaf0;--dim:#8b93a3;--accent:#6b9dff;--ok:#5fd08a;--warn:#f0b34e}
*{box-sizing:border-box}
body{margin:0;background:var(--bg);color:var(--fg);font:14px/1.55 system-ui,-apple-system,"PingFang SC",sans-serif}
.wrap{max-width:960px;margin:0 auto;padding:20px 16px 44px}
header{display:flex;align-items:baseline;gap:12px;flex-wrap:wrap;margin:4px 0 16px}
h1{font-size:22px;margin:0;font-weight:600}
.sub{color:var(--dim);font-size:13px}
.grid{display:grid;grid-template-columns:1fr;gap:12px}
@media(min-width:780px){.grid{grid-template-columns:1fr 1fr}.card.wide{grid-column:1/-1}}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px 16px}
h2{font-size:12.5px;margin:0 0 10px;color:var(--dim);font-weight:600;letter-spacing:1px}
.pills{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:10px}
.pill{background:#222733;border:1px solid var(--line);border-radius:999px;padding:2px 10px;font-size:12.5px}
.pill b{color:var(--accent);font-weight:600;font-variant-numeric:tabular-nums}
.row{display:flex;justify-content:space-between;gap:10px;padding:5px 0;border-bottom:1px solid var(--line);font-size:13.5px}
.row:last-child{border:none}
.row .k{color:var(--dim);white-space:nowrap}
.row .v{text-align:right;font-variant-numeric:tabular-nums;word-break:break-all}
.row.blk{display:block}.row.blk .v{text-align:left;line-height:1.5;margin-top:2px}
.meter{display:grid;grid-template-columns:60px 1fr 52px;align-items:center;gap:8px;padding:4px 0;font-size:13px}
.meter .l{color:var(--dim)}
.meter .n{text-align:right;font-variant-numeric:tabular-nums;color:#c9cfda}
.bar{background:#222733;border-radius:6px;height:9px;overflow:hidden}
.bar>i{display:block;height:100%;border-radius:6px}
.actions{display:flex;gap:8px;align-items:center;margin-top:10px;flex-wrap:wrap}
button{background:var(--accent);border:0;color:#0b0d11;font-weight:600;border-radius:9px;padding:8px 14px;font-size:13.5px;cursor:pointer}
button.ghost{background:transparent;border:1px solid var(--line);color:var(--fg)}
input{background:#12141a;border:1px solid var(--line);color:var(--fg);border-radius:9px;padding:8px 11px;font-size:13.5px;min-width:0}
.cfg{display:grid;grid-template-columns:1fr 1fr;gap:8px 16px}
.cfg label{display:flex;justify-content:space-between;align-items:center;gap:8px;color:var(--dim);font-size:13px}
.cfg input{width:76px;text-align:right}
pre{white-space:pre-wrap;word-break:break-all;font-size:12.5px;line-height:1.5;max-height:300px;overflow:auto;margin:8px 0 0;color:#c9cfda}
.ok{color:var(--ok);font-size:13px}
</style></head><body><div class="wrap">
<header><h1>✨ Aris</h1><div class="sub" id="sub"></div></header>
<div class="grid">
<section class="card"><h2>状态</h2><div class="pills" id="pills"></div><div id="status"></div></section>
<section class="card"><h2>需求</h2><div id="needs"></div>
<div id="phys" style="margin-top:8px"></div></section>
<section class="card"><h2>实时内存</h2><div id="heap"></div></section>
<section class="card"><h2>配置（NVS · 与语音调参同源）</h2><div class="cfg" id="cfg"></div>
<div class="actions"><button onclick="saveCfg()">保存</button><span id="cfgmsg" class="ok"></span></div></section>
<section class="card wide"><h2>搜索</h2>
<div class="actions"><input id="q" placeholder="关键词…" style="flex:1"><button onclick="doSearch()">搜记忆</button><button class="ghost" onclick="doWebSearch()">搜网络（设备）</button><button class="ghost" onclick="doPaperSearch()">搜论文（设备）</button></div>
<pre id="mres"></pre></section>
<section class="card wide"><h2>目标板与提案</h2>
<div id="board" style="font-size:13px;line-height:1.6;color:#c9cfda;white-space:pre-wrap"></div>
<div id="props" style="font-size:13px;line-height:1.6;margin-top:6px"></div>
<div class="actions"><button onclick="acceptProp()">接受最新提案</button><button class="ghost" onclick="dropProp()">删最新提案</button><button class="ghost" onclick="clearProps()">清空全部提案</button><span id="propmsg" class="ok"></span></div></section>
<section class="card wide"><h2>最近记忆（对话 / 事件 / 看见）</h2><pre id="chat"></pre></section>
<section class="card wide"><h2>技能 · 规则</h2><pre id="prompt"></pre></section>
<section class="card wide"><h2>固件更新（本地上传，无需电脑）</h2>
<div class="actions"><input id="fwfile" type="file" accept=".bin" style="flex:1"><button onclick="upOta()">上传并刷写</button><span id="otamsg" class="ok"></span></div>
<div style="font-size:12px;color:#8b93a3;margin-top:4px">选 .bin → 流式写入备用分区 → 镜像校验通过才切分区并重启；失败不影响当前固件</div>
</section>
</div></div>
<script>
const $=id=>document.getElementById(id);
const esc=t=>String(t??'').replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));
const MOOD={happy:'😊 开心',curious:'🤔 好奇',calm:'😌 平静',excited:'✨ 兴奋',lonely:'😔 孤独',anxious:'😟 焦虑',tired:'😪 疲惫'};
async function j(u,o){const r=await fetch(u,o);return await r.text()}
async function upOta(){
  const f=$('fwfile').files[0];
  if(!f){$('otamsg').textContent='先选 .bin 文件';return}
  if(!confirm('刷写 '+f.name+'（'+(f.size/1048576).toFixed(2)+'MB）？校验通过后设备自动重启'))return;
  $('otamsg').textContent='上传烧写中…（约半分钟，勿断开 WiFi）';
  try{
    const r=await fetch('/api/ota?size='+f.size,{method:'POST',body:f});
    $('otamsg').textContent=await r.text();
  }catch(e){$('otamsg').textContent='失败：'+e}
}
function row(k,v){const lv=esc(v);return lv.length>14
 ?'<div class="row blk"><span class="k">'+esc(k)+'</span><span class="v">'+lv+'</span></div>'
 :'<div class="row"><span class="k">'+esc(k)+'</span><span class="v">'+lv+'</span></div>'}
function meter(l,p,n,c){return '<div class="meter"><span class="l">'+l+'</span><div class="bar"><i style="width:'+Math.max(0,Math.min(100,p))+'%;background:'+(c||'var(--accent)')+'"></i></div><span class="n">'+n+'</span></div>'}
function renderStatus(s){try{s=JSON.parse(s)}catch(e){$('status').textContent=s;return}
 $('sub').textContent=(s.ip||'')+' · 设备 '+(s.time=='known'?(s.hour+' 时'):'时间未同步')+' · 已运行 '+s.uptime_h+' h';
 $('pills').innerHTML='<span class="pill">'+esc(MOOD[s.mood]||s.mood||'—')+'</span>'
  +'<span class="pill">目标 <b>'+esc(s.goal||'—')+'</b></span>'
  +'<span class="pill">信任 <b>'+s.trust+'</b></span>'
  +'<span class="pill">世代 <b>G'+s.generation+'</b></span>'
  +'<span class="pill">记忆 <b>'+s.memory_count+'</b> 条</span>'
  +'<span class="pill">独处 <b>'+s.alone_min+'</b> m</span>';
 let h='';
 h+=row('体温',s.body_temp?s.body_temp+' °C':'—（传感器不可用）');
 h+=row('运动 / 紧张',s.motion+' / '+s.body_strain);
 h+=row('信号',s.wifi_rssi+' dBm');
 if(s.last_seen)h+=row('最近看见',s.last_seen+(s.last_seen_min!=null?'（'+s.last_seen_min+' 分钟前）':''));
 if(s.cloud_emotion)h+=row('云情绪',s.cloud_emotion);
 if(s.broadcast)h+=row('此刻注意',s.broadcast);
 if(s.pending_say)h+=row('待说心声',s.pending_say);
 if(s.rhythm)h+=row('节奏',s.rhythm);
 $('status').innerHTML=h;
 // 目标板与提案（2026-12-20：此前只存在于 /api/status 原始 JSON，面板不可见）
 $('board').textContent=s.goal_board||'（目标板为空）';
 $('props').innerHTML=s.goal_proposals
  ?'<span style="color:var(--accent)">待确认提案：</span>'+esc(s.goal_proposals)
  :'<span style="color:var(--dim)">（没有待确认的提案）</span>';
 const n=s.needs||{};
 const cols={energy:'#f0b34e',curiosity:'#b58cff',social:'#ff8fb1',security:'#6b9dff',expression:'#5fd08a'};
 const labs={energy:'能量',curiosity:'好奇',social:'社交',security:'安全',expression:'表达'};
 let hb='';for(const k of['energy','curiosity','social','security','expression']){const p=Math.round((n[k]||0)*100);hb+=meter(labs[k],p,p+'%',cols[k])}
 $('needs').innerHTML=hb}
async function loadStatus(){renderStatus(await j('/api/status'))}
function renderHeap(s){
 const fi=s.heap_int_kb, lg=s.heap_int_largest_kb, mn=s.heap_int_min_kb, ps=s.psram_free_kb, tot=s.free_heap_kb;
 let h='';
 h+=meter('内部空闲',fi/200*100,fi+' KB',fi<40?'var(--warn)':'var(--ok)');
 h+=meter('最大连续',lg/200*100,lg+' KB',lg<25?'var(--warn)':'var(--accent)');
 h+=meter('历史最低',mn/200*100,mn+' KB','var(--dim)');
 h+=meter('PSRAM',ps/8192*100,(ps/1024).toFixed(1)+' MB','#7d8cff');
 h+=meter('总空闲',tot/10240*100,(tot/1024).toFixed(1)+' MB','var(--accent)');
 h+=row('碎片度（最大块/空闲）',fi?Math.round(lg/fi*100)+'%':'—');
 $('heap').innerHTML=h}
async function loadHeap(){const s=JSON.parse(await j('/api/status'));renderHeap(s)}
async function loadCfg(){const c=JSON.parse(await j('/api/config'));let h='';
 for(const[k,lab]of[['express_cd_min','表达冷却（分）'],['idle_silence_min','内省静默（分）'],['idle_every_min','内省间隔（分）'],['quiet_start','静音窗起（时）'],['quiet_end','静音窗止（时）'],['screen_off_min','息屏（分）']])
  h+='<label>'+lab+'<input id="c_'+k+'" type="number" value="'+c[k]+'"></label>';
 $('cfg').innerHTML=h}
async function saveCfg(){const fd=new URLSearchParams();
 for(const k of['express_cd_min','idle_silence_min','idle_every_min','quiet_start','quiet_end','screen_off_min'])fd.append(k,$('c_'+k).value);
 await j('/api/config',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:fd});
 $('cfgmsg').textContent='已保存';setTimeout(()=>$('cfgmsg').textContent='',2000);loadStatus()}
async function doSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='搜索中…';
 try{$('mres').textContent='【记忆】'+ (JSON.parse(await j('/api/memory?q='+encodeURIComponent(q))).text||'（无结果）')}catch(e){$('mres').textContent='搜索失败'}}
async function doWebSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='设备联网搜索中（最多 8 秒）…';
 try{$('mres').textContent='【网络】'+JSON.parse(await j('/api/websearch?q='+encodeURIComponent(q))).text}catch(e){$('mres').textContent='搜索失败'}}
async function doPaperSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='设备论文检索中（Crossref，最多 8 秒；建议英文关键词）…';
 try{$('mres').textContent='【论文】'+JSON.parse(await j('/api/papersearch?q='+encodeURIComponent(q))).text}catch(e){$('mres').textContent='检索失败'}}
async function acceptProp(){try{const r=JSON.parse(await j('/api/proposals?accept=1',{method:'POST'}));$('propmsg').textContent=r.done?'已入目标板：'+r.accepted:'（没有可接受的提案）';loadStatus();setTimeout(()=>$('propmsg').textContent='',3000)}catch(e){$('propmsg').textContent='失败'}}
async function dropProp(){try{await j('/api/proposals?drop=1',{method:'POST'});$('propmsg').textContent='已删最新';loadStatus();setTimeout(()=>$('propmsg').textContent='',2000)}catch(e){$('propmsg').textContent='失败'}}
async function clearProps(){try{await j('/api/proposals?clear=1',{method:'POST'});$('propmsg').textContent='已清空';loadStatus();setTimeout(()=>$('propmsg').textContent='',2000)}catch(e){$('propmsg').textContent='失败'}}
async function loadChat(){try{const t=JSON.parse(await j('/api/chat?n=120')).text;
 // 倒序展示：最新在最上面（行首是 "12. {...}"，按行号降序重排）
 const rows=t.split('\n').filter(Boolean).reverse();
 $('chat').textContent=rows.join('\n')}catch(e){}}
async function loadPrompt(){try{$('prompt').textContent=JSON.parse(await j('/api/prompt')).text||'（还没有教过技能/规则/目标）'}catch(e){}}
function tick(){loadStatus();loadHeap()}
tick();loadCfg();loadChat();loadPrompt();setInterval(tick,5000);
</script></body></html>)HTML";

// ---------------- 工具 ----------------
static esp_err_t send_json(httpd_req_t* req, const std::string& body) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, body.c_str(), body.size());
}

static std::string json_str_field(const std::string& s) {
  return std::string("{\"text\":\"") + laap::json_escape(s) + "\"}";
}

static bool url_get(httpd_req_t* req, const char* key, char* out, size_t n) {
  char qbuf[512];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) return false;
  if (httpd_query_key_value(qbuf, key, out, n) != ESP_OK) return false;
  // esp_http_server 不解码百分号：中文查询词会以 %E4%BB%8A 原样到达
  // （不解码=二次编码搜出乱结果，实测；+ 号同按空格还原）
  char* o = out;
  for (char* p = out; *p; p++) {
    if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
      auto hex = [](char c) -> int {
        return (c >= '0' && c <= '9') ? c - '0' : (tolower((unsigned char)c) - 'a' + 10);
      };
      *o++ = (char)(hex(p[1]) * 16 + hex(p[2]));
      p += 2;
    } else if (*p == '+') {
      *o++ = ' ';
    } else {
      *o++ = *p;
    }
  }
  *o = 0;
  return true;
}

static void apply_cfg_field(const char* key, long v) {
  if (strcmp(key, "express_cd_min") == 0) laap::cfg.expressCdMin = (uint32_t)(v < 0 ? 0 : v > 240 ? 240 : v);
  else if (strcmp(key, "idle_silence_min") == 0) laap::cfg.idleSilenceMin = (uint32_t)(v < 0 ? 0 : v > 1440 ? 1440 : v);
  else if (strcmp(key, "idle_every_min") == 0) laap::cfg.idleEveryMin = (uint32_t)(v < 0 ? 0 : v > 1440 ? 1440 : v);
  else if (strcmp(key, "quiet_start") == 0) laap::cfg.quietStart = (int)(v < 0 ? 0 : v > 23 ? 23 : v);
  else if (strcmp(key, "quiet_end") == 0) laap::cfg.quietEnd = (int)(v < 0 ? 0 : v > 23 ? 23 : v);
  else if (strcmp(key, "screen_off_min") == 0) laap::cfg.screenOffMin = (uint32_t)(v < 0 ? 0 : v > 240 ? 240 : v);
}

static std::string cfg_json() {
  char buf[256];
  snprintf(buf, sizeof(buf),
           "{\"express_cd_min\":%u,\"idle_silence_min\":%u,\"idle_every_min\":%u,"
           "\"quiet_start\":%d,\"quiet_end\":%d,\"screen_off_min\":%u}",
           (unsigned)laap::cfg.expressCdMin, (unsigned)laap::cfg.idleSilenceMin,
           (unsigned)laap::cfg.idleEveryMin, laap::cfg.quietStart, laap::cfg.quietEnd,
           (unsigned)laap::cfg.screenOffMin);
  return std::string(buf);
}

// ---------------- 路由 ----------------
static esp_err_t h_index(httpd_req_t* req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_status(httpd_req_t* req) {
  std::string s = laap::life_status_snapshot();
  std::string ip = WifiManager::GetInstance().GetIpAddress();
  if (!ip.empty() && s.size() > 1 && s.back() == '}') {
    s.pop_back();
    s += ",\"ip\":\"" + ip + "\"}";
  }
  // 设备状态（面板轮询用：idle/listening/speaking/connecting）
  const char* st = "unknown";
  switch (Application::GetInstance().GetDeviceState()) {
    case kDeviceStateIdle:       st = "idle"; break;
    case kDeviceStateListening:  st = "listening"; break;
    case kDeviceStateSpeaking:   st = "speaking"; break;
    case kDeviceStateConnecting: st = "connecting"; break;
    case kDeviceStateActivating: st = "activating"; break;
    case kDeviceStateStarting:   st = "starting"; break;
    case kDeviceStateNotifying:  st = "notifying"; break;
    case kDeviceStateUpgrading:  st = "upgrading"; break;
    default: break;
  }
  if (s.size() > 1 && s.back() == '}') {
    s.pop_back();
    s += ",\"device_state\":\"" + std::string(st) + "\"}";
  }
  return send_json(req, s);
}

static esp_err_t h_chat(httpd_req_t* req) {
  // n 可调（默认 80）：长对话高峰一轮就有 9+ 条，30 条只够看两三轮
  char nbuf[16] = {0};
  int n = 80;
  if (httpd_req_get_url_query_str(req, nbuf, sizeof(nbuf)) == ESP_OK) {
    char v[12] = {0};
    if (httpd_query_key_value(nbuf, "n", v, sizeof(v)) == ESP_OK)
      n = atoi(v) > 0 ? atoi(v) : 80;
  }
  if (n > 300) n = 300;
  return send_json(req, json_str_field(laap::memory.episodicNumberedTail(n)));
}

static esp_err_t h_memory(httpd_req_t* req) {
  char q[160] = {0};
  if (!url_get(req, "q", q, sizeof(q)) || q[0] == 0)
    return send_json(req, std::string("{\"text\":\"（缺少 q 参数）\"}"));
  std::string hit = laap::life_recall(q, 500);
  // 搜记忆是关键词精确匹配：旧条目可能已被权重淘汰（300 条上限），
  // 提示换词或改用论文/网络搜索（2026-12-20 用户反馈"搜索会失败"）
  return send_json(req, json_str_field(
      hit.empty() ? "（记忆里没有找到：关键词是精确匹配，旧条目可能已按权重淘汰——换个词，"
                    "或用「搜论文/搜网络」）" : hit));
}

static esp_err_t h_websearch(httpd_req_t* req) {
  char q[160] = {0};
  if (!url_get(req, "q", q, sizeof(q)) || q[0] == 0)
    return send_json(req, std::string("{\"text\":\"（缺少 q 参数）\"}"));
  // 面板在线测设备搜索（与 self.web_search 同源；httpd 任务上下文，8s 预算）
  std::string hit = laap::laapSearch.search(q);
  return send_json(req, json_str_field(hit.empty() ? "（无结果或网络暂不可用）" : hit));
}

static esp_err_t h_papersearch(httpd_req_t* req) {
  char q[160] = {0};
  if (!url_get(req, "q", q, sizeof(q)) || q[0] == 0)
    return send_json(req, std::string("{\"text\":\"（缺少 q 参数）\"}"));
  // 面板在线测学术检索（与 self.paper_search 同源；Crossref 8s 预算）
  std::string hit = laap::laapSearch.searchPapers(q);
  return send_json(req, json_str_field(hit.empty() ? "（无结果或 Crossref 暂不可用）" : hit));
}

static esp_err_t h_prompt(httpd_req_t* req) {
  // 只返回技能+规则（2026-12-20：目标此前在这里出现两次——intentsLine +
  // goalContext——与"目标板与提案"卡片重复。目标统一由 /api/status 的
  // goal_board 提供，面板目标板卡片渲染）
  std::string out;
  std::string sk = laap::skills.promptLine();
  if (!sk.empty()) out += sk;
  std::string rl = laap::rules.promptLine();
  if (!rl.empty()) out += (out.empty() ? "" : "\n") + rl;
  return send_json(req, json_str_field(out));
}

static esp_err_t h_cfg_get(httpd_req_t* req) { return send_json(req, cfg_json()); }

static esp_err_t h_cfg_post(httpd_req_t* req) {
  static const char* keys[] = {"express_cd_min",  "idle_silence_min", "idle_every_min",
                               "quiet_start",      "quiet_end",        "screen_off_min"};
  // 请求体只能读一次：先整读进缓冲，再逐个键解析（逐键 recv=第 2 键起拿到空 body，实测踩坑）
  // 单次 recv 可能只返回部分 body（慢客户端/分片）：循环读满 content_len
  char buf[512];
  int len = 0;
  int remaining = req->content_len;
  if (remaining > (int)sizeof(buf) - 1) remaining = (int)sizeof(buf) - 1;
  while (len < remaining) {
    int r = httpd_req_recv(req, buf + len, remaining - len);
    if (r <= 0) break;   // 超时/无数据（HTTPD_SOCK_ERR_TIMEOUT）：用已读到的部分
    len += r;
  }
  bool any = false;
  if (len > 0) {
    buf[len] = 0;
    for (auto k : keys) {
      char v[16] = {0};
      if (httpd_query_key_value(buf, k, v, sizeof(v)) == ESP_OK && v[0]) {
        apply_cfg_field(k, strtol(v, nullptr, 10));
        any = true;
      }
    }
  }
  if (any && !laap::cfg.save()) ESP_LOGW(TAG, "NVS 写失败（本次有效，重启还原）");
  ESP_LOGI(TAG, "Web 面板改配置：%s", cfg_json().c_str());
  return send_json(req, cfg_json());
}

// POST /api/rules：PC 直写行为规则（语音训练超长被截断时的兜底通道）。
// body=规则文本（可多行，一行一条）；走 rules.apply 合并语义——相似行就地更新、
// 新行追加、满 6 条替换最相近一条，绝不删未涉及项。返回当前完整规则表。
// body 超出钳位上限时残余必须读干净——keep-alive 下残留字节会被 httpd 当
// 下一个请求解析（2026-12-21 审计 P2）
static void drain_body(httpd_req_t* req, int alreadyRead) {
  char buf[256];
  int64_t remaining = (int64_t)req->content_len - alreadyRead;
  while (remaining > 0) {
    int r = httpd_req_recv(req, buf,
                           remaining > (int)sizeof(buf) ? (int)sizeof(buf) : (int)remaining);
    if (r <= 0) break;
    remaining -= r;
  }
}

static esp_err_t h_rules_post(httpd_req_t* req) {
  std::string body;
  int remaining = req->content_len;
  bool clamped = false;
  if (remaining > 1500) { remaining = 1500; clamped = true; }   // 规则表上限 6×160B，留足余量
  char buf[256];
  while (remaining > 0) {
    int r = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
    if (r <= 0) break;
    body.append(buf, r);
    remaining -= r;
  }
  if (clamped) drain_body(req, 1500);
  if (body.empty()) {
    // 无 body + ?clear=1：整表清空（规则被语音截断写坏时的急救通道）
    char q[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "clear", q, sizeof(q)) == ESP_OK) {
      laap::rules.clear();
      ESP_LOGW(TAG, "面板清空规则表");
      return send_json(req, "{\"ok\":true,\"text\":\"\"}");
    }
    return send_json(req, "{\"error\":\"empty body\"}");
  }
  // x-www-form-urlencoded 或裸文本都收：裸文本直接用；表单则取 rules= 值
  std::string rulesText = body;
  size_t rp = body.find("rules=");
  if (rp != std::string::npos) {
    rulesText = body.substr(rp + 6);
    // 简单 URL 解码（%XX 与 +）
    std::string dec;
    auto hex = [](char c) -> int {
      return (c >= '0' && c <= '9') ? c - '0' : (tolower((unsigned char)c) - 'a' + 10);
    };
    for (size_t i = 0; i < rulesText.size(); i++) {
      if (rulesText[i] == '%' && i + 2 < rulesText.size() &&
          isxdigit((unsigned char)rulesText[i + 1]) && isxdigit((unsigned char)rulesText[i + 2])) {
        dec += (char)(hex(rulesText[i + 1]) * 16 + hex(rulesText[i + 2]));
        i += 2;
      } else if (rulesText[i] == '+')
        dec += ' ';
      else
        dec += rulesText[i];
    }
    rulesText = dec;
  }
  bool ok = laap::rules.apply(rulesText);
  // 返回完整规则表（JSON 里 text 字段），供 PC 端核对
  std::string cur = laap::rules.text();
  std::string out = ok ? "{\"ok\":true,\"text\":\"" : "{\"ok\":false,\"text\":\"";
  out += laap::json_escape(cur);
  out += "\"}";
  ESP_LOGI(TAG, "面板直写规则（%s，%uB）", ok ? "已更新" : "无变化",
           (unsigned)rulesText.size());
  return send_json(req, out);
}

// POST /api/skills：PC 直教口令技能（语音训练截断时的兜底通道）。
// body 每行一条「触发词|指令」（触发词 2~10 字、指令 ≤30 字，超限设备侧截断）；
// teach 自带互斥锁（含 httpd 并发场景），同触发词=覆盖，满 12 条淘汰最冷。
// 返回当前完整技能表。
static esp_err_t h_skills_post(httpd_req_t* req) {
  std::string body;
  int remaining = req->content_len;
  bool clamped = false;
  if (remaining > 1500) { remaining = 1500; clamped = true; }
  char buf[256];
  while (remaining > 0) {
    int r = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
    if (r <= 0) break;
    body.append(buf, r);
    remaining -= r;
  }
  if (clamped) drain_body(req, 1500);
  if (body.empty()) return send_json(req, "{\"error\":\"empty body\"}");
  int n = 0;
  size_t pos = 0;
  while (pos <= body.size()) {
    size_t nl = body.find('\n', pos);
    std::string ln = (nl == std::string::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
    if (nl == std::string::npos) pos = body.size() + 1;
    else pos = nl + 1;
    size_t bar = ln.find('|');
    if (bar == std::string::npos || bar == 0) continue;
    if (laap::skills.teach(ln.substr(0, bar), ln.substr(bar + 1))) n++;
  }
  std::string out = "{\"ok\":true,\"taught\":" + std::to_string(n) +
                    ",\"text\":\"" + laap::json_escape(laap::skills.text()) + "\"}";
  ESP_LOGI(TAG, "面板直教技能：%d 条", n);
  return send_json(req, out);
}

// POST /api/proposals?clear=1|drop=1|accept=1：PC 侧处理目标提案
// （accept=最新提案入目标板；drop=删最新；clear=清空。语音有同效口令）
static esp_err_t h_proposals_post(httpd_req_t* req) {
  char q[64] = {0};
  int done = -1;
  std::string accepted;
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char v[8] = {0};
    if (httpd_query_key_value(q, "clear", v, sizeof(v)) == ESP_OK) {
      done = laap::mind.clearProposals();
    } else if (httpd_query_key_value(q, "drop", v, sizeof(v)) == ESP_OK) {
      std::string pt;
      done = laap::mind.dropLatestProposal(&pt) ? 1 : 0;
    } else if (httpd_query_key_value(q, "accept", v, sizeof(v)) == ESP_OK) {
      done = laap::mind.acceptLatestProposal(&accepted, (uint32_t)time(nullptr)) ? 1 : 0;
    }
  }
  if (done < 0) return send_json(req, "{\"error\":\"use ?clear=1|drop=1|accept=1\"}");
  std::string out = "{\"ok\":true,\"done\":" + std::to_string(done) +
                    ",\"accepted\":\"" + laap::json_escape(accepted) +
                    "\",\"left\":\"" + laap::json_escape(laap::mind.proposalsLine()) + "\"}";
  ESP_LOGI(TAG, "面板处理提案：done=%d accepted=%s", done, accepted.c_str());
  return send_json(req, out);
}

// GET /api/snapshots：自我快照清单；POST /api/snapshots?restore=<全局序号>：
// 恢复到快照（0=semantic v1 … 全局顺序 = 文件序×3 + (v-1)，见 laap_snap.cc）。
// 恢复会把当前状态备份到 .pre（后悔药的后悔药）。夜间整理链自动拍（12h 节流）
static esp_err_t h_snapshots(httpd_req_t* req) {
  if (req->method == HTTP_POST) {
    char q[16] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "restore", q, sizeof(q)) == ESP_OK) {
      int idx = atoi(q);
      bool ok = laap::laapSnapRestoreByIndex(idx);
      ESP_LOGW(TAG, "面板恢复快照 idx=%d：%s", idx, ok ? "成功" : "失败");
      return send_json(req, ok ? "{\"ok\":true,\"msg\":\"已恢复，建议重启设备完全生效\"}"
                               : "{\"ok\":false,\"msg\":\"恢复失败（无此快照/盘满/校验拒绝）\"}");
    }
    return send_json(req, "{\"error\":\"use ?restore=<n>\"}");
  }
  return send_json(req, "{\"ok\":true,\"text\":\"" + laap::json_escape(laap::laapSnapListText()) +
                            "\"}");
}

// POST /api/ota?size=<字节数>：body=固件 bin 原始字节，流式写"另一个" OTA 分区。
// esp_ota_end 做镜像校验（magic/分段/hash），失败不切分区不重启；成功 set_boot
// + 2 秒后重启。家里没电脑时手机浏览器即可刷固件（2026-12-21）
static esp_err_t h_ota_post(httpd_req_t* req) {
  char q[24] = {0};
  size_t total = 0;
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char v[16] = {0};
    if (httpd_query_key_value(q, "size", v, sizeof(v)) == ESP_OK)
      total = (size_t)strtoul(v, nullptr, 10);
  }
  if (total < 100000 || total > 3900000)   // OTA 槽 0x3F0000≈3.9MB，钳位防溢
    return send_json(req, "{\"error\":\"size 参数缺失或超限（100KB..3.9MB）\"}");
  const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
  if (part == nullptr) return send_json(req, "{\"error\":\"无可用 OTA 分区\"}");
  esp_ota_handle_t handle = 0;
  if (esp_ota_begin(part, total, &handle) != ESP_OK)
    return send_json(req, "{\"error\":\"esp_ota_begin 失败（分区忙/空间不足）\"}");
  char buf[4096];
  size_t got = 0;
  int64_t t0 = esp_timer_get_time();
  while (got < total) {
    int r = httpd_req_recv(req, buf, sizeof(buf));
    if (r <= 0) {
      esp_ota_abort(handle);
      return send_json(req, "{\"error\":\"传输中断\"}");
    }
    if (esp_ota_write(handle, buf, r) != ESP_OK) {
      esp_ota_abort(handle);
      return send_json(req, "{\"error\":\"写入分区失败\"}");
    }
    got += (size_t)r;
  }
  if (esp_ota_end(handle) != ESP_OK)
    return send_json(req, "{\"error\":\"镜像校验失败——未切换分区，当前固件未受影响\"}");
  if (esp_ota_set_boot_partition(part) != ESP_OK)
    return send_json(req, "{\"error\":\"设置启动分区失败\"}");
  int ms = (int)((esp_timer_get_time() - t0) / 1000);
  ESP_LOGW(TAG, "本地 OTA：%uB 写入 %s（%dms），2 秒后重启", (unsigned)got, part->label, ms);
  send_json(req, "{\"ok\":true,\"msg\":\"烧写完成，2 秒后自动重启\"}");
  vTaskDelay(pdMS_TO_TICKS(2000));
  esp_restart();
  return ESP_OK;
}

// ---------------- 启动（等 WiFi 拿到 IP 后开服） ----------------
static void web_task(void*) {
  for (;;) {
    if (!WifiManager::GetInstance().GetIpAddress().empty()) break;
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  httpd_config_t conf = HTTPD_DEFAULT_CONFIG();
  conf.server_port = 8080;        // 80 留给配网模式（WifiConfigurationAp）
  conf.max_uri_handlers = 14;
  conf.stack_size = 8192;
  conf.lru_purge_enable = true;
  if (httpd_start(&s_server, &conf) != ESP_OK) {
    ESP_LOGE(TAG, "Web 面板启动失败（意识功能不受影响）");
    vTaskDelete(nullptr);
    return;
  }
  static const httpd_uri_t routes[] = {
      {.uri = "/", .method = HTTP_GET, .handler = h_index},
      {.uri = "/api/status", .method = HTTP_GET, .handler = h_status},
      {.uri = "/api/chat", .method = HTTP_GET, .handler = h_chat},
      {.uri = "/api/memory", .method = HTTP_GET, .handler = h_memory},
      {.uri = "/api/websearch", .method = HTTP_GET, .handler = h_websearch},
      {.uri = "/api/papersearch", .method = HTTP_GET, .handler = h_papersearch},
      {.uri = "/api/prompt", .method = HTTP_GET, .handler = h_prompt},
      {.uri = "/api/config", .method = HTTP_GET, .handler = h_cfg_get},
      {.uri = "/api/config", .method = HTTP_POST, .handler = h_cfg_post},
      {.uri = "/api/rules", .method = HTTP_POST, .handler = h_rules_post},
      {.uri = "/api/skills", .method = HTTP_POST, .handler = h_skills_post},
      {.uri = "/api/proposals", .method = HTTP_POST, .handler = h_proposals_post},
      {.uri = "/api/snapshots", .method = HTTP_GET, .handler = h_snapshots},
      {.uri = "/api/snapshots", .method = HTTP_POST, .handler = h_snapshots},
      {.uri = "/api/ota", .method = HTTP_POST, .handler = h_ota_post},
  };
  for (auto& r : routes) httpd_register_uri_handler(s_server, &r);
  ESP_LOGI(TAG, "LAAP 面板就绪：http://%s:8080",
           WifiManager::GetInstance().GetIpAddress().c_str());
  vTaskDelete(nullptr);
}

void laap_web_start() {
  if (xTaskCreate(web_task, "laap_web", 4096, nullptr, 2, nullptr) != pdPASS)
    ESP_LOGE(TAG, "Web 面板任务创建失败");
}