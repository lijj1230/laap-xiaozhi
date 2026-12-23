#!/usr/bin/env python3
"""laap 灵台面板全端点后端闭环测试（副作用安全版）

用法:
    python test_panel_api.py [http://设备IP:8080]

设计原则:
- 只读端点全量验证结构与关键字段
- 写端点用"写同值回读"闭环（验证写路径真实生效且无副作用）
- 破坏性操作（真刷固件/真恢复快照/真清空/真重启）只测拒绝与错误反馈路径
- rules/skills 真实写入会污染用户数据，只测空 body 错误反馈
"""
import sys, json, urllib.request, urllib.parse

BASE = (sys.argv[1] if len(sys.argv) > 1 else 'http://10.146.127.197:8080').rstrip('/')
results = []

def req(method, path, body=None, ctype=None, timeout=12):
    r = urllib.request.Request(BASE + path, method=method,
        data=body.encode() if body is not None else None,
        headers={'Content-Type': ctype} if ctype else {})
    with urllib.request.urlopen(r, timeout=timeout) as resp:
        return resp.status, resp.read().decode('utf-8', 'replace')

def check(name, ok, detail=''):
    results.append((name, ok))
    print(('PASS ' if ok else 'FAIL ') + name + (('  — ' + detail) if detail else ''))

# 1 首页
st, body = req('GET', '/')
check('GET / 面板 HTML', st == 200 and '灵台' in body, f'{len(body)}B')

# 2 status
st, body = req('GET', '/api/status')
d = json.loads(body) if st == 200 else {}
check('GET /api/status', st == 200 and 'device_state' in d and 'ip' in d,
      f"ip={d.get('ip')} state={d.get('device_state')}")

# 3 chat
st, body = req('GET', '/api/chat?n=5')
d = json.loads(body) if st == 200 else {}
check('GET /api/chat', st == 200 and 'text' in d, f"{len(d.get('text',''))}B")

# 4 memory
st, body = req('GET', '/api/memory?q=' + urllib.parse.quote('小智'))
d = json.loads(body) if st == 200 else {}
check('GET /api/memory', st == 200 and 'text' in d)

# 5 prompt
st, body = req('GET', '/api/prompt')
d = json.loads(body) if st == 200 else {}
check('GET /api/prompt', st == 200 and 'text' in d)

# 6 config 读
st, body = req('GET', '/api/config')
cfg = json.loads(body) if st == 200 else {}
check('GET /api/config', st == 200 and 'express_cd_min' in cfg, str(cfg)[:80])

# 7 config 写同值回读闭环（无副作用，验证写路径真实生效）
if cfg:
    keys = ['express_cd_min', 'express_day_max', 'soulmeet_day_max', 'idle_silence_min',
            'idle_every_min', 'quiet_start', 'quiet_end', 'screen_off_min']
    form = '&'.join(f'{k}={cfg[k]}' for k in keys)
    st, body = req('POST', '/api/config', form, 'application/x-www-form-urlencoded')
    d = json.loads(body) if st == 200 else {}
    same = st == 200 and all(str(d.get(k)) == str(cfg.get(k)) for k in keys)
    check('POST /api/config 写同值回读', same)

# 8 rules 空 body 错误反馈（真实写入会污染规则表，不测）
st, body = req('POST', '/api/rules', '')
check('POST /api/rules 空 body 错误反馈', st == 200 and 'error' in json.loads(body))

# 9 skills 空 body 错误反馈（真实写入会污染技能表，不测）
st, body = req('POST', '/api/skills', '')
check('POST /api/skills 空 body 错误反馈', st == 200 and 'error' in json.loads(body))

# 10 proposals accept（无提案时为安全反馈）
st, body = req('POST', '/api/proposals?accept=1')
d = json.loads(body) if st == 200 else {}
check('POST /api/proposals?accept=1', st == 200 and 'done' in d, f"done={d.get('done')}")

# 11 proposals 无参数
st, body = req('POST', '/api/proposals')
check('POST /api/proposals 无参数反馈', st == 200 and 'error' in json.loads(body))

# 12 skill_props 无效序号
st, body = req('POST', '/api/skill_props?accept=9')
d = json.loads(body) if st == 200 else {}
check('POST /api/skill_props 无效序号反馈', st == 200 and ('msg' in d or 'error' in d), str(d)[:60])

# 13 ins_token GET（只回布尔，永不回显——安全属性一并验证）
st, body = req('GET', '/api/ins_token')
d = json.loads(body) if st == 200 else {}
no_leak = 'configured' in d and len(d) == 1
check('GET /api/ins_token（只回布尔不泄漏）', st == 200 and no_leak, f"configured={d.get('configured')}")

# 14 ins_token 短令牌拒绝
st, body = req('POST', '/api/ins_token', 'token=short', 'application/x-www-form-urlencoded')
check('POST /api/ins_token 短令牌拒绝', st == 200 and 'error' in json.loads(body))

# 15 snapshots 读
st, body = req('GET', '/api/snapshots')
d = json.loads(body) if st == 200 else {}
check('GET /api/snapshots', st == 200 and 'text' in d)

# 16 snapshots 无效序号拒绝（真恢复是破坏性操作，只测拒绝路径）
st, body = req('POST', '/api/snapshots?restore=999')
check('POST /api/snapshots 无效序号拒绝', st == 200 and json.loads(body).get('ok') is False)

# 17 volume 读
st, body = req('GET', '/api/volume')
d = json.loads(body) if st == 200 else {}
v0 = d.get('volume')
check('GET /api/volume', st == 200 and d.get('ok') is True and v0 is not None, f'volume={v0}')

# 18 volume 写同值回读闭环（2.9.5 悬垂引用 bug 的回归测试：写路径必须真实生效）
if v0 is not None:
    st, body = req('POST', '/api/volume', f'volume={v0}', 'application/x-www-form-urlencoded')
    ok1 = st == 200 and json.loads(body).get('ok') is True
    _, body2 = req('GET', '/api/volume')
    v1 = json.loads(body2).get('volume')
    check('POST /api/volume 写同值回读闭环（2.9.5 回归）', ok1 and v1 == v0,
          f'written={v0} readback={v1}')

# 19 ota 无参数拒绝（真刷固件是破坏性操作，只测拒绝路径）
st, body = req('POST', '/api/ota')
check('POST /api/ota 无参数拒绝', st == 200 and 'error' in json.loads(body))

# 20 websearch（依赖外网，宽松判定）
try:
    st, body = req('GET', '/api/websearch?q=' + urllib.parse.quote('天气'), timeout=18)
    d = json.loads(body) if st == 200 else {}
    check('GET /api/websearch', st == 200 and 'text' in d, d.get('text', '')[:30])
except Exception as e:
    check('GET /api/websearch', False, str(e)[:60])

npass = sum(1 for _, ok in results if ok)
print(f'\n=== {npass}/{len(results)} PASS ===')
sys.exit(0 if npass == len(results) else 1)
