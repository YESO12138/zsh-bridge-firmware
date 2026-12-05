#include "zs_scene.h"
#include <ArduinoJson.h>
#include <Preferences.h>
#include "zs_login.h"

namespace zsscene {

static String cached_home_id() {
  Preferences p;
  p.begin("zshbridge", true);
  String gid = p.getString("zs_gid", "");
  p.end();
  return gid;
}

static void cache_home_id(const String &gid) {
  Preferences p;
  p.begin("zshbridge", false);
  p.putString("zs_gid", gid);
  p.end();
}

// homeId:缓存优先,无则调 location.list 自动发现(result[0].gid)
static bool ensure_home_id(String &gid, String &err) {
  gid = cached_home_id();
  if (gid.length()) return true;
  String r = zslogin::api_call("smartlife.m.life.group.location.list", "7.0", "", true, err);
  if (!r.length()) return false;
  JsonDocument d;
  if (deserializeJson(d, r) != DeserializationError::Ok) {
    err = "家庭列表解析失败";
    return false;
  }
  JsonObject first = d["result"][0].as<JsonObject>();
  if (!first) {
    err = "账号下无家庭";
    return false;
  }
  gid = String(first["gid"].as<int64_t>());
  if (!gid.length()) {
    err = "gid 为空";
    return false;
  }
  cache_home_id(gid);
  Serial.printf("[scene] homeId=%s 已缓存\n", gid.c_str());
  return true;
}

bool fetch(std::vector<SceneInfo> &out, String &err) {
  String gid;
  if (!ensure_home_id(gid, err)) return false;
  String post = String("{\"params\":{\"filterNewGeofence\":false,\"filterStruct\":false,"
                       "\"gid\":\"") + gid + "\"}}";
  String r = zslogin::api_call("smartlife.m.scene.rule.simple.query", "1.0", post, true, err);
  if (!r.length()) return false;
  JsonDocument d;
  if (deserializeJson(d, r) != DeserializationError::Ok) {
    err = "场景响应解析失败";
    return false;
  }
  for (JsonObject s : d["result"].as<JsonArray>()) {
    SceneInfo si;
    si.rule_id = String((const char *)(s["id"] | ""));
    si.name = String((const char *)(s["name"] | ""));
    si.enabled = s["enabled"] | false;
    for (JsonObject a : s["actions"].as<JsonArray>()) {
      SceneAction act;
      act.entity_id = String((const char *)(a["entityId"] | ""));
      act.val = "toggle";  // 默认通配
      JsonObject prop = a["executorProperty"];
      for (JsonPair kv : prop) {
        act.dp = String(kv.key().c_str());
        if (kv.value().is<const char *>())
          act.val = String(kv.value().as<const char *>());
        else if (kv.value().is<bool>())
          act.val = kv.value().as<bool>() ? "true" : "false";
        else
          act.val = String(kv.value().as<int>());
      }
      if (act.entity_id.length() && act.dp.length()) si.actions.push_back(act);
    }
    if (si.rule_id.length() && si.name.length()) out.push_back(si);
  }
  return out.size() > 0;
}

bool run(const String &rule_id, String &err) {
  String post = String("{\"ruleId\":\"") + rule_id + "\"}";
  String r = zslogin::api_call("smartlife.m.linkage.rule.trigger", "1.0", post, true, err);
  if (r.length()) Serial.printf("[scene] 执行 %s OK\n", rule_id.c_str());
  return r.length() > 0;
}

}  // namespace zsscene
