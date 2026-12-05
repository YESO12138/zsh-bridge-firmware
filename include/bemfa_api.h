#pragma once
#include <Arduino.h>

// ============================================================
// bemfa 云端主题管理 API(官方文档 cloud.bemfa.com/docs/src/api_device.html)
// createTopic/deleteTopic 只需 uid 私钥,无需控制台账号密码
//
// ⚠️ 云类别 type(官方语义,2026-12-05 实验实证):
//    1 = MQTT 设备云(米家/小爱入口必须挂这里)
//    3 = TCP 智能云(小爱收不到命令)
//    曾误解为 3=MQTT——旧固件建云主题全进了 TCP 云,需用一键迁移搬到 MQTT 云
// ============================================================
namespace bemfa_api {

static const int CLOUD_MQTT = 1;
static const int CLOUD_TCP = 3;

// 创建主题到指定云
bool create_topic(const char *uid, const char *topic, int type, const char *name);

// 删除主题(type 必须与主题所在云一致)
bool delete_topic(const char *uid, const char *topic, int type);

// 查询 uid 名下指定云的主题列表(原始 JSON,web 页直接展示)
String all_topics(const char *uid, int type);

}  // namespace bemfa_api
