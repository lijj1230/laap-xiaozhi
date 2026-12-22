#pragma once
// ============================================================
//  意识自我快照/回滚（移植自 laap-esp32 laap_snap v3.76e，语义保留）。
//  夜间整理链（moodApply/applyTidyOps 删记忆改情绪）是自进化写载体——
//  快照是它的后悔药：三版本轮换 + 12h 节流 + 恢复前 .pre 备份 +
//  空快照/内容校验拒绝恢复（审计 2026-12-21：移植时整体遗漏，RSI 裸奔）。
// ============================================================
#include <string>

namespace laap {

bool laapSnapMake(const char* name, bool force);   // 单文件快照（12h 节流；force=跳过节流）
void laapSnapAll(bool force);                      // 全部受管文件
bool laapSnapRestore(const char* name, int ver);   // 恢复 v1..v3（原状态先存 .pre）
std::string laapSnapListText();                    // 人读清单（面板用）
bool laapSnapRestoreByIndex(int idx);              // 面板端点用：全局顺序号（0=第1文件v1）
// 队列化恢复（审计 P1，2026-12-22）：httpd 任务只入队不执行——恢复要改写自我文件，
// 与心跳写点零互斥会竞争；心跳拍尾单写者统一取走执行
void laapSnapRequestRestore(int idx);              // 入队恢复请求（非法 idx 即拒；新请求覆盖旧请求）
int laapSnapTakeRestoreRequest();                  // 心跳拍尾原子取走并清队（-1=无请求）

}  // namespace laap
