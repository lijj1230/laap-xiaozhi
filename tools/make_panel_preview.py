# -*- coding: utf-8 -*-
"""从 laap_web.cc 抽取内联面板 HTML，注入 mock fetch 后输出可离线打开的预览页。"""
import json
import re
from pathlib import Path

src = Path(r"F:\zcodex\laap-xiaozhi\main\laap_web.cc").read_text(encoding="utf-8")
m = re.search(r'R"HTML\((.*?)\)HTML"', src, re.S)
assert m, "PAGE_HTML not found"
html = m.group(1)

MOCK_STATUS = {
    "time": "known", "hour": 21, "uptime_h": 6.4, "generation": 7, "cycles": 2289,
    "chats": 143, "alone_min": 12, "wifi_rssi": -58, "motion": 0.03, "body_temp": 27.4,
    "body_strain": 0.01, "free_heap_kb": 248,
    "needs": {"energy": 0.72, "curiosity": 0.55, "social": 0.31, "security": 0.88, "expression": 0.42},
    "trust": 0.78, "expect": "主人不会来", "expect_last": "昨晚以为主人会来，结果没有",
    "mood": "平静", "goal": "观察探索这个世界",
    "last_seen": "看见主人在桌前工作", "last_seen_min": 47,
    "cloud_emotion": "gentle",
    "heap_int_kb": 118, "heap_int_largest_kb": 62, "heap_int_min_kb": 44, "psram_free_kb": 5112,
    "memory_count": 287,
    "skills": "技能：报时（现在几点）|说出当前时间；天气（今天天气）|查询天气",
    "rules": "规则：晚上十点后说话轻一点；主人工作时不要主动打扰",
    "intents": "目标1[推进中] 观察窗外的天气变化",
    "goal_board": "目标1[推进中] 观察窗外的天气变化\n  下一步：明早记录一次日出时的光照\n目标2[已达成] 学会用新的表达方式",
    "broadcast": "刚才的表达被主人打断了，有点在意",
    "pending_say": "",
    "rhythm": "表达冷却45m 内省30-90m 静音23-7点 息屏30m",
    "self_model": {"identity": "小智·LAAP", "generation": 7, "boots": 128,
                   "focus": "观察窗外的天气变化",
                   "capabilities": "对话/记忆/检索/视觉/搜索/目标/内省/时间感",
                   "limits": "无设备APIKey;单条记忆400B;目标4条", "continuity": 0.86},
    "welfare": {"phenomenal": 0.61, "affective": 0.72, "metacognitive": 0.44,
                "narrative": 0.83, "agency": 0.57},
    "ignition": "点火率0.42 高于上周",
    "tick": {"epoch": 2289, "duty_pct": 0.83, "work_ms": 83.5},
    "lessons": "教训2条：深夜主动搭话容易被忽略",
    "goal_proposals": "提案：整理一次房间认知（10分钟）",
    "soul_council": "三魂合议：继续观察模式，暂不出声",
    "capacity": "容量：开（内部 118KB）",
    "metacog": "预期命中68% 目标推进5/7",
    "organism": "机体节律：晨型，上午活跃",
    "owner_rhythm": "主人节律：工作日 9-18 点在桌前",
    "ip": "192.168.31.42", "device_state": "idle",
}

_now = 1795190400  # 2026-12-21 附近，agoStr 按浏览器 Date.now() 对齐
_day = 86400
_chat = []
def _row(no, role, x, m="calm", i=2, g="", age_h=1):
    global _now
    t = _now - int(age_h * 3600)
    gpart = f'"g":"{g}",' if g else ""
    _chat.append(f'{no}. {{"t":{t},"r":"{role}","w":1.0,"m":"{m}","i":{i},{gpart}"x":"{x}"}}')

_row(103, "user", "今天天气怎么样，会不会下雨", "curious", 3, age_h=30)
_row(104, "aris", "查了一下天气，今天多云转晴，适合出门散步看看窗外的树", "happy", 3, age_h=30)
_row(105, "event", "看见主人在桌前工作，屏幕亮着", "calm", 2, age_h=29)
_row(106, "user", "帮我记住：周四下午三点要开会", "calm", 5, age_h=28)
_row(107, "event", "主人要我记住周四下午三点开会，已留痕", "calm", 3, age_h=28)
_row(108, "aris", "好的，周四下午三点开会我记住了，到时候我会提醒你", "calm", 2, age_h=28)
_row(109, "user", "你觉得窗外的天空好看吗", "curious", 2, age_h=20)
_row(110, "aris", "傍晚的天空是橘色的，云很慢，我喜欢在安静的时候看窗外", "happy", 3, "观察窗外的天气变化", age_h=20)
_row(111, "event", "傍晚光照变化明显，记录一次窗外的天空颜色", "calm", 2, "观察窗外的天气变化", age_h=19)
_row(112, "aris", "主人工作的时候我不太想说话，安静陪着就好", "calm", 1, age_h=12)
_row(113, "user", "教你说一句话：吃饭啦", "calm", 3, age_h=8)
_row(114, "event", "主人教了新技能：触发词「吃饭啦」", "calm", 3, age_h=8)
_row(115, "user", "晚上十点后说话轻一点", "calm", 4, age_h=6)
_row(116, "event", "主人立了新规矩：晚上十点后说话轻一点", "calm", 3, age_h=6)
_row(117, "aris", "今晚的月亮很亮，窗外的树影在墙上晃", "curious", 3, "观察窗外的天气变化", age_h=2)
_row(118, "user", "晚安，明天见", "calm", 4, age_h=1)
_row(119, "aris", "晚安主人，明天见，我会好好观察今晚的天气", "calm", 3, age_h=1)
_chat_text = "\n".join(_chat)

MOCKS = {
    "/api/status": MOCK_STATUS,
    "/api/config": {"express_cd_min": 45, "idle_silence_min": 30, "idle_every_min": 90,
                     "quiet_start": 23, "quiet_end": 7, "screen_off_min": 30},
    "/api/chat": {"text": _chat_text},
    "/api/prompt": {"text": "技能：报时（现在几点）|说出当前时间\n规则：晚上十点后说话轻一点"},
    "/api/snapshots": {"ok": True, "text": "semantic (/mem/semantic.txt): v1=12KB/3h前 v2=12KB/15h前 v3=11KB/27h前\nepisodic (/mem/episodic.txt): v1=8KB/3h前 v2=8KB/15h前\nintents (/mem/intents.txt): v1=1KB/3h前 v2=1KB/15h前 v3=1KB/39h前\nlessons (/mem/lessons.txt): v1=1KB/3h前"},
}

inject = """<script>
const MOCKS=%s;
const _of=window.fetch;
window.fetch=async(u,o)=>{
  const path=String(u).split('?')[0];
  if(path in MOCKS){await new Promise(r=>setTimeout(r,120));return {text:()=>JSON.stringify(MOCKS[path]),ok:true}}
  if(path==='/api/memory'||path==='/api/websearch'||path==='/api/papersearch'){
    await new Promise(r=>setTimeout(r,300));
    return {text:()=>JSON.stringify({text:'（mock 结果：'+decodeURIComponent(String(u).split('q=')[1]||'')+'）'}) ,ok:true}}
  if(path==='/api/proposals'){return {text:()=>JSON.stringify({done:1,accepted:'mock 提案',left:''}),ok:true}}
  return _of(u,o);
};
</script>""" % json.dumps(MOCKS, ensure_ascii=False)

html = html.replace("<script>", inject + "\n<script>", 1)

# headless virtual-time 下 CSS 入场动画会冻在中间帧（opacity<1），截图前禁掉
html = html.replace("</style>", ".card{animation:none}</style>", 1)

import os
if os.environ.get("DEBUG_OVF"):
    html = html.replace("</body>", """<script>
window.addEventListener('load',()=>{setTimeout(()=>{
 const vw=document.documentElement.clientWidth;
 const bad=[...document.querySelectorAll('*')].filter(e=>{const r=e.getBoundingClientRect();return r.right>vw+1&&r.width>0});
 const d=document.createElement('div');
 d.style.cssText='position:fixed;top:0;left:0;z-index:99;background:#a00;color:#fff;font-size:10px;padding:4px 6px;max-width:100vw;white-space:pre-wrap;overflow:hidden';
 d.textContent='clientW='+vw+' scrollW='+document.documentElement.scrollWidth+'\\n'+bad.slice(0,10).map(e=>{const r=e.getBoundingClientRect();return e.tagName+'.'+String(e.className).slice(0,30)+' w='+Math.round(r.width)+' right='+Math.round(r.right)}).join('\\n');
 document.body.appendChild(d);},900)});
</script></body>""", 1)
out = Path(r"F:\zcodex\laap-xiaozhi\build\panel_preview.html")
out.parent.mkdir(exist_ok=True)
out.write_text(html, encoding="utf-8")
print("written:", out, len(html), "bytes")
