#pragma once
#include <Arduino.h>
#include <vector>

// ============================================================
// 子设备表(devId + localKey):登录自动发现时填充
// 用途:smart/device/in/<devId> 通道消息的解密尝试 + 通配订阅
// ============================================================
namespace zdevtab {

struct Entry {
  char dev_id[26];
  char local_key[20];
  char name[17];
};

extern std::vector<Entry> subs;

void load();              // NVS → RAM(开机调用)
void save();              // RAM → NVS(发现后调用)
void clear();
String dump();            // 调试用列表

}  // namespace zdevtab
