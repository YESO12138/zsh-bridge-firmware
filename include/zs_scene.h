#pragma once
#include <Arduino.h>
#include <vector>

// ============================================================
// 智好生活场景(一键执行 + 语音绑定)
// 链路(抓包/解密实锤):
//   homeId  = smartlife.m.life.group.location.list (v7.0, 会话) → result[0].gid
//   场景列表 = m.scene.rule.simple.query (v1.0, 会话+gid)
//              postData {"params":{"filterNewGeofence":false,"filterStruct":false,"gid":"..."}}
//              → result[]{id(=ruleId), name, enabled, ...}
//   执行    = smartlife.m.linkage.rule.trigger (v1.0, 会话) postData {"ruleId":"..."}
// ============================================================
namespace zsscene {

// 场景动作指纹(面板场景按钮探测:爆发状态 vs 指纹匹配)
struct SceneAction {
  String entity_id;
  String dp;
  String val;   // "toggle" 视为通配
};

struct SceneInfo {
  String rule_id;
  String name;
  bool enabled;
  std::vector<SceneAction> actions;
};

// 拉取场景列表(自动发现 homeId 并缓存);失败返回 false
bool fetch(std::vector<SceneInfo> &out, String &err);

// 执行场景(语音链路:bemfa kind=scene → on → run)
bool run(const String &rule_id, String &err);

}  // namespace zsscene
