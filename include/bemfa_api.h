#pragma once
#include <Arduino.h>

// ============================================================
// bemfa 云端主题管理 API(官方文档 cloud.bemfa.com/docs/src/api_device.html)
// createTopic/deleteTopic 只需 uid 私钥,无需控制台账号密码
// ============================================================
namespace bemfa_api {

// 创建主题(type=3 为 MQTT 设备云,米家/小爱入口必须挂这里)
bool create_topic(const char *uid, const char *topic, int type, const char *name);

// 删除主题
bool delete_topic(const char *uid, const char *topic, int type);

// 查询 uid 名下指定云的主题列表(原始 JSON,web 页直接展示)
// type: 1=TCP智能云 3=MQTT设备云
String all_topics(const char *uid, int type);

}  // namespace bemfa_api
