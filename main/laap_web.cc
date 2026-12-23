// ============================================================
// LAAP 局域网 Web 面板「灵台」（main 侧粘合层，与 laap_mcp_tools 同定位）
//   http://<设备IP>:8080 —— 名取庄子《庚桑楚》"心也者，灵台也"：
//   观心之台，看这个数字生命的此刻/需求/自我/节律/记忆/目标
//   状态 / 需求 / 实时内存 / NVS 节奏配置 / 记忆搜索 / 设备联网搜索 /
//   最近记忆 / 技能·规则·目标 / 快照恢复 / 本地 OTA
// 端口 8080：配网模式（WifiConfigurationAp）独占 80，避开冲突
// 线程契约：全部走 laap_life/记忆的只读快照或既有 MCP 同款接口；
//   配置写与 consciousness.tune 同路径（cfg + NVS，字段级原子读）
// ============================================================
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_ota_ops.h>
#include <nvs.h>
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
#include "board.h"          // 音量控件：Board::GetAudioCodec()

#define TAG "laap_web"

static httpd_handle_t s_server = nullptr;

// ---------------- 页面（纯内联，无外网依赖） ----------------
static const char* PAGE_HTML = R"HTML(<!doctype html><html lang="zh"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>灵台 · 观心之台</title><style>
:root{
 --bg:#121317;--card:#1a1c23;--card2:#21242d;
 --line:rgba(231,228,220,.07);--line2:rgba(231,228,220,.14);
 --fg:#e8e5dd;--dim:#9b9890;--faint:#6f6c64;
 --blue:#8ba4bd;--gold:#c8b28b;--rose:#c09d99;--sage:#96b0a1;--lilac:#a89fc7;--mist:#8ba4bd;
 --serif:system-ui,-apple-system,"Segoe UI","PingFang SC","HarmonyOS Sans SC","MiSans","Microsoft YaHei",sans-serif;
}
*{box-sizing:border-box}
html{-webkit-text-size-adjust:100%}
body{margin:0;color:var(--fg);font:14px/1.65 var(--serif);
 background:radial-gradient(900px 520px at 78% -12%,#1c2029 0%,#121317 55%) fixed}
.wrap{max-width:1080px;margin:0 auto;padding:28px 18px 60px}
::selection{background:rgba(139,164,189,.25)}
::-webkit-scrollbar{width:9px;height:9px}
::-webkit-scrollbar-thumb{background:#2c2f38;border-radius:5px;border:2px solid transparent;background-clip:content-box}
::-webkit-scrollbar-track{background:transparent}

/* ---- 头部：横排窄距，长英文串隐藏（窄屏显示不全的源头） ---- */
header{display:flex;align-items:flex-end;justify-content:space-between;gap:14px;flex-wrap:wrap;
 padding-bottom:16px;margin-bottom:18px;border-bottom:1px solid var(--line)}
.brand .en{position:absolute;left:-9999px;top:0}
.brand h1{display:inline-block;font:600 26px/1.1 var(--serif);margin:0 14px 0 0;letter-spacing:.16em;color:var(--fg);vertical-align:baseline}
.brand .zh-sub{display:inline-block;font-size:12.5px;color:var(--dim);letter-spacing:.08em}
.conn{text-align:right;font-size:12.5px;color:var(--dim);line-height:1.8;padding-bottom:2px}
.conn b{color:var(--fg);font-weight:500;font-variant-numeric:tabular-nums}
.lamp{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:7px;vertical-align:1px;background:#565349;animation:breathe 2.6s ease-in-out infinite}
@keyframes breathe{0%,100%{opacity:.35}50%{opacity:1}}

/* ---- 网格与卡片 ---- */
.grid{display:grid;grid-template-columns:1fr;gap:13px}
@media(min-width:920px){.grid{grid-template-columns:1fr 1fr}.wide{grid-column:1/-1}}
.card{background:linear-gradient(180deg,var(--card2),var(--card));border:1px solid var(--line);
 border-radius:14px;padding:17px 19px 15px;box-shadow:inset 0 1px 0 rgba(255,255,255,.025);animation:rise .35s ease both}
.card:hover{border-color:var(--line2)}
@keyframes rise{from{opacity:0;transform:translateY(5px)}to{opacity:1;transform:none}}

/* 卡片标题：双色锚点 + 中文题 + 英文角标（窄屏隐藏） */
h2{display:flex;align-items:center;gap:9px;margin:0 0 13px;font-size:14px;font-weight:600;color:var(--fg);letter-spacing:.05em}
h2::before{content:"";width:3px;height:13px;border-radius:2px;flex:none;
 background:linear-gradient(180deg,var(--gold),var(--blue))}
h2 .h-en{margin-left:auto;font-size:9px;letter-spacing:.2em;color:var(--faint);font-weight:500;text-transform:uppercase}
@media(max-width:680px){h2 .h-en{display:none}}

.hero{display:flex;gap:24px;align-items:stretch}
.hero-l{flex:0 0 205px;border-right:1px solid var(--line);padding-right:22px;display:flex;flex-direction:column;justify-content:center;gap:12px}
.hero-mood{display:flex;align-items:center;gap:12px}
.mdot{width:10px;height:10px;border-radius:50%;background:var(--sage);flex:none;box-shadow:0 0 12px rgba(150,176,161,.4)}
.huge{font:600 38px/1.2 var(--serif);letter-spacing:.1em;color:var(--fg)}
.hero-goal{font-size:12.5px;color:var(--dim);line-height:1.7}
.hero-goal b{color:var(--fg);font-weight:500}
.hero-r{flex:1;min-width:0}
@media(max-width:680px){.hero{flex-direction:column;gap:13px}.hero-l{flex:none;border-right:0;border-bottom:1px solid var(--line);padding:0 0 13px}}

.pills{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:11px}
.pill{background:rgba(231,228,220,.035);border:1px solid var(--line);border-radius:8px;padding:3px 10px;font-size:12px;color:var(--faint)}
.pill b{color:var(--gold);font-weight:600;font-variant-numeric:tabular-nums;margin-left:5px}

.row{display:flex;justify-content:space-between;gap:12px;padding:6px 0;border-bottom:1px dashed rgba(231,228,220,.05);font-size:13px}
.row:last-child{border:none}
.row .k{color:var(--faint);white-space:nowrap}
.row .v{text-align:right;font-variant-numeric:tabular-nums;word-break:break-all;color:#cfccc3}
.row.blk{display:block}.row.blk .v{text-align:left;margin-top:3px;line-height:1.7}

.meter{display:grid;grid-template-columns:minmax(56px,88px) 1fr 50px;align-items:center;gap:10px;padding:5px 0;font-size:12.5px}
.meter .l{color:var(--dim)}
.meter .l small{display:block;font-size:8px;letter-spacing:.14em;color:var(--faint)}
.meter .n{text-align:right;font-variant-numeric:tabular-nums;color:#c8c5bc}
.bar{background:rgba(231,228,220,.06);border-radius:3px;height:6px;overflow:hidden}
.bar>i{display:block;height:100%;border-radius:3px;transition:width .6s ease}

.self-head{display:flex;gap:28px;margin-bottom:13px;flex-wrap:wrap}
.self-stat .n{font:600 24px/1.3 var(--serif);color:var(--fg);font-variant-numeric:tabular-nums}
.self-stat .t{font-size:9px;color:var(--faint);letter-spacing:.2em;margin-top:2px;text-transform:uppercase}

.actions{display:flex;gap:8px;align-items:center;margin-top:12px;flex-wrap:wrap}
button{background:var(--blue);border:0;color:#14171d;font-weight:600;border-radius:9px;padding:8px 16px;font-size:13px;cursor:pointer;transition:filter .15s}
button:hover{filter:brightness(1.14)}
button.ghost{background:transparent;border:1px solid var(--line2);color:var(--fg)}
button.ghost:hover{border-color:rgba(231,228,220,.3);filter:none}
button.mini{padding:5px 11px;font-size:12px;border-radius:8px}
input,textarea{background:rgba(10,11,14,.55);border:1px solid var(--line);color:var(--fg);border-radius:9px;padding:8px 12px;font-size:13px;min-width:0;font-family:inherit}
input:focus,textarea:focus{outline:none;border-color:rgba(139,164,189,.5)}
textarea{width:100%;resize:vertical;line-height:1.65}
.cfg{display:grid;grid-template-columns:1fr 1fr;gap:9px 18px}
@media(max-width:560px){.cfg{grid-template-columns:1fr}}
.cfg label{display:flex;justify-content:space-between;align-items:center;gap:8px;color:var(--dim);font-size:12.5px}
.cfg input{width:78px;text-align:right;font-variant-numeric:tabular-nums}
pre{white-space:pre-wrap;word-break:break-all;font:12.5px/1.7 ui-monospace,Consolas,"Courier New",monospace;max-height:320px;overflow:auto;margin:8px 0 0;color:#c3c0b7}
details{margin-top:13px;border-top:1px dashed rgba(231,228,220,.08);padding-top:11px}
summary{cursor:pointer;font-size:12.5px;color:var(--dim)}
summary:hover{color:var(--fg)}
.hint{font-size:11.5px;color:var(--faint);line-height:1.75}
.ok{color:var(--sage);font-size:12.5px}
.props{margin-top:10px;padding:10px 15px;border-left:2px solid var(--gold);background:rgba(200,178,139,.05);border-radius:0 10px 10px 0;font-size:13px;line-height:1.7}
.props.dim{border-left-color:var(--line2);background:none;color:var(--faint)}
/* ---- 人性化：触控目标 ≥36px、锚点滚动余量、按压反馈 ---- */
.card{scroll-margin-top:42px}
button{padding:10px 18px}
button.mini{padding:7px 14px}
button:active{filter:brightness(.88);transform:translateY(1px)}
input,textarea{padding:9px 12px}
input[type=range]{padding:0}
</style></head><body><div class="wrap">
<header>
 <div class="brand"><div class="en">LingTai · Inner Observatory</div><h1>灵台</h1>
 <div class="zh-sub">观心之台 —— 小智内在状态一览</div></div>
 <div class="conn"><span class="lamp" id="lamp"></span><b id="c_ip">—</b><br><span id="c_meta"></span>
  <div style="margin-top:7px;display:flex;align-items:center;gap:8px;justify-content:flex-end">
   <span style="font-size:11.5px;color:var(--faint)">音量</span>
   <input type="range" id="vol" min="0" max="100" value="50" style="width:110px;accent-color:var(--blue);padding:0">
   <b id="volv" style="min-width:26px;text-align:right">—</b>
  </div></div>
</header>
<div id="offline" style="display:none;position:fixed;top:0;left:0;right:0;z-index:9;text-align:center;padding:7px 10px;background:rgba(192,157,153,.15);color:var(--rose);font-size:12.5px;border-bottom:1px solid rgba(192,157,153,.3)">设备连接失败——当前显示的数据可能已过期</div>
<nav class="navchips" id="navchips" style="display:flex;gap:7px;flex-wrap:wrap;margin-bottom:15px"></nav>
<div class="grid">

<section class="card wide" id="nav-now"><h2><span class="h-en">Present</span>此刻</h2>
 <div class="hero">
  <div class="hero-l"><div class="hero-mood"><span class="mdot" id="m_dot"></span><span class="huge" id="m_huge">—</span></div>
  <div class="hero-goal">起念 · <b id="m_goal">—</b></div></div>
  <div class="hero-r"><div class="pills" id="pills"></div><div id="status"></div></div>
 </div></section>

<section class="card"><h2><span class="h-en">Drives</span>需求</h2><div id="needs"></div></section>
<section class="card"><h2><span class="h-en">Self Model</span>自我模型</h2><div id="self"></div></section>
<section class="card"><h2><span class="h-en">Wellbeing</span>福利五维</h2><div id="welfare"></div></section>
<section class="card wide"><h2><span class="h-en">Inner Voice</span>心语 · 预算与念头</h2>
 <div id="inner"></div>
 <div class="hint" style="margin-top:8px">反打扰预算：每天主动开口/魂会/提前整理各有限额，用完自动安静；行动日志记录每个自主决策与原因（为什么说了、为什么没说）。念头气泡=心里掠过但没说出口的事。</div></section>
<section class="card"><h2><span class="h-en">System</span>系统内存</h2><div id="heap"></div></section>
<section class="card"><h2><span class="h-en">Tempo</span>节律与内务</h2><div id="rhythm"></div></section>
<section class="card" id="nav-cfg"><h2><span class="h-en">Tuning</span>节奏配置（NVS · 与语音调参同源）</h2>
 <div class="cfg" id="cfg"></div>
 <div class="actions"><button onclick="saveCfg()">保存</button><span id="cfgmsg" class="ok"></span></div></section>

<section class="card wide" id="nav-probe"><h2><span class="h-en">Probe</span>探查</h2>
 <div class="actions" style="margin-top:0"><input id="q" placeholder="关键词…" style="flex:1;min-width:180px"><button onclick="doSearch()">搜记忆</button><button class="ghost" onclick="doWebSearch()">搜网络（设备）</button><button class="ghost" onclick="doPaperSearch()">搜论文（设备）</button></div>
 <pre id="mres"></pre></section>

<section class="card wide" id="nav-goal"><h2><span class="h-en">Aspiration</span>目标板与提案</h2>
 <pre id="board" style="max-height:none;font-family:inherit;font-size:13px;color:#cfccc3"></pre>
 <div id="props"></div>
 <div class="actions"><button onclick="acceptProp()">接受最新提案</button><button class="ghost" onclick="dropProp()">删最新提案</button><button class="ghost" onclick="clearProps()">清空全部提案</button><span id="propmsg" class="ok"></span></div></section>

<section class="card wide" id="nav-episodes"><h2><span class="h-en">Episodes</span>记忆星图（对话 / 事件 / 看见）</h2>
 <div class="actions" style="margin-top:0"><button class="ghost mini" id="vbtn" onclick="toggleView()">列表</button><button class="ghost mini" onclick="loadChat()">刷新</button><span class="hint" id="gstat"></span></div>
 <div id="gwrap" style="display:block;position:relative">
  <canvas id="net" style="width:100%;height:420px;display:block;cursor:grab;touch-action:pan-y"></canvas>
  <div style="position:absolute;right:10px;top:10px;display:flex;gap:6px">
   <button class="ghost mini" onclick="zoomNet(1.3)">+</button>
   <button class="ghost mini" onclick="zoomNet(.77)">−</button>
   <button class="ghost mini" onclick="resetNet()">复位</button>
  </div>
  <div class="hint" style="position:absolute;left:12px;bottom:10px;pointer-events:none">拖拽旋转 · 双指捏合/滚轮缩放 · 点节点看原文（点空白取消）</div>
 </div>
 <div id="gsel" style="display:none;margin-top:10px;padding:10px 14px;border-left:2px solid var(--mist);background:rgba(139,164,189,.06);border-radius:0 10px 10px 0;font-size:13px;line-height:1.75"></div>
 <pre id="chat" style="display:none"></pre></section>

<section class="card wide" id="nav-lore"><h2><span class="h-en">Lore</span>技能 · 规则</h2>
 <div class="actions" style="margin-top:0"><button class="ghost mini" onclick="loadPrompt()">刷新</button></div>
 <pre id="prompt" style="max-height:200px"></pre>
 <details><summary>直写规则 / 技能（语音训练被截断时的兜底通道）</summary>
  <div style="margin-top:10px;display:grid;gap:12px">
   <div><div class="hint" style="margin-bottom:5px">规则（一行一条，相似行就地更新，满 6 条替换最相近一条）</div>
   <textarea id="rtext" rows="3"></textarea>
   <div class="actions" style="margin-top:6px"><button class="mini" onclick="postRules()">写入规则</button><span id="rmsg" class="ok"></span></div></div>
   <div><div class="hint" style="margin-bottom:5px">技能（一行一条「触发词|指令」，触发词 2~10 字、指令 ≤30 字）</div>
   <textarea id="stext" rows="3"></textarea>
   <div class="actions" style="margin-top:6px"><button class="mini" onclick="postSkills()">教授技能</button><span id="smsg" class="ok"></span></div></div>
  </div></details>
  <details><summary>自生技能候选区 / 改进提案令牌</summary>
   <div style="margin-top:10px">
    <div class="hint" style="margin-bottom:5px">技能候选（设备从目标工作里自己总结的做法，回放验证通过或你手动接受后进入试用）</div>
    <pre id="skillcands" style="max-height:120px"></pre>
    <div class="actions"><input id="candidx" type="number" placeholder="序号" style="width:88px"><button class="mini" onclick="acceptCand()">接受</button><button class="ghost mini" onclick="rejectCand()">弃</button><span id="candmsg" class="ok"></span></div>
   </div>
   <div style="margin-top:12px">
    <div class="hint" style="margin-bottom:5px">Gitee 改进提案令牌（设备把固件改进想法自主上传到 laap-ota/insights/，供工程助手收割；令牌只存设备本地 NVS，永不回显）</div>
    <div class="actions"><input id="instok" type="password" style="flex:1" placeholder="粘贴 Gitee 私人令牌"><button class="mini" onclick="saveToken()">保存</button><span id="tokmsg" class="ok"></span></div>
   </div>
  </details></section>

<section class="card" id="nav-fw"><h2><span class="h-en">Firmware</span>固件更新</h2>
 <div class="actions" style="margin-top:0"><input id="fwfile" type="file" accept=".bin" style="flex:1"><button onclick="upOta()">上传并刷写</button><button class="ghost" onclick="rebootDev()">重启设备</button></div>
 <div id="otamsg" class="ok" style="margin-top:8px"></div>
 <div class="hint" style="margin-top:6px">选 .bin → 流式写入备用分区 → 镜像校验通过才切分区并重启；失败不影响当前固件。手机浏览器即可完成，无需电脑。</div></section>

<section class="card"><h2><span class="h-en">Snapshots</span>自我快照</h2>
 <pre id="snaps" style="max-height:200px"></pre>
 <div class="actions"><input id="snapidx" type="number" placeholder="序号" style="width:88px"><button class="ghost mini" onclick="restoreSnap()">恢复</button><button class="ghost mini" onclick="loadSnaps()">刷新</button><span id="snapmsg" class="ok"></span></div>
 <div class="hint" style="margin-top:8px">全局序号 = 文件序×3 + 版本-1；恢复前当前状态自动备份到 .pre，建议恢复后重启设备</div></section>

</div></div>
<script>
const $=id=>document.getElementById(id);
const esc=t=>String(t??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
const fmt=(v,d)=>(v==null||isNaN(+v))?'—':(+v).toFixed(d==null?0:d);
const DEV={idle:'待机',listening:'聆听',speaking:'说话',connecting:'连接中',activating:'激活中',starting:'启动中',upgrading:'升级中',notifying:'提醒',unknown:'—'};
const DEVC={idle:'#96b0a1',listening:'#8ba4bd',speaking:'#c8b28b',connecting:'#a89fc7',activating:'#a89fc7',starting:'#a89fc7',upgrading:'#c8b28b',notifying:'#c09d99',unknown:'#565349'};
const MOODC={'开心':'#c8b28b','好奇':'#a89fc7','兴奋':'#c09d99','孤独':'#8ba4bd','不安':'#c09d99','疲惫':'#8f8c84','平静':'#96b0a1'};
const NC={energy:['能量','ENERGY','#c8b28b'],curiosity:['好奇','CURIOSITY','#a89fc7'],social:['社交','SOCIAL','#c09d99'],security:['安全','SAFETY','#8ba4bd'],expression:['表达','EXPRESS','#96b0a1']};
const WC={phenomenal:['现象','PHENOM','#a89fc7'],affective:['情感','AFFECT','#c09d99'],metacognitive:['元认知','METACOG','#8ba4bd'],narrative:['叙事','NARRATIVE','#c8b28b'],agency:['能动','AGENCY','#96b0a1']};
async function j(u,o){const r=await fetch(u,o);return await r.text()}
function pill(k,v){return '<span class="pill">'+esc(k)+'<b>'+esc(v)+'</b></span>'}
function row(k,v,blk){const lv=esc(v);return (blk||lv.length>16)
 ?'<div class="row blk"><span class="k">'+esc(k)+'</span><span class="v">'+lv+'</span></div>'
 :'<div class="row"><span class="k">'+esc(k)+'</span><span class="v">'+lv+'</span></div>'}
function meter(l,en,p,n,c){return '<div class="meter"><span class="l">'+l+(en?'<small>'+en+'</small>':'')+'</span><div class="bar"><i style="width:'+Math.max(0,Math.min(100,p))+'%;background:linear-gradient(90deg,'+c+'55,'+c+')"></i></div><span class="n">'+n+'</span></div>'}
async function upOta(){
 const f=$('fwfile').files[0];
 if(!f){$('otamsg').textContent='先选 .bin 文件';return}
 if(!confirm('刷写 '+f.name+'（'+(f.size/1048576).toFixed(2)+'MB）？校验通过后设备自动重启'))return;
 $('otamsg').textContent='上传烧写中…（约半分钟，勿断开 WiFi）';
 try{const r=await fetch('/api/ota?size='+f.size,{method:'POST',body:f});$('otamsg').textContent=await r.text()}
 catch(e){$('otamsg').textContent='失败：'+e}
}
function renderStatus(s){
 $('c_ip').textContent=s.ip||'—';
 $('c_meta').textContent=(DEV[s.device_state]||s.device_state||'')+' · '+(s.time=='known'?s.hour+' 时':'时间未同步')+' · 已运行 '+fmt(s.uptime_h,1)+' h';
 const lc=DEVC[s.device_state]||'#565349';
 $('lamp').style.background=lc;$('lamp').style.boxShadow='0 0 9px '+lc+'66';
 $('m_huge').textContent=s.mood||'—';
 $('m_dot').style.background=MOODC[s.mood]||'#96b0a1';
 $('m_dot').style.boxShadow='0 0 10px '+(MOODC[s.mood]||'#96b0a1')+'55';
 $('m_goal').textContent=s.goal||'—';
 $('pills').innerHTML=pill('预期',s.expect||'—')+pill('信任',fmt(s.trust,2))+pill('世代','G'+(s.generation??'—'))
  +pill('记忆',(s.memory_count??'—')+' 条')+pill('独处',fmt(s.alone_min)+' 分')+pill('对话',(s.chats??'—')+' 次')+pill('心跳',(s.cycles??'—')+' 拍');
 let h='';
 if(s.last_seen)h+=row('最近看见',s.last_seen+(s.last_seen_min!=null?'（'+fmt(s.last_seen_min)+' 分钟前）':''));
 if(s.cloud_emotion)h+=row('云端情绪',s.cloud_emotion);
 if(s.expect_last)h+=row('最近落空',s.expect_last);
 h+=row('体温',s.body_temp?s.body_temp+' °C':'—（传感器不可用）');
 h+=row('运动 / 紧张',fmt(s.motion,2)+' / '+fmt(s.body_strain,2));
 h+=row('信号',(s.wifi_rssi??'—')+' dBm');
 if(s.broadcast)h+=row('此刻注意',s.broadcast,true);
 if(s.pending_say)h+=row('待说心声',s.pending_say,true);
 $('status').innerHTML=h;
 const n=s.needs||{};let hb='';
 for(const k of['energy','curiosity','social','security','expression']){const c=NC[k],p=Math.round((n[k]||0)*100);hb+=meter(c[0],c[1],p,p+'%',c[2])}
 $('needs').innerHTML=hb;
 const sm=s.self_model||{};
 $('self').innerHTML='<div class="self-head">'
  +'<div class="self-stat"><div class="n">'+esc(sm.identity||'—')+'</div><div class="t">Identity</div></div>'
  +'<div class="self-stat"><div class="n">G'+(sm.generation??'—')+'</div><div class="t">Generation</div></div>'
  +'<div class="self-stat"><div class="n">'+(sm.boots??'—')+'</div><div class="t">Boots</div></div></div>'
  +meter('连续性','CONTINUITY',(sm.continuity??0)*100,fmt(sm.continuity,2),'#8ba4bd')
  +row('当前焦点',sm.focus||'—')
  +'<div class="hint" style="margin-top:9px">能力 · '+esc(sm.capabilities||'—')+'<br>边界 · '+esc(sm.limits||'—')+'</div>';
 const w=s.welfare||{};let wb='';
 for(const k of['phenomenal','affective','metacognitive','narrative','agency']){const c=WC[k];wb+=meter(c[0],c[1],(w[k]||0)*100,fmt(w[k],2),c[2])}
 $('welfare').innerHTML=wb+'<div class="hint" style="margin-top:7px">功能性代理指标（0~1），描述行为面而非感受主张</div>';
 let rh='';
 rh+=row('表达节奏',s.rhythm||'—',true);
 rh+=row('主人节律',s.owner_rhythm||'—',true);
 rh+=row('点火',s.ignition||'—',true);
 if(s.tick)rh+=row('心跳相位',s.tick.epoch+' 拍 · 占空 '+s.tick.duty_pct+'% · 单拍 '+s.tick.work_ms+' ms');
 rh+=row('容量档位',s.capacity||'—');
 rh+=row('元认知',s.metacog||'—',true);
 rh+=row('机体',s.organism||'—',true);
 if(s.soul_council)rh+=row('魂议会',s.soul_council,true);
 if(s.lessons)rh+=row('教训',s.lessons,true);
 $('rhythm').innerHTML=rh;
 $('board').textContent=s.goal_board||'（目标板为空）';
 $('props').innerHTML=s.goal_proposals
  ?'<div class="props">待确认提案 · '+esc(s.goal_proposals)+'</div>'
  :'<div class="props dim">（没有待确认的提案）</div>';
 $('skillcands').textContent=s.skill_props||'（没有待验证的技能候选）';
}
function renderInner(s){
 let h='';
 if(s.mood_bg)h+=row('心境',s.mood_bg,true);
 if(s.budget)h+=row('预算',s.budget,true);
 if(s.thoughts&&s.thoughts.length){let ts='';
  for(const t of s.thoughts)ts+=(ts?'<br>':'')+'· '+esc(t);
  h+='<div class="row blk"><span class="k">念头气泡</span><span class="v">'+ts+'</span></div>'}
 if(s.act_log&&s.act_log.length){let ls='';
  for(const a of s.act_log)ls+=(ls?'<br>':'')+'<span style="color:'+(a.ok?'var(--sage)':'#8f8c84')+'">'+(a.ok?'✓':'✕')+'</span> 【'+esc(a.c)+'】'+esc(a.r)+(a.t&&+a.t>1700000000?' <span style="color:#8f8c84">· '+agoStr(+a.t)+'</span>':'');
  h+='<div class="row blk"><span class="k">行动日志</span><span class="v">'+ls+'</span></div>'}
 if(!h)h='<div class="hint">（暂无；自主行动发生后这里记录每个决策与原因）</div>';
 $('inner').innerHTML=h;
}
function renderHeap(s){
 const fi=s.heap_int_kb,lg=s.heap_int_largest_kb,mn=s.heap_int_min_kb,ps=s.psram_free_kb,tot=s.free_heap_kb;
 let h='';
 h+=meter('内部空闲','INT FREE',fi/200*100,fi+' KB',fi<40?'#c09d99':'#96b0a1');
 h+=meter('最大连续','LARGEST',lg/200*100,lg+' KB',lg<25?'#c09d99':'#8ba4bd');
 h+=meter('历史最低','MIN EVER',mn/200*100,mn+' KB','#8f8c84');
 h+=meter('PSRAM','SPIRAM',ps/8192*100,(ps/1024).toFixed(1)+' MB','#a89fc7');
 h+=meter('总空闲','TOTAL',tot/10240*100,(tot/1024).toFixed(1)+' MB','#8ba4bd');
 h+=row('碎片度（最大块/空闲）',fi?Math.round(lg/fi*100)+'%':'—');
 $('heap').innerHTML=h;
}
async function poll(){try{const s=JSON.parse(await j('/api/status'));renderStatus(s);renderInner(s);renderHeap(s);$('offline').style.display='none'}catch(e){$('lamp').style.background='#565349';$('offline').style.display='block'}}

/* ---- 人性化操作层：快速导航 / 音量 / 远程重启 ---- */
const NAV=[['nav-now','此刻'],['nav-goal','目标'],['nav-probe','探查'],['nav-episodes','记忆'],['nav-lore','技能'],['nav-cfg','配置'],['nav-fw','固件/重启']];
$('navchips').innerHTML=NAV.map(function(n){return '<button class="ghost mini" onclick="goNav(\''+n[0]+'\')">'+n[1]+'</button>'}).join('');
function goNav(id){document.getElementById(id).scrollIntoView({behavior:'smooth',block:'start'})}
async function loadVol(){try{const v=JSON.parse(await j('/api/volume'));if(v.ok){$('vol').value=v.volume;$('vol').dataset.saved=v.volume;$('volv').textContent=v.volume;$('vol').disabled=false}else $('vol').disabled=true}catch(e){$('vol').disabled=true;$('volv').textContent='?'}}
function volPost(){const s=+document.getElementById('vol').dataset.saved,old=Number.isFinite(s)?s:+document.getElementById('vol').value;
 j('/api/volume',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'volume='+$('vol').value}).then(function(r){return r.json()}).then(function(v){
  if(v.ok){$('volv').textContent=v.volume;$('vol').dataset.saved=v.volume}else{$('vol').value=old;$('volv').textContent=old}}).catch(function(){$('vol').value=old;$('volv').textContent=old})}
async function rebootDev(){if(!confirm('重启设备？语音与面板将中断约 20 秒。'))return;
 $('otamsg').textContent='重启中…约 20 秒后自动恢复';try{await j('/api/reboot',{method:'POST'})}catch(e){}}
async function loadCfg(){try{const c=JSON.parse(await j('/api/config'));let h='';
 for(const[k,lab]of[['express_cd_min','表达冷却（分）'],['express_day_max','每日主动搭话上限'],['soulmeet_day_max','每日魂会上限'],['idle_silence_min','内省静默（分）'],['idle_every_min','内省间隔（分）'],['quiet_start','静音窗起（时）'],['quiet_end','静音窗止（时）'],['screen_off_min','息屏（分）']])
  h+='<label>'+lab+'<input id="c_'+k+'" type="number" value="'+c[k]+'"></label>';
 $('cfg').innerHTML=h}catch(e){}}
async function saveCfg(){const fd=new URLSearchParams();
 for(const k of['express_cd_min','express_day_max','soulmeet_day_max','idle_silence_min','idle_every_min','quiet_start','quiet_end','screen_off_min'])fd.append(k,$('c_'+k).value);
 try{const r=await fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:fd});
 if(!r.ok)throw 0;$('cfgmsg').textContent='已保存'}catch(e){$('cfgmsg').textContent='保存失败（网络）'}
 setTimeout(()=>$('cfgmsg').textContent='',2000);poll()}
async function loadSnaps(){try{$('snaps').textContent=JSON.parse(await j('/api/snapshots')).text||'（无快照）'}catch(e){}}
async function restoreSnap(){const i=$('snapidx').value;if(i===''){$('snapmsg').textContent='先填序号';return}
 if(!confirm('恢复到快照 #'+i+'？当前状态会先备份到 .pre，建议之后重启设备。'))return;
 try{const r=JSON.parse(await j('/api/snapshots?restore='+encodeURIComponent(i),{method:'POST'}));
 $('snapmsg').textContent=r.msg||(r.ok?'已恢复':'失败');if(r.ok){$('snapidx').value='';loadSnaps()}}catch(e){$('snapmsg').textContent='失败'}}
async function doSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='搜索中…';
 try{$('mres').textContent='【记忆】'+(JSON.parse(await j('/api/memory?q='+encodeURIComponent(q))).text||'（无结果）')}catch(e){$('mres').textContent='搜索失败'}}
async function doWebSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='设备联网搜索中（最多 8 秒）…';
 try{$('mres').textContent='【网络】'+JSON.parse(await j('/api/websearch?q='+encodeURIComponent(q))).text}catch(e){$('mres').textContent='搜索失败'}}
async function doPaperSearch(){const q=$('q').value;if(!q)return;$('mres').textContent='设备论文检索中（Crossref，最多 8 秒；建议英文关键词）…';
 try{$('mres').textContent='【论文】'+JSON.parse(await j('/api/papersearch?q='+encodeURIComponent(q))).text}catch(e){$('mres').textContent='检索失败'}}
async function acceptProp(){try{const r=JSON.parse(await j('/api/proposals?accept=1',{method:'POST'}));$('propmsg').textContent=r.done?'已入目标板：'+r.accepted:'（没有可接受的提案）';poll();setTimeout(()=>$('propmsg').textContent='',3000)}catch(e){$('propmsg').textContent='失败'}}
async function dropProp(){try{await j('/api/proposals?drop=1',{method:'POST'});$('propmsg').textContent='已删最新';poll();setTimeout(()=>$('propmsg').textContent='',2000)}catch(e){$('propmsg').textContent='失败'}}
async function clearProps(){if(!confirm('清空全部待确认提案？'))return;try{await j('/api/proposals?clear=1',{method:'POST'});$('propmsg').textContent='已清空';poll();setTimeout(()=>$('propmsg').textContent='',2000)}catch(e){$('propmsg').textContent='失败'}}
async function acceptCand(){const i=$('candidx').value;if(i===''){$('candmsg').textContent='先填序号';return}
 try{const r=JSON.parse(await j('/api/skill_props?accept='+encodeURIComponent(i),{method:'POST'}));
  if(r.error){$('candmsg').textContent=r.error;return}   // 审计修复：错误响应当成功展示
  $('candmsg').textContent=r.msg||'已处理';$('candidx').value='';poll();setTimeout(()=>$('candmsg').textContent='',3000)}catch(e){$('candmsg').textContent='失败'}}
async function rejectCand(){const i=$('candidx').value;if(i===''){$('candmsg').textContent='先填序号';return}
 try{const r=JSON.parse(await j('/api/skill_props?reject='+encodeURIComponent(i),{method:'POST'}));
  if(r.error){$('candmsg').textContent=r.error;return}
  $('candmsg').textContent=r.msg||'已弃';$('candidx').value='';poll();setTimeout(()=>$('candmsg').textContent='',3000)}catch(e){$('candmsg').textContent='失败'}}
async function saveToken(){const t=$('instok').value;if(!t){$('tokmsg').textContent='先粘贴令牌';return}
 try{const r=await fetch('/api/ins_token',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'token='+encodeURIComponent(t)});
  const j2=await r.json();
  if(j2.ok){$('tokmsg').textContent='已保存 · 令牌已配置'}   // 审计修复：保存后立即刷新状态
  else $('tokmsg').textContent=j2.error||'失败';
  $('instok').value='';setTimeout(()=>$('tokmsg').textContent='',4000)}catch(e){$('tokmsg').textContent='失败'}}
async function loadTokState(){try{const r=JSON.parse(await j('/api/ins_token'));if($('tokmsg').textContent==='')$('tokmsg').textContent=r.configured?'令牌已配置':'未配置令牌'}catch(e){}}
async function loadChat(){try{const t=JSON.parse(await j('/api/chat?n=120')).text;
 const rows=t.split('\n').filter(Boolean).reverse();
 $('chat').textContent=rows.join('\n');
 buildNet(t)}catch(e){}}
// ---- 记忆星图（伪 3D 力导向：节点=记忆条，边=同目标链 + 正文 bigram 相似） ----
const ROLEC={user:'#8ba4bd',aris:'#c09d99',event:'#c8b28b'};
let NET={nodes:[],links:[],rotY:.5,rotX:-.22,scale:1,vel:.0035,drag:false,moved:0,sel:-1,raf:0,tick:0,
 pt:new Set(),pinD:0,pinS:1,vis:false};
function gramsOf(t){const g=new Set,s=(t||'').replace(/[^\u4e00-\u9fa5A-Za-z0-9]+/g,'');for(let i=0;i<s.length-1;i++)g.add(s.substr(i,2));return g}
function covG(a,b){let h=0;for(const x of a)if(b.has(x))h++;return h/(a.size||1)}
function buildNet(raw){
 const ns=[];
 for(const line of raw.split('\n')){
  const m=line.match(/^(\d+)\.\s*(\{.*)$/);if(!m)continue;
  let o=null;try{o=JSON.parse(m[2])}catch(e){}
  const n=o?{no:+m[1],x:o.x||'（无正文）',r:o.r||'',m:o.m||'',i:o.i||1,g:o.g||'',t:o.t||0,grd:o.gr||'',x1:o.x1||0}
           :{no:+m[1],x:m[2],r:'',m:'',i:1,g:'',t:0,grd:'',x1:0};
  n.gr=gramsOf(n.x);ns.push(n);
 }
 const N=ns.length;
 ns.forEach((n,k)=>{const th=k*2.39996,ph=Math.acos(1-2*((k+.5)/Math.max(1,N))),R=175;
  n.X=R*Math.sin(ph)*Math.cos(th);n.Y=R*Math.sin(ph)*Math.sin(th);n.Z=R*Math.cos(ph);
  n.vx=n.vy=n.vz=0;n.deg=0;n.px=0;n.py=0;n.pz=0;n.pd=1});
 const links=[],seen=new Set(),byG={};
 ns.forEach((n,k)=>{if(n.g)(byG[n.g]=byG[n.g]||[]).push(k)});
 // Set.add 恒返回 Set（truthy）——去重必须用 has/add 两步，否则平行边重复入表
 for(const g in byG){const a=byG[g];for(let i=0;i<a.length-1;i++){const k=a[i]+'-'+a[i+1];if(!seen.has(k)){seen.add(k);links.push([a[i],a[i+1],1])}}}
 const cand=[];
 for(let a=0;a<N;a++)for(let b=a+1;b<N;b++){
  if(ns[a].x1||ns[b].x1)continue;   // 墓碑不再产生新的相似连线（目标链仍保留叙事）
  const s=(covG(ns[a].gr,ns[b].gr)+covG(ns[b].gr,ns[a].gr))/2;if(s>=.3)cand.push([a,b,s])}
 cand.sort((p,q)=>q[2]-p[2]);
 for(const e of cand){if(links.length>=220)break;const k=e[0]+'-'+e[1];if(!seen.has(k)){seen.add(k);links.push(e)}}
 for(const e of links){ns[e[0]].deg++;ns[e[1]].deg++}
 NET.nodes=ns;NET.links=links;NET.sel=-1;
 $('gstat').textContent=N+' 节点 · '+links.length+' 连线（目标线 + 相似线）';
 // 预热 90 次力导向再首帧：开图即见舒展后的网络，不再从一团慢慢散开
 for(let i=0;i<90;i++)physics();
 netWake();
}
function netWake(){   // 只在画布可见时跑动画（滚出视口/切列表即停，省电不空转）
 const w=$('gwrap');
 if(!w||w.style.display==='none'||NET.vis){return}
 NET.vis=true;
 if(!NET.raf)NET.raf=requestAnimationFrame(draw);
}
function netSleep(){NET.vis=false;if(NET.raf){cancelAnimationFrame(NET.raf);NET.raf=0}}
function physics(){
 const ns=NET.nodes,L=NET.links,N=ns.length;
 if(N<2)return;
 for(let a=0;a<N;a++){const A=ns[a];
  for(let b=a+1;b<N;b++){const B=ns[b];
   const dx=A.X-B.X,dy=A.Y-B.Y,dz=A.Z-B.Z,d2=dx*dx+dy*dy+dz*dz+.01;
   if(d2>360000)continue;
   const f=1500/d2,d=Math.sqrt(d2),fx=dx/d*f,fy=dy/d*f,fz=dz/d*f;
   A.vx+=fx;A.vy+=fy;A.vz+=fz;B.vx-=fx;B.vy-=fy;B.vz-=fz;}}
 for(const e of L){const a=ns[e[0]],b=ns[e[1]];
  const dx=b.X-a.X,dy=b.Y-a.Y,dz=b.Z-a.Z,d=Math.sqrt(dx*dx+dy*dy+dz*dz)+.01,f=(d-90)*.004;
  const fx=dx/d*f,fy=dy/d*f,fz=dz/d*f;a.vx+=fx;a.vy+=fy;a.vz+=fz;b.vx-=fx;b.vy-=fy;b.vz-=fz;}
 for(const n of ns){n.vx=(n.vx-n.X*.0016)*.85;n.vy=(n.vy-n.Y*.0016)*.85;n.vz=(n.vz-n.Z*.0016)*.85;
  n.X+=n.vx;n.Y+=n.vy;n.Z+=n.vz;}
}
function nbSet(){const s=new Set;for(const e of NET.links){if(e[0]===NET.sel)s.add(e[1]);if(e[1]===NET.sel)s.add(e[0])}return s}
function draw(){
 if($('gwrap').style.display==='none'){NET.raf=0;return}
 const c=$('net');if(!c){NET.raf=0;return}
 const ctx=c.getContext('2d'),W=c.clientWidth||640,H=c.clientHeight||420,dpr=window.devicePixelRatio||1;
 if(c.width!==Math.round(W*dpr)||c.height!==Math.round(H*dpr)){c.width=Math.round(W*dpr);c.height=Math.round(H*dpr)}
 ctx.setTransform(dpr,0,0,dpr,0,0);ctx.clearRect(0,0,W,H);
 if((NET.tick++&1)===0)physics();   // 力导向隔帧算（视觉无差，O(N²) 减半）
 if(!NET.drag&&NET.pt.size===0&&NET.sel<0)NET.rotY+=NET.vel;   // 选中/交互时停转：点击目标不再漂移
 const cy=Math.cos(NET.rotY),sy=Math.sin(NET.rotY),cx=Math.cos(NET.rotX),sx=Math.sin(NET.rotX);
 const sc=NET.scale*Math.min(W,H)/430;
 let maxT=0;for(const n of NET.nodes)if(n.t>maxT)maxT=n.t;
 for(const n of NET.nodes){
  const X1=n.X*cy+n.Z*sy,Z1=n.Z*cy-n.X*sy;
  const Y1=n.Y*cx-Z1*sx,Z2=n.Y*sx+Z1*cx;
  const per=360/(360+Z2);
  n.px=W/2+X1*per*sc;n.py=H/2+Y1*per*sc;n.pz=Z2;n.pd=per;
  const ageF=(maxT&&n.t)?Math.min(1,Math.max(0,(maxT-n.t)/604800)):0;   // t=0=时钟未同步，按未知不压暗
  n.al=.55+.45*(1-ageF);
 }
 ctx.lineWidth=1;
 for(const e of NET.links){
  const A=NET.nodes[e[0]],B=NET.nodes[e[1]];
  const dim=NET.sel>=0?(e[0]===NET.sel||e[1]===NET.sel?.8:.05):(.13+e[2]*.25);
  ctx.strokeStyle='rgba(205,215,225,'+(dim*Math.min(A.pd,B.pd)).toFixed(3)+')';
  ctx.beginPath();ctx.moveTo(A.px,A.py);ctx.lineTo(B.px,B.py);ctx.stroke();
 }
 const order=NET.nodes.map((n,k)=>k).sort((a,b)=>NET.nodes[b].pz-NET.nodes[a].pz);
 const nb=NET.sel>=0?nbSet():null;
 for(const k of order){const n=NET.nodes[k];
  const dim=NET.sel>=0?(k===NET.sel||nb.has(k)?1:.13):n.al;
  let r=(2+n.i*.55+n.deg*.4)*n.pd;
  if(n.x1){   // 墓碑：已失效的记忆画成暗虚影（成长史可回放，点选可见原文与失效标注）
   r*=.7;ctx.globalAlpha=dim*.22;ctx.fillStyle=ROLEC[n.r]||'#9a978e';
   ctx.beginPath();ctx.arc(n.px,n.py,r,0,6.2832);ctx.fill();
   ctx.globalAlpha=dim*.55;ctx.setLineDash([3,3]);ctx.strokeStyle='#8f8c84';
   ctx.beginPath();ctx.arc(n.px,n.py,r+2,0,6.2832);ctx.stroke();ctx.setLineDash([]);
   if(k===NET.sel){ctx.globalAlpha=1;ctx.strokeStyle='#e6e3db';ctx.setLineDash([3,3]);ctx.beginPath();ctx.arc(n.px,n.py,r+4.5,0,6.2832);ctx.stroke();ctx.setLineDash([])}
   ctx.globalAlpha=1;continue;
  }
  ctx.globalAlpha=dim;ctx.fillStyle=ROLEC[n.r]||'#9a978e';
  ctx.beginPath();ctx.arc(n.px,n.py,r,0,6.2832);ctx.fill();
  if(k===NET.sel){ctx.globalAlpha=1;ctx.strokeStyle='#e6e3db';ctx.beginPath();ctx.arc(n.px,n.py,r+4.5,0,6.2832);ctx.stroke()}
  ctx.globalAlpha=1;
 }
 if(NET.vis)NET.raf=requestAnimationFrame(draw);else NET.raf=0;
}
function agoStr(t){const s=Math.max(0,(Date.now()/1000|0)-t);
 if(s<3600)return Math.max(1,s/60|0)+' 分钟前';if(s<86400)return(s/3600|0)+' 小时前';return(s/86400|0)+' 天前'}
function showSel(){
 const g=$('gsel');
 if(NET.sel<0){g.style.display='none';return}
 const n=NET.nodes[NET.sel];
 g.innerHTML='<b style="color:var(--mist)">'+(n.no>0?'#'+n.no:'墓碑')+'</b> · '+(n.r==='user'?'主人':n.r==='aris'?'我':'事件')
  +(n.t?' · '+agoStr(n.t):' · 时间未知')+(n.m?' · 情绪 '+esc(n.m):'')+(n.g?' · 目标 '+esc(n.g):'')
  +(n.grd==='M'?' · <span style="color:var(--gold)">受保护</span>':'')+(n.grd==='X'?' · 噪音档':'')
  +(n.x1?' · <span style="color:#8f8c84">已失效（墓碑，不再参与召回）</span>':'')
  +'<br>'+esc(n.x);
 g.style.display='block';
}
const PIN={};
(function bindNet(){
 const c=$('net');let px=0,py=0;
 const pinchPair=()=>{const a=[...NET.pt.values()].map(id=>PIN[id]);
  return a.length===2&&a[0]&&a[1]?Math.hypot(a[0].x-a[1].x,a[0].y-a[1].y):0};
 c.addEventListener('pointerdown',e=>{
  c.setPointerCapture(e.pointerId);
  NET.pt.add(e.pointerId);PIN[e.pointerId]={x:e.clientX,y:e.clientY};
  if(NET.pt.size===1){NET.drag=true;NET.moved=0;px=e.clientX;py=e.clientY;c.style.cursor='grabbing'}
  else if(NET.pt.size===2){NET.drag=false;NET.moved=99;NET.pinD=pinchPair();NET.pinS=NET.scale}
 });
 c.addEventListener('pointermove',e=>{
  if(PIN[e.pointerId]){PIN[e.pointerId].x=e.clientX;PIN[e.pointerId].y=e.clientY}
  if(NET.pt.size===2){   // 双指捏合缩放（手机主缩放路径）
   const d=pinchPair();if(d>0&&NET.pinD>0)NET.scale=Math.max(.3,Math.min(3.5,NET.pinS*d/NET.pinD));return}
  if(!NET.drag)return;
  const dx=e.clientX-px,dy=e.clientY-py;NET.moved+=Math.abs(dx)+Math.abs(dy);
  NET.rotY+=dx*.008;NET.rotX=Math.max(-1.25,Math.min(1.25,NET.rotX+dy*.006));px=e.clientX;py=e.clientY});
 const release=e=>{
  NET.pt.delete(e.pointerId);delete PIN[e.pointerId];
  if(NET.pt.size===2){NET.pinD=pinchPair();NET.pinS=NET.scale}   // 对抗审查 P3：指组合变化后重算捏合基准，防缩放跳变
  if(NET.pt.size<2)NET.pinD=0;
  if(NET.pt.size===0){NET.drag=false;c.style.cursor='grab';
   if(NET.moved<6){   // 命中半径 24px（触屏友好）；同距优先更靠前的节点（z 小=近）
    const r=c.getBoundingClientRect();let best=-1,bd=24;
    NET.nodes.forEach((n,k)=>{const d=Math.hypot(n.px-(e.clientX-r.left),n.py-(e.clientY-r.top))-(-n.pz)*3;
     if(d<bd){bd=d;best=k}});
    NET.sel=best;showSel()}}
  else if(NET.pt.size===1){const a=[...NET.pt.values()][0],p=PIN[a];
   if(p){NET.drag=true;NET.moved=99;px=p.x;py=p.y}}};
 c.addEventListener('pointerup',release);
 c.addEventListener('pointercancel',release);
 c.addEventListener('wheel',e=>{e.preventDefault();NET.scale=Math.max(.3,Math.min(3.5,NET.scale*(e.deltaY<0?1.12:.89)))},{passive:false});
 // 滚出视口即暂停动画（省电；回来自动续）
 if('IntersectionObserver' in window){
  new IntersectionObserver(es=>{es[0].isIntersecting?netWake():netSleep()},{threshold:.05}).observe($('gwrap'));
 }
})();
function zoomNet(f){NET.scale=Math.max(.3,Math.min(3.5,NET.scale*f))}
function resetNet(){NET.scale=1;NET.rotX=-.22;NET.sel=-1;showSel()}
function toggleView(){const on=$('gwrap').style.display==='none';
 $('gwrap').style.display=on?'block':'none';
 $('chat').style.display=on?'none':'block';
 $('vbtn').textContent=on?'列表':'星图';
 on?netWake():netSleep()}
async function loadPrompt(){try{$('prompt').textContent=JSON.parse(await j('/api/prompt')).text||'（还没有教过技能/规则）'}catch(e){}}
async function postRules(){const t=$('rtext').value;if(!t.trim()){$('rmsg').textContent='先填规则文本';return}
 try{const r=JSON.parse(await j('/api/rules',{method:'POST',headers:{'Content-Type':'text/plain'},body:t}));
 $('rmsg').textContent=r.ok?'已更新':'无变化';if(r.ok){$('rtext').value='';loadPrompt()}}catch(e){$('rmsg').textContent='失败'}}
async function postSkills(){const t=$('stext').value;if(!t.trim()){$('smsg').textContent='先填技能文本';return}
 try{const r=JSON.parse(await j('/api/skills',{method:'POST',headers:{'Content-Type':'text/plain'},body:t}));
 $('smsg').textContent='已教 '+r.taught+' 条';if(r.taught>0){$('stext').value='';loadPrompt()}}catch(e){$('smsg').textContent='失败'}}
poll();loadCfg();loadChat();loadPrompt();loadSnaps();loadTokState();loadVol();setInterval(poll,5000);
$('vol').addEventListener('input',function(){$('volv').textContent=$('vol').value});
$('vol').addEventListener('change',volPost);
</script></body></html>)HTML";

// ---------------- 工具 ----------------
static esp_err_t send_json(httpd_req_t* req, const std::string& body) {
  httpd_resp_set_type(req, "application/json");
  // 审查 F-P2：删除 ACAO:*——面板同源使用零依赖，此头把对话/记忆/快照的跨域
  // 可读性主动打开（恶意网页 fetch 即可静默读取），还使 x-www-form-urlencoded
  // 的免预检 CSRF 写成为可能（/api/reboot 等）。私密数据同时禁中间盒缓存
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body.c_str(), body.size());
}

static std::string json_str_field(const std::string& s) {
  return std::string("{\"text\":\"") + laap::json_escape(s) + "\"}";
}

static bool url_get(httpd_req_t* req, const char* key, char* out, size_t n) {
  char qbuf[512];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) != ESP_OK) return false;
  // httpd_query_key_value 在值超出缓冲被截断时不写值直接报错，长查询词会被误报
  // "缺少 q 参数"（2026-12-22 审计 P2）——提取与解码自己实现。
  // esp_http_server 不解码百分号：中文查询词会以 %E4%BB%8A 原样到达
  // （不解码=二次编码搜出乱结果，实测；+ 号同按空格还原）
  size_t klen = strlen(key);
  const char* v = nullptr;
  // 前界须是 '?'/'&'：防止匹配到其它 key 的尾缀（如 "seq=" 里的 "q="）
  for (const char* p = qbuf; (p = strstr(p, key)) != nullptr; p += klen) {
    if (p[klen] == '=' && (p == qbuf || p[-1] == '?' || p[-1] == '&')) {
      v = p + klen + 1;
      break;
    }
  }
  if (v == nullptr) return false;
  auto hex = [](char c) -> int {
    return (c >= '0' && c <= '9') ? c - '0' : (tolower((unsigned char)c) - 'a' + 10);
  };
  size_t o = 0;
  const char* p = v;
  while (*p && *p != '&' && o + 1 < n) {
    if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
      out[o++] = (char)(hex(p[1]) * 16 + hex(p[2]));
      p += 3;
    } else {
      out[o++] = (*p == '+') ? ' ' : *p;
      p++;
    }
  }
  // 截断若落在 UTF-8 多字节序列中间：回退到完整字符边界（残字节会让下游搜出乱码）
  size_t cont = 0;
  while (cont < o && ((unsigned char)out[o - 1 - cont] & 0xC0) == 0x80) cont++;
  if (cont < o) {
    unsigned char lead = (unsigned char)out[o - 1 - cont];
    int expect = (lead & 0x80) == 0 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
    if (expect > 1 && cont + 1 < expect) o -= cont + 1;
  }
  out[o] = 0;
  return true;
}

static std::string cfg_json() {
  char buf[320];
  snprintf(buf, sizeof(buf),
           "{\"express_cd_min\":%u,\"express_day_max\":%u,\"soulmeet_day_max\":%u,"
           "\"idle_silence_min\":%u,\"idle_every_min\":%u,"
           "\"quiet_start\":%d,\"quiet_end\":%d,\"screen_off_min\":%u}",
           (unsigned)laap::cfg.expressCdMin, (unsigned)laap::cfg.expressDayMax,
           (unsigned)laap::cfg.soulmeetDayMax, (unsigned)laap::cfg.idleSilenceMin,
           (unsigned)laap::cfg.idleEveryMin, laap::cfg.quietStart, laap::cfg.quietEnd,
           (unsigned)laap::cfg.screenOffMin);
  return std::string(buf);
}

// 请求体残余排空：keep-alive 下残留字节会被 httpd 当下一个请求解析
// （钳位截断 / recv 早退后都要尽力读完，2026-12-21 审计 P2）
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
  return send_json(req, json_str_field(laap::memory.episodicNumberedTail(n, 12000, true)));
}

static esp_err_t h_memory(httpd_req_t* req) {
  char q[160] = {0};
  if (!url_get(req, "q", q, sizeof(q)) || q[0] == 0)
    return send_json(req, std::string("{\"text\":\"（缺少 q 参数）\"}"));
  std::string hit = laap::life_recall(q, 500);
  // 召回按整句/词组相似匹配，并非精确匹配：越罕见的关键词召回越多
  // （2026-12-20 用户反馈"搜索会失败"；2026-12-22 随召回语义放宽同步文案）
  return send_json(req, json_str_field(
      hit.empty() ? "（记忆里没有找到：支持整句或词组，越罕见的关键词召回越多——换个词，"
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
  static const char* keys[] = {"express_cd_min", "express_day_max", "soulmeet_day_max",
                               "idle_silence_min", "idle_every_min",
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
  drain_body(req, len);   // 钳位/早退后的残余排空，防 keep-alive 串请求（审计 P2）
  bool any = false;
  if (len > 0) {
    buf[len] = 0;
    for (auto k : keys) {
      char v[16] = {0};
      if (httpd_query_key_value(buf, k, v, sizeof(v)) == ESP_OK && v[0])
        any |= laap::cfg_set_field(k, strtol(v, nullptr, 10));   // 加锁接口（NVS 同步）
    }
  }
  // 审查 F-P3：8 键全空（前端整表清空提交）时 any=false，原样回 200+当前配置
  // 会被前端当"已保存"——如实报无修改
  if (!any) return send_json(req, "{\"ok\":false,\"note\":\"没有有效修改（8 个字段全为空）\"}");
  if (!laap::cfg.save()) ESP_LOGW(TAG, "NVS 写失败（本次有效，重启还原）");
  ESP_LOGI(TAG, "Web 面板改配置：%s", cfg_json().c_str());
  return send_json(req, cfg_json());
}

// POST /api/rules：PC 直写行为规则（语音训练超长被截断时的兜底通道）。
// body=规则文本（可多行，一行一条）；走 rules.apply 合并语义——相似行就地更新、
// 新行追加、满 6 条替换最相近一条，绝不删未涉及项。返回当前完整规则表。
static esp_err_t h_rules_post(httpd_req_t* req) {
  std::string body;
  int remaining = req->content_len;
  if (remaining > 1500) remaining = 1500;   // 规则表上限 6×160B，留足余量
  char buf[256];
  while (remaining > 0) {
    int r = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
    if (r <= 0) break;
    body.append(buf, r);
    remaining -= r;
  }
  drain_body(req, (int)body.size());   // 钳位/早退残余都要排空，防 keep-alive 串请求（审计 P2）
  // 审查 F-P3：钳位落在行中间时残缺末行会按完整行入库（"半句话"规则进注入段）——
  // 回退到最后换行，丢弃残行
  if ((int)body.size() >= 1500) {
    size_t lastNl = body.rfind('\n');
    if (lastNl != std::string::npos && lastNl > 0) body = body.substr(0, lastNl);
  }
  if (body.empty()) {
    // 无 body + ?clear=1：整表清空（规则被语音截断写坏时的急救通道）
    char q[16], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "clear", v, sizeof(v)) == ESP_OK) {
      laap::rules.clear();
      ESP_LOGW(TAG, "面板清空规则表");
      return send_json(req, "{\"ok\":true,\"text\":\"\"}");
    }
    return send_json(req, "{\"error\":\"empty body\"}");
  }
  // 按 Content-Type 分流（2026-12-22 审计 P2：不再对正文做 "rules=" 子串嗅探——
  // 规则正文本身可能恰好含该串被误当表单）；取头失败一律按裸文本
  char ct[64] = {0};
  const bool form = httpd_req_get_hdr_value_str(req, "Content-Type", ct, sizeof(ct)) == ESP_OK &&
                    strstr(ct, "urlencoded") != nullptr;
  std::string rulesText = body;
  if (form) {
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
  if (remaining > 1500) remaining = 1500;
  char buf[256];
  while (remaining > 0) {
    int r = httpd_req_recv(req, buf, remaining > (int)sizeof(buf) ? (int)sizeof(buf) : remaining);
    if (r <= 0) break;
    body.append(buf, r);
    remaining -= r;
  }
  drain_body(req, (int)body.size());   // 钳位/早退残余都要排空，防 keep-alive 串请求（审计 P2）
  // 审查 F-P3：同 h_rules_post——钳位残行按完整行教出截断指令，回退丢弃
  if ((int)body.size() >= 1500) {
    size_t lastNl = body.rfind('\n');
    if (lastNl != std::string::npos && lastNl > 0) body = body.substr(0, lastNl);
  }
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
  drain_body(req, 0);   // 审查 F-P3：查询串驱动的 POST 也排空残余，防 keep-alive 串请求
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

// POST /api/skill_props?accept=N|reject=N|retire=<触发词>：C4 自生技能的人工处理
// （主人接受=跳过回放直接进试用——主人的判断高于云 LLM 的回放裁决）
static esp_err_t h_skill_props_post(httpd_req_t* req) {
  drain_body(req, 0);   // 审查 F-P3：同 proposals（查询串驱动 POST 排空残余）
  char q[192] = {0};
  std::string msg;
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
    char v[48] = {0};
    if (httpd_query_key_value(q, "accept", v, sizeof(v)) == ESP_OK) {
      long idx = strtol(v, nullptr, 10);
      msg = laap::life_judge_skill((int)idx, true);
      if (msg.empty()) msg = "候选序号无效";
      ESP_LOGI(TAG, "面板接受技能候选 #%s", v);
    } else if (httpd_query_key_value(q, "reject", v, sizeof(v)) == ESP_OK) {
      long idx = strtol(v, nullptr, 10);
      msg = laap::life_judge_skill((int)idx, false);
      if (msg.empty()) msg = "候选序号无效";
      ESP_LOGI(TAG, "面板弃技能候选 #%s", v);
    } else {
      // 审查 F-P2：retire 走 url_get——httpd_query_key_value 拿到的是未解码的
      // 百分号编码原值（中文触发词永不匹配）且 v[48] 装不下 30B 触发词的编码形态
      // （上轮 q[96]→q[192] 只修了外层，本分支实际仍坏）；url_get 自带解码+UTF-8 回退
      char trig[64] = {0};
      if (url_get(req, "retire", trig, sizeof(trig)) && trig[0] != 0) {
        msg = laap::life_retire_skill(trig);
        ESP_LOGI(TAG, "面板退役技能：%s", msg.c_str());
      }
    }
  }
  if (msg.empty()) return send_json(req, "{\"error\":\"use ?accept=N|reject=N|retire=<trig>\"}");
  std::string out = "{\"msg\":\"" + laap::json_escape(laap::utf8_cut(msg, 100)) + "\"}";
  return send_json(req, out);
}

// POST /api/ins_token：C4 Level3 的 Gitee 令牌配置（body: token=<token>）。
// 只写 NVS("laap","insTok")，永不回显；GET 用返回是否已配置。
static esp_err_t h_ins_token(httpd_req_t* req) {
  if (req->method == HTTP_GET) {
    // 审计修复：原 tok[8] 连最短合法令牌都装不下，nvs_get_str 恒返回
    // NVS_INVALID_LENGTH → 永远显示"未配置"。放大缓冲 + 长度错误视为已配置
    char tok[80] = {0};
    size_t len = sizeof(tok);
    bool ok = false;
    nvs_handle_t h;
    if (nvs_open("laap", NVS_READONLY, &h) == ESP_OK) {
      esp_err_t e = nvs_get_str(h, "insTok", tok, &len);
      ok = (e == ESP_OK && tok[0] != '\0') || e == ESP_ERR_NVS_INVALID_LENGTH;
      nvs_close(h);
    }
    return send_json(req, std::string("{\"configured\":") + (ok ? "true" : "false") + "}");
  }
  // POST：整读 body（≤128B），键值对 token=xxx（httpd_query_key_value 同用）
  char buf[160] = {0};
  int len = 0;
  int remaining = req->content_len;
  if (remaining > (int)sizeof(buf) - 1) remaining = (int)sizeof(buf) - 1;
  while (len < remaining) {
    int r = httpd_req_recv(req, buf + len, remaining - len);
    if (r <= 0) break;
    len += r;
  }
  drain_body(req, len);
  buf[len > 0 ? len : 0] = 0;
  char v[80] = {0};
  if (httpd_query_key_value(buf, "token", v, sizeof(v)) != ESP_OK || v[0] == '\0')
    return send_json(req, "{\"error\":\"missing token\"}");
  if (strlen(v) < 20) return send_json(req, "{\"error\":\"token too short\"}");
  nvs_handle_t h;
  if (nvs_open("laap", NVS_READWRITE, &h) != ESP_OK)
    return send_json(req, "{\"error\":\"nvs open failed\"}");
  nvs_set_str(h, "insTok", v);
  bool ok = nvs_commit(h) == ESP_OK;
  nvs_close(h);
  ESP_LOGI(TAG, "Gitee 改进提案令牌已更新（长度 %u，不回显）", (unsigned)strlen(v));
  return send_json(req, ok ? "{\"ok\":true}" : "{\"error\":\"nvs commit failed\"}");
}

// GET /api/snapshots：自我快照清单；POST /api/snapshots?restore=<全局序号>：
// 请求恢复到快照（0=semantic v1 … 全局顺序 = 文件序×3 + (v-1)，见 laap_snap.cc）。
// handler 只入队（严格校验序号），实际恢复由心跳拍执行（约 10 秒内，日志在
// laap_snap/life 侧）；恢复前当前状态备份到 .pre（后悔药的后悔药）。夜间整理链自动拍（12h 节流）
static esp_err_t h_snapshots(httpd_req_t* req) {
  if (req->method == HTTP_POST) {
    char q[16] = {0}, v[8] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "restore", v, sizeof(v)) == ESP_OK) {
      // 严格解析序号：全数字（首字符须为数字，拒负号/空白）、非空、[0,64)
      // （2026-12-22 审计 P1：恢复会动 life/记忆状态，移出 httpd 任务改排队执行）
      char* end = nullptr;
      long idx = strtol(v, &end, 10);
      if (!isdigit((unsigned char)v[0]) || *end != 0 || idx < 0 || idx >= 64)
        return send_json(req, "{\"ok\":false,\"msg\":\"序号无效（须为数字）\"}");
      drain_body(req, 0);   // 审查 F-P3：POST 无 body 也要排空，防 keep-alive 残余毒化下一请求
      ESP_LOGI(TAG, "收到恢复请求 idx=%ld", idx);
      laap::laapSnapRequestRestore((int)idx);
      return send_json(req, "{\"ok\":true,\"msg\":\"恢复请求已排队，设备将在心跳拍内"
                            "（约 10 秒）执行，建议之后重启设备\"}");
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
  // 审查 F-P3：声明值必须与实际 body 一致——声明 < 实际时循环只读 total 就返回，
  // 余下固件字节残留 keep-alive 连接毒化下一请求（镜像哈希拦得住变砖，拦不住串请求）
  if ((size_t)req->content_len != total)
    return send_json(req, "{\"error\":\"size 与请求体不一致\"}");
  const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
  if (part == nullptr) return send_json(req, "{\"error\":\"无可用 OTA 分区\"}");
  esp_ota_handle_t handle = 0;
  if (esp_ota_begin(part, total, &handle) != ESP_OK)
    return send_json(req, "{\"error\":\"esp_ota_begin 失败（分区忙/空间不足）\"}");
  char buf[2048];   // 8K 栈贴顶（审计 P2）：收包缓冲减半，吞吐损失可忽略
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
// 音量（GET 读当前值；POST 设定 0..100）——人性化：手机面板直接调音量，
// 不用喊"把音量调小"。写走 Application::Schedule 到主循环执行（AudioCodec
// 寄存器操作的线程契约与上游 MCP audio_speaker 工具一致）
static esp_err_t h_volume(httpd_req_t* req) {
  auto codec = Board::GetInstance().GetAudioCodec();
  if (codec == nullptr) return send_json(req, "{\"ok\":false,\"msg\":\"音频编解码器不可用\"}");
  if (req->method == HTTP_GET) {
    char buf[40];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"volume\":%d}", codec->output_volume());
    return send_json(req, std::string(buf));
  }
  int target = -1;
  // 2026-12-23 对抗审查 P1（真根因）：此前用 url_get 解析——它只读 URI 查询串，
  // 而前端把 volume 放在 POST body 里 → 参数恒解析失败 → 音量从未写成功过
  //（"调了音量刷新回原值"）。按 body 解析（h_cfg_post 同款模式）。
  {
    char buf[64] = {0};
    int len = 0;
    int remaining = req->content_len;
    if (remaining > (int)sizeof(buf) - 1) remaining = (int)sizeof(buf) - 1;
    while (len < remaining) {
      int r = httpd_req_recv(req, buf + len, remaining - len);
      if (r <= 0) break;
      len += r;
    }
    drain_body(req, len);
    buf[len > 0 ? len : 0] = 0;
    char v[12] = {0};
    if (httpd_query_key_value(buf, "volume", v, sizeof(v)) == ESP_OK && v[0]) target = atoi(v);
  }
  if (target < 0)
    return send_json(req, "{\"ok\":false,\"msg\":\"缺少 volume 参数\"}");
  if (target > 100) target = 100;
  // 必须按值捕获 codec 指针：Schedule 是延迟执行（主循环下一轮才跑 lambda），
  // 按引用捕获栈上局部变量=执行时悬垂（2026-12-22 复核确认的次级隐患）
  Application::GetInstance().Schedule([codec, target]() { codec->SetOutputVolume(target); });
  char buf[40];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"volume\":%d}", target);
  return send_json(req, std::string(buf));
}

// 重启设备（面板远程重启；回响应后 300ms 再动手，让响应先出门）
static esp_err_t h_reboot(httpd_req_t* req) {
  if (req->method != HTTP_POST) return httpd_resp_send_err(req, HTTPD_405_METHOD_NOT_ALLOWED, "POST only");
  drain_body(req, 0);   // 审查 F-P3：查询串驱动 POST 同款排空（重启前清干净连接）
  ESP_LOGW(TAG, "面板请求重启设备");
  send_json(req, "{\"ok\":true,\"msg\":\"设备正在重启，约 20 秒后恢复\"}");
  vTaskDelay(pdMS_TO_TICKS(300));
  esp_restart();
  return ESP_OK;
}

static void web_task(void*) {
  for (;;) {
    if (!WifiManager::GetInstance().GetIpAddress().empty()) break;
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  httpd_config_t conf = HTTPD_DEFAULT_CONFIG();
  conf.server_port = 8080;        // 80 留给配网模式（WifiConfigurationAp）
  conf.max_uri_handlers = 24;     // 对抗审查 P2：实测路由 21 条（config/ins_token/snapshots/
                                  // volume 各 GET+POST 分立计数），此前 max=21 余量为 0——
                                  // 加路由必静默丢失（历史 P0）。现余量 3，且注册循环检查返回值
  conf.stack_size = 12288;   // OTA 流式写 + TLS 深调用路径余量（8192 曾贴顶，审计 P2）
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
      {.uri = "/api/skill_props", .method = HTTP_POST, .handler = h_skill_props_post},
      {.uri = "/api/ins_token", .method = HTTP_GET, .handler = h_ins_token},
      {.uri = "/api/ins_token", .method = HTTP_POST, .handler = h_ins_token},
      {.uri = "/api/snapshots", .method = HTTP_GET, .handler = h_snapshots},
      {.uri = "/api/snapshots", .method = HTTP_POST, .handler = h_snapshots},
      {.uri = "/api/ota", .method = HTTP_POST, .handler = h_ota_post},
      {.uri = "/api/volume", .method = HTTP_GET, .handler = h_volume},
      {.uri = "/api/volume", .method = HTTP_POST, .handler = h_volume},
      {.uri = "/api/reboot", .method = HTTP_POST, .handler = h_reboot},
  };
  for (auto& r : routes) {
    if (httpd_register_uri_handler(s_server, &r) != ESP_OK)
      ESP_LOGE(TAG, "路由注册失败：%s（max_uri_handlers 溢出？）", r.uri);   // 防静默丢路由（历史 P0 模式）
  }
  ESP_LOGI(TAG, "LAAP 面板就绪：http://%s:8080",
           WifiManager::GetInstance().GetIpAddress().c_str());
  vTaskDelete(nullptr);
}

void laap_web_start() {
  if (xTaskCreate(web_task, "laap_web", 4096, nullptr, 2, nullptr) != pdPASS)
    ESP_LOGE(TAG, "Web 面板任务创建失败");
}
