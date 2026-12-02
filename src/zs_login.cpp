#include "zs_login.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <mbedtls/md.h>
#include <mbedtls/base64.h>
#include <esp_random.h>
#include <algorithm>
#include "config_store.h"

// ============================================================
// 智好生活云端登录链(native 算法还原:sign=HMAC-SHA256,密码=MD5 链)
// ============================================================
namespace zslogin {

static const char *APP_KEY = "88g5sjv9fyyume4k9ws8";
static const char *APP_SECRET = "8kdnusxte3hu4atdr84rcd57ecmykhvr";
static const char *CH_KEY = "323d3c61";
static const char *PKG = "com.deepsmarthome.dsh";
static const char *SIG_MD5 =
    "21:3D:D7:AA:F0:A5:0A:AF:83:D1:61:06:2C:33:A3:76:46:E6:3E:87:CA:CA:E2:43:"
    "05:1A:22:AA:2E:EB:2B:EB";
static const char *INSTALL_TOKEN = "vfawes8cnxqprmsrcst9etsmhjjhq83s";
static const char *API_HOST = "https://a1-cn.aideepsmart.com/api.json";
static const char *WL[] = {"a", "v", "lat", "lon", "lang", "deviceId", "appVersion",
                           "ttid", "h5", "h5Token", "os", "clientId", "post", "time",
                           "requestId", "et", "n4h5", "sid", "chKey", "sp"};

static String key183() {
  return String(PKG) + "_" + SIG_MD5 + "_" + INSTALL_TOKEN + "_" + APP_SECRET;
}

static String hmac_sha256_hex(const String &key, const String &msg) {
  uint8_t out[32];
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  mbedtls_md_hmac(info, (const uint8_t *)key.c_str(), key.length(),
                  (const uint8_t *)msg.c_str(), msg.length(), out);
  String hex;
  hex.reserve(64);
  const char *H = "0123456789abcdef";
  for (int i = 0; i < 32; i++) {
    hex += H[out[i] >> 4];
    hex += H[out[i] & 0xf];
  }
  return hex;
}

static String md5_hex(const String &text) {
  uint8_t out[16];
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
  mbedtls_md(info, (const uint8_t *)text.c_str(), text.length(), out);
  String hex;
  hex.reserve(32);
  const char *H = "0123456789abcdef";
  for (int i = 0; i < 16; i++) {
    hex += H[out[i] >> 4];
    hex += H[out[i] & 0xf];
  }
  return hex;
}

// 登录 passwd 变换:md5 → base64(反编译实锤,无 swap)
static String md5_b64(const String &text) {
  uint8_t d[16];
  size_t olen = 0;
  const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_MD5);
  mbedtls_md(info, (const uint8_t *)text.c_str(), text.length(), d);
  unsigned char b64[32];
  mbedtls_base64_encode(b64, sizeof(b64), &olen, d, 16);
  return String((const char *)b64);
}

static String url_encode(const String &s) {
  const char *H = "0123456789ABCDEF";
  String out;
  out.reserve(s.length() * 3);
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = (uint8_t)s[i];
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += H[c >> 4];
      out += H[c & 0xf];
    }
  }
  return out;
}

String sign_params(const std::vector<std::pair<String, String>> &params) {
  std::vector<std::pair<String, String>> sel;
  for (const auto &p : params) {
    for (const char *w : WL) {
      if (p.first == w && p.second.length()) {
        sel.push_back(p);
        break;
      }
    }
  }
  std::sort(sel.begin(), sel.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  String msg;
  for (size_t i = 0; i < sel.size(); i++) {
    if (i) msg += "||";
    msg += sel[i].first + "=" + sel[i].second;
  }
  return hmac_sha256_hex(key183(), msg);
}

static String api_post(const String &a_method, std::vector<std::pair<String, String>> params,
                       const String &sid, String &resp_raw) {
  params.push_back({"a", a_method});
  params.push_back({"appVersion", "6.0.0"});
  params.push_back({"appRnVersion", "5.92"});
  params.push_back({"channel", "sdk"});
  params.push_back({"deviceId", "5c0e6b4752ae6f2e162bde4ed40665b4242acfa5e785"});
  params.push_back({"platform", "Pixel 9 Pro"});
  params.push_back({"requestId", String((uint32_t)esp_random(), HEX) + String((uint32_t)esp_random(), HEX)});
  params.push_back({"chKey", CH_KEY});
  params.push_back({"lang", "zh_Hans_CN"});
  params.push_back({"clientId", APP_KEY});
  params.push_back({"osSystem", "16"});
  params.push_back({"os", "Android"});
  params.push_back({"timeZoneId", "Asia/Shanghai"});
  params.push_back({"ttid", "android"});
  params.push_back({"cp", "gzip"});
  params.push_back({"et", "3"});
  params.push_back({"v", "1.0"});
  params.push_back({"deviceCoreVersion", "6.2.0"});
  params.push_back({"sdkVersion", "6.2.0"});
  params.push_back({"bizBaseVersion", "6.0.0"});
  params.push_back({"time", String((uint32_t)time(nullptr))});
  if (sid.length()) params.push_back({"sid", sid});
  params.push_back({"sign", sign_params(params)});

  String body;
  for (size_t i = 0; i < params.size(); i++) {
    if (i) body += "&";
    body += params[i].first + "=" + url_encode(params[i].second);
  }

  WiFiClientSecure secure;
  secure.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(secure, API_HOST)) return "";
  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  http.addHeader("User-Agent", "Thing-UA=APP/Android/1.1.7/SDK/6.2.0");
  int code = http.POST(body);
  resp_raw = http.getString();
  http.end();
  Serial.printf("[zs] %s -> http %d (%d B)\n", a_method.c_str(), code, resp_raw.length());
  if (code != 200) return "";
  return resp_raw;
}

// 兼容两种错误格式:{errorMsg,errorCode} 与 Tuya 标准 {code,msg}
static String err_msg(JsonDocument &doc, String &raw) {
  String m = doc["errorMsg"] | "";
  if (!m.length()) m = doc["msg"] | "";
  String c = doc["errorCode"] | (doc["code"] | "");
  String code_s = c.length() ? ("[" + c + "] ") : String("");
  return code_s + m + (m.length() ? "" : ("原始响应: " + raw.substring(0, 160)));
}

LoginResult login_and_configure(const String &country_code, const String &mobile,
                                const String &password, BridgeConfig &cfg) {
  LoginResult r;
  r.ok = false;
  String passwd = md5_b64(password);

  // 1) 密码预检 → token
  String resp1;
  String r1 = api_post("thing.m.user.password.check.token.create",
                       {{"countryCode", country_code}, {"mobile", mobile},
                        {"passwd", passwd}},
                       "", resp1);
  if (r1.length() == 0) {
    r.msg = "预检请求失败(网络/TLS 被拒)";
    return r;
  }
  JsonDocument d1;
  if (deserializeJson(d1, r1) != DeserializationError::Ok) {
    r.msg = "预检响应解析失败: " + r1.substring(0, 120);
    return r;
  }
  String token = d1["data"]["token"] | "";
  Serial.printf("[zs] 预检: success=%d err=%s token=%s\n",
                (int)(d1["success"] | 0),
                (const char *)(d1["errorMsg"] | ""), token.c_str());
  Serial.printf("[zs] 预检原始响应(%d B): %s\n", resp1.length(), resp1.c_str());
    bool ok1 = (d1["success"] | false) || ((d1["code"] | 0) == 200);
  if (!ok1) {
    r.msg = "预检被拒: " + err_msg(d1, resp1);
    return r;
  }

  // 2) 登录
  String resp2;
  String r2 = api_post("thing.m.user.mobile.passwd.login",
                       {{"countryCode", country_code}, {"mobile", mobile},
                        {"passwd", passwd},
                        {"options", "{\"group\":1}"},
                        {"token", token},
                        {"ifencrypt", "1"}},
                       "", resp2);
  if (r2.length() == 0) {
    r.msg = "登录请求失败(网络/TLS 被拒)";
    return r;
  }
  JsonDocument d2;
  if (deserializeJson(d2, r2) != DeserializationError::Ok) {
    r.msg = "登录响应解析失败";
    return r;
  }
    bool ok2 = (d2["success"] | false) || ((d2["code"] | 0) == 200);
  if (!ok2) {
    r.msg = "登录被拒: " + err_msg(d2, resp2);
    return r;
  }
  JsonObject user = d2["data"].as<JsonObject>();
  r.sid = user["sid"] | "";
  r.accessToken = user["accessToken"] | "";
  r.ecode = user["ecode"] | "";
  r.ownerId = user["uid"] | "";
  if (!r.ownerId.length()) r.ownerId = user["username"] | "";

  // 3) MQTT 凭据派生(还原算法:纯标准 MD5)
  String k183 = key183();
  String h1 = md5_hex(k183);
  String data2 = h1.substring(0, 32) + r.ecode;
  String h2 = md5_hex(data2);
  r.mqtt_pass = h2.substring(8, 24);
  // 用户名 mb 段 = 登录响应的 sid(实测 sid 即 MQTT 用户名的 ay 段)
  r.mqtt_user = "p" + r.ownerId + "_v1_" + APP_KEY + "_" + CH_KEY + "_mb_" + r.sid;

  // 4) 填充配置并保存
  strlcpy(cfg.tuya_user, r.mqtt_user.c_str(), sizeof(cfg.tuya_user));
  strlcpy(cfg.tuya_pass, r.mqtt_pass.c_str(), sizeof(cfg.tuya_pass));
  // clientId 格式必须与 App 一致:PKG_mb_<44位设备ID>_<32位随机>_DEFAULT(否则 broker rc=2 拒绝)
  const char *DEV_ID = "5c0e6b4752ae6f2e162bde4ed40665b4242acfa5e785";
  String cid = String(PKG) + "_mb_" + DEV_ID + "_" + String((uint32_t)esp_random(), HEX) +
               String((uint32_t)esp_random(), HEX) + String((uint32_t)esp_random(), HEX) +
               String((uint32_t)esp_random(), HEX) + "_DEFAULT";
  strlcpy(cfg.tuya_client_id, cid.c_str(), sizeof(cfg.tuya_client_id));
  strlcpy(cfg.zs_mobile, mobile.c_str(), sizeof(cfg.zs_mobile));
  strlcpy(cfg.zs_pass, password.c_str(), sizeof(cfg.zs_pass));
  config_save(cfg);

  r.ok = true;
  r.msg = "登录成功,涂鸦凭据已自动配置";
  return r;
}

}  // namespace zslogin
