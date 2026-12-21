#pragma once
// ============================================================
// LAAP-lite 意识组件 —— 存储垫片（Arduino LittleFS → esp_littlefs）
//   conscious 分区挂载在 /conscious；所有意识数据走 laap_fs_*，
//   不让上层感知 VFS 细节（M2 在 laap_life 初始化时挂载）。
//   语义与 LAAP 固件的 LittleFS 用法逐条对齐：原子写=写 .tmp 后 rename。
// ============================================================
#include <string>

namespace laap {

// 挂载 conscious 分区（幂等；挂载失败返回 false，上层打 ERROR 并禁用持久功能）
bool fs_begin();
bool fs_mkdir(const std::string& path);   // 建目录（fopen 不建目录——/mem 须先建）

// 整文件读进 PSRAM 缓冲（大文件瞬态不占内部堆；调用方 heap_caps_free）。
// maxBytes 超限截断；失败返回 nullptr。适用：recall/新颖度/日记尾页等热路径
char* fs_read_alloc(const std::string& path, size_t maxBytes, size_t& len);

bool fs_read(const std::string& path, std::string& out);   // 不存在=false
bool fs_write(const std::string& path, const std::string& content);          // 原子：tmp+rename
// 裸缓冲原子写（大文件重写用：调用方在 PSRAM 里拼结果——内部堆放不下连续大块，
// std::string 增长失败在 -fno-exceptions 下=abort）
bool fs_write_buf(const std::string& path, const char* data, size_t len);
bool fs_append(const std::string& path, const std::string& line);            // 追加一行（含\n）
bool fs_remove(const std::string& path);
bool fs_rename(const std::string& from, const std::string& to);   // 快照轮换用
bool fs_exists(const std::string& path);
size_t fs_size(const std::string& path);
uint32_t fs_mtime(const std::string& path);   // mtime epoch 秒（不可得=0）
char fs_last_char(const std::string& path);   // 末字节（空/缺/未挂载=0）——残尾检查用，不整读文件

}  // namespace laap
