#include "bemfa_api.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>

// ============================================================
// bemfa 云端主题管理 API 实现
// createTopic: POST https://pro.bemfa.com/v1/createTopic (JSON, uid 即鉴权)
// allTopic:    GET  http://apis.bemfa.com/vb/api/v2/allTopic?openID=uid&type=N
// ============================================================
namespace bemfa_api {

static String post_json(const char *url, const String &body) {
  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(secure, url)) return "{\"code\":-100,\"message\":\"http begin fail\"}";
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  String resp = http.getString();
  http.end();
  if (code != 200) {
    Serial.printf("[bemfa_api] POST %s -> http %d\n", url, code);
    return "{\"code\":" + String(code) + ",\"message\":\"http error\"}";
  }
  return resp;
}

bool create_topic(const char *uid, const char *topic, int type, const char *name) {
  JsonDocument doc;
  doc["uid"] = uid;
  doc["topic"] = topic;
  doc["type"] = type;
  if (name && name[0]) doc["name"] = name;
  String body;
  serializeJson(doc, body);
  String resp = post_json("https://pro.bemfa.com/v1/createTopic", body);
  Serial.printf("[bemfa_api] create %s type%d -> %s\n", topic, type, resp.c_str());
  return resp.indexOf("\"code\":0") >= 0;
}

bool delete_topic(const char *uid, const char *topic, int type) {
  JsonDocument doc;
  doc["uid"] = uid;
  doc["topic"] = topic;
  doc["type"] = type;
  String body;
  serializeJson(doc, body);
  String resp = post_json("https://pro.bemfa.com/v1/deleteTopic", body);
  Serial.printf("[bemfa_api] delete %s -> %s\n", topic, resp.c_str());
  return resp.indexOf("\"code\":0") >= 0;
}

String all_topics(const char *uid, int type) {
  WiFiClient plain;
  HTTPClient http;
  http.setTimeout(8000);
  String url = String("http://apis.bemfa.com/vb/api/v2/allTopic?openID=") + uid + "&type=" + type;
  if (!http.begin(plain, url)) return "{\"code\":-100,\"message\":\"http begin fail\"}";
  int code = http.GET();
  String resp = http.getString();
  http.end();
  if (code != 200) {
    Serial.printf("[bemfa_api] GET allTopic -> http %d\n", code);
    return "{\"code\":" + String(code) + ",\"message\":\"http error\"}";
  }
  return resp;
}

}  // namespace bemfa_api
