#include "zs_login.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <mbedtls/md.h>
#include <mbedtls/gcm.h>
#include <mbedtls/base64.h>
#include <esp_random.h>
#include <algorithm>
#include <Preferences.h>
#include "config_store.h"
#include "zlog.h"
#include "zdevtab.h"

// ============================================================
// 智好生活云端登录链(6.0.0 完整加密协议,2026-12-02 全链破解):
//   encKey    = HMAC-SHA256(key=requestId, msg=KEY183).hex[:16]  (ASCII 串即 AES key)
//   postData  = base64(nonce12 + AES-128-GCM(明文JSON) + tag16), AAD 无
//   sign      = HMAC-SHA256(KEY183, 白名单参数"||"连接)
//               其中 postData → swap32(md5hex(postData))
//               swap32(s)=s[8:16]+s[0:8]+s[24:32]+s[16:24]
//   步骤1 mobile.token.get (v=1.0)  → token
//   步骤2 mobile.passwd.login (v=3.0, ifencrypt=0, passwd=md5hex)
//   响应外层 {"t","sign","result"} → GCM 解密 → {"success","result":{sid,ecode,uid,...}}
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
static const char *COUNTRY = "86";
static const char *WL[] = {"a", "v", "lat", "lon", "lang", "deviceId", "appVersion",
                           "ttid", "h5", "h5Token", "os", "clientId", "postData", "time",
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

// sign 白名单里的 postData 替换值:s[8:16]+s[0:8]+s[24:32]+s[16:24]
static String swap32(const String &hex32) {
  if (hex32.length() < 32) return hex32;
  return hex32.substring(8, 16) + hex32.substring(0, 8) +
         hex32.substring(24, 32) + hex32.substring(16, 24);
}

// encKey = HMAC-SHA256(requestId, KEY183) 的 hex 前 16 个 ASCII 字符
static String enc_key(const String &request_id, const String &ecode) {
  String msg = key183();
  if (ecode.length()) msg += "_" + ecode;
  return hmac_sha256_hex(request_id, msg).substring(0, 16);
}

// AES-128-GCM 加密 → base64(nonce12 + ct + tag16)
static String gcm_encrypt_b64(const String &key16, const String &plain) {
  uint8_t nonce[12];
  for (int i = 0; i < 12; i++) nonce[i] = (uint8_t)esp_random();
  size_t in_len = plain.length();
  size_t out_len = 12 + in_len + 16;
  uint8_t *out = (uint8_t *)malloc(out_len);
  if (!out) return "";
  memcpy(out, nonce, 12);
  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int r = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES,
                             (const uint8_t *)key16.c_str(), 128);
  if (r == 0) {
    r = mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_ENCRYPT, in_len,
                                  nonce, 12, nullptr, 0,
                                  (const uint8_t *)plain.c_str(), out + 12,
                                  16, out + 12 + in_len);
  }
  mbedtls_gcm_free(&ctx);
  if (r != 0) {
    free(out);
    return "";
  }
  // b64 输出 = 4*ceil(out_len/3)+1,堆分配(loop 栈余量紧张)
  size_t b64_cap = 4 * ((out_len + 2) / 3) + 1;
  unsigned char *b64 = (unsigned char *)malloc(b64_cap);
  if (!b64) {
    free(out);
    return "";
  }
  size_t b64_len = 0;
  r = mbedtls_base64_encode(b64, b64_cap, &b64_len, out, out_len);
  free(out);
  if (r != 0) {
    free(b64);
    return "";
  }
  String s((const char *)b64);
  free(b64);
  return s;
}

// base64(nonce+ct+tag) → 明文 JSON 串;失败返回空
static String gcm_decrypt_b64(const String &key16, const String &b64) {
  // 解码缓冲堆分配(登录响应 ~2KB,栈上 4KB 会压爆 loop 任务)
  size_t raw_cap = b64.length() * 3 / 4 + 16;
  unsigned char *raw = (unsigned char *)malloc(raw_cap);
  if (!raw) return "";
  size_t raw_len = 0;
  int dr = mbedtls_base64_decode(raw, raw_cap, &raw_len,
                                 (const unsigned char *)b64.c_str(), b64.length());
  if (dr != 0) {
    free(raw);
    return "";
  }
  if (raw_len < 28) {
    free(raw);
    return "";
  }
  size_t ct_len = raw_len - 28;
  uint8_t *pt = (uint8_t *)malloc(ct_len + 1);
  if (!pt) {
    free(raw);
    return "";
  }
  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  int r = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES,
                             (const uint8_t *)key16.c_str(), 128);
  String out;
  if (r == 0) {
    r = mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_DECRYPT, ct_len,
                                  raw, 12, nullptr, 0,
                                  raw + 12, pt, 16, raw + 12 + ct_len);
    if (r == 0) {
      pt[ct_len] = 0;
      out = String((const char *)pt);
    }
  }
  mbedtls_gcm_free(&ctx);
  free(pt);
  free(raw);
  return out;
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
  String post_b64;
  for (const auto &p : params)
    if (p.first == "postData") post_b64 = p.second;
  std::vector<std::pair<String, String>> sel;
  for (const auto &p : params) {
    String v = p.second;
    if (p.first == "postData" && v.length()) v = swap32(md5_hex(v));
    for (const char *w : WL) {
      if (p.first == w && v.length()) {
        sel.push_back({p.first, v});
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

// 发一个 api.json 请求;post_json 非空时加密为 postData;sid 非空时带会话参数
// ⚠️ 有会话的请求 postData/响应用 KEY183_ecode 密钥,无会话用裸 KEY183(抓包实测)
static String api_post(const String &a_method, const String &v,
                       const String &post_json, const String &sid,
                       const String &ecode,
                       String &resp_raw, String &reqid_out) {
  String reqid = String((uint32_t)esp_random(), HEX) + "-" +
                 String((uint32_t)esp_random(), HEX) + "-" +
                 String((uint32_t)esp_random(), HEX) + "-" +
                 String((uint32_t)esp_random(), HEX) + "-" +
                 String((uint32_t)esp_random(), HEX);
  std::vector<std::pair<String, String>> params = {
      {"a", a_method}, {"v", v}, {"et", "3"}, {"cp", "gzip"},
      {"appVersion", "6.0.0"}, {"appRnVersion", "5.92"}, {"channel", "sdk"},
      {"deviceId", "5c0e6b4752ae6f2e162bde4ed40665b4242acfa5e785"},
      {"chKey", CH_KEY}, {"osSystem", "16"}, {"ttid", "android"},
      {"sdkVersion", "6.2.0"}, {"platform", "Pixel 9 Pro"}, {"requestId", reqid},
      {"lang", "zh_Hans_CN"}, {"clientId", APP_KEY}, {"os", "Android"},
      {"timeZoneId", "Asia/Shanghai"}, {"bizBaseVersion", "6.0.0"},
      {"deviceCoreVersion", "6.2.0"}, {"time", String((uint32_t)time(nullptr))}};
  reqid_out = reqid;
  if (sid.length()) params.push_back({"sid", sid});
  if (post_json.length()) {
    String enc = gcm_encrypt_b64(enc_key(reqid, sid.length() ? ecode : String("")), post_json);
    if (!enc.length()) {
      Serial.println("[zs] postData 加密失败");
      return "";
    }
    params.push_back({"postData", enc});
  }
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

// 外层 {"t","sign","result"} → GCM 解密 → 内层信封 JSON;失败返回空
// 有会话的请求响应用 KEY183_ecode 密钥(抓包实测),无会话用裸 KEY183
static String decrypt_response(const String &request_id, const String &raw,
                               const String &ecode) {
  JsonDocument doc;
  if (deserializeJson(doc, raw) != DeserializationError::Ok) return "";
  const char *result = doc["result"] | "";
  if (!result[0]) return "";  // 明文响应(无 result)由调用方直接解析
  return gcm_decrypt_b64(enc_key(request_id, ecode), String(result));
}

// 兼容内层信封 {errorMsg,errorCode} 与 {code,msg}
static String err_msg(JsonDocument &doc) {
  String m = doc["errorMsg"] | "";
  if (!m.length()) m = doc["msg"] | "";
  String c = doc["errorCode"] | (doc["code"] | "");
  String code_s = c.length() ? ("[" + c + "] ") : String("");
  return code_s + m;
}

LoginResult login_and_configure(const String &country_code, const String &mobile,
                                const String &password, BridgeConfig &cfg) {
  LoginResult r;
  r.ok = false;
  // SNTP 兜底:time 未同步时(≈1970)time 参数会掉出服务器时间窗,登录必败
  if (time(nullptr) < 1700000000) {
    Serial.println("[zs] 等待 SNTP 同步…");
    for (int i = 0; i < 10 && time(nullptr) < 1700000000; i++) delay(500);
    Serial.printf("[zs] 时间同步%s (%ld)\n",
                  time(nullptr) < 1700000000 ? "失败,仍尝试登录" : "完成",
                  (long)time(nullptr));
  }
  String passwd = md5_hex(password);

  // 1) mobile.token.get → token(免会话)
  String post1 = String("{\"countryCode\":\"") + COUNTRY + "\",\"mobile\":\"" + mobile + "\"}";
  String resp1, reqid1;
  String raw1 = api_post("smartlife.m.user.mobile.token.get", "1.0", post1, "", "", resp1, reqid1);
  if (raw1.length() == 0) {
    r.msg = "token 请求失败(网络/TLS 被拒)";
    return r;
  }
  String inner1 = decrypt_response(reqid1, raw1, "");
  JsonDocument d1;
  const char *parse_src1 = inner1.length() ? inner1.c_str() : raw1.c_str();
  if (deserializeJson(d1, parse_src1) != DeserializationError::Ok) {
    r.msg = "token 响应解析失败: " + raw1.substring(0, 120);
    return r;
  }
  bool ok1 = (d1["success"] | false) || ((int)(d1["code"] | 0) == 200);
  if (!ok1) {
    r.msg = "token 获取被拒: " + err_msg(d1);
    return r;
  }
  String token = d1["result"]["token"] | "";
  Serial.printf("[zs] token: %s\n", token.c_str());
  if (!token.length()) {
    r.msg = "token 为空";
    return r;
  }

  // 2) mobile.passwd.login(v=3.0, ifencrypt=0, passwd=md5hex)
  JsonDocument pj;
  pj["countryCode"] = COUNTRY;
  pj["ifencrypt"] = 0;
  pj["mobile"] = mobile;
  pj["options"] = "{\"group\": 1}";
  pj["passwd"] = passwd;
  pj["token"] = token;
  String post2;
  serializeJson(pj, post2);
  String resp2, reqid2;
  String raw2 = api_post("smartlife.m.user.mobile.passwd.login", "3.0", post2, "", "", resp2, reqid2);
  if (raw2.length() == 0) {
    r.msg = "登录请求失败(网络/TLS 被拒)";
    return r;
  }
  String inner2 = decrypt_response(reqid2, raw2, "");
  JsonDocument d2;
  const char *parse_src2 = inner2.length() ? inner2.c_str() : raw2.c_str();
  if (deserializeJson(d2, parse_src2) != DeserializationError::Ok) {
    r.msg = "登录响应解析失败";
    return r;
  }
  bool ok2 = (d2["success"] | false) || ((int)(d2["code"] | 0) == 200);
  if (!ok2) {
    r.msg = "登录被拒: " + err_msg(d2);
    return r;
  }
  JsonObject user = d2["result"].as<JsonObject>();
  r.sid = user["sid"] | "";
  r.accessToken = user["accessToken"] | "";
  r.ecode = user["ecode"] | "";
  r.partner = user["partnerIdentity"] | "";
  r.ownerId = user["uid"] | "";
  if (!r.partner.length()) r.partner = "p" + r.ownerId;  // 兜底(正常响应必有 partnerIdentity)

  // 3) MQTT 凭据派生(SdkMqttCertificationInfo.java 实锤 + CONNECT 抓包逐字节验证)
  //    密码   = md5hex( md5hex(KEY183) + ecode )[8:24]
  //    用户名 = partner_v1_APP_KEY_CH_KEY_mb_  +  sid  +  md5hex(md5hex(APP_KEY)+ecode)[-16:]
  String h183 = md5_hex(key183());
  String h_pass = md5_hex(h183 + r.ecode);
  r.mqtt_pass = h_pass.substring(8, 24);
  String h_app = md5_hex(md5_hex(APP_KEY) + r.ecode);
  r.mqtt_user = r.partner + "_v1_" + APP_KEY + "_" + CH_KEY + "_mb_" + r.sid +
                h_app.substring(16);

  // 4) 填充配置并保存
  strlcpy(cfg.tuya_user, r.mqtt_user.c_str(), sizeof(cfg.tuya_user));
  strlcpy(cfg.tuya_pass, r.mqtt_pass.c_str(), sizeof(cfg.tuya_pass));
  const char *DEV_ID = "5c0e6b4752ae6f2e162bde4ed40665b4242acfa5e785";
  String cid = String(PKG) + "_mb_" + DEV_ID + "_" + String((uint32_t)esp_random(), HEX) +
               String((uint32_t)esp_random(), HEX) + String((uint32_t)esp_random(), HEX) +
               String((uint32_t)esp_random(), HEX) + "_DEFAULT";
  strlcpy(cfg.tuya_client_id, cid.c_str(), sizeof(cfg.tuya_client_id));
  strlcpy(cfg.zs_mobile, mobile.c_str(), sizeof(cfg.zs_mobile));
  strlcpy(cfg.zs_pass, password.c_str(), sizeof(cfg.zs_pass));
  config_save(cfg);
  // 会话寿命观测:记录登录成功时间戳,CONNACK rc=5 时打印距此时长即可测出过期周期
  Preferences ts;
  ts.begin("zshbridge", false);
  ts.putULong("zs_login_ts", (uint32_t)time(nullptr));
  ts.putString("zs_sid", r.sid);     // 会话存档:场景/家庭等带会话 API 复用
  ts.putString("zs_ecode", r.ecode);
  ts.remove("zs_gid");               // 换会话后家庭列表可能变化,强制重拉
  ts.end();
  Serial.printf("[zs] 登录成功,时间戳 %ld 已存档(会话寿命观测)\n", (long)time(nullptr));

  // 5) 网关自动发现:m.life.my.group.device.list 里 devId==communicationNode 的设备 = HC5
  //    (smart/mb/in|out 主题依赖此 devId,缺失则灯光扫描/状态回报全哑)
  {
    String derr;
    String loc = api_call("m.life.group.location.list", "7.0", "", true, derr);
    if (loc.length()) {
      JsonDocument dl;
      if (deserializeJson(dl, loc) == DeserializationError::Ok) {
        String gid = String(dl["result"][0]["gid"].as<int64_t>());
        String devs = api_call("m.life.my.group.device.list", "2.2",
                               String("{\"gid\":\"") + gid + "\"}", true, derr);
        if (devs.length()) {
          JsonDocument dd;
          if (deserializeJson(dd, devs) == DeserializationError::Ok) {
            zdevtab::clear();
            for (JsonObject dv : dd["result"].as<JsonArray>()) {
              const char *did = dv["devId"] | "";
              const char *node = dv["communication"]["communicationNode"] | "";
              const char *lk = dv["localKey"] | "";
              const char *nm = dv["name"] | "?";
              if (!did[0]) continue;
              zdevtab::Entry e;
              strlcpy(e.dev_id, did, sizeof(e.dev_id));
              strlcpy(e.local_key, lk, sizeof(e.local_key));
              strlcpy(e.name, nm, sizeof(e.name));
              zdevtab::subs.push_back(e);
              if (did[0] && strcmp(did, node) == 0) {
                strlcpy(cfg.gateway_dev_id, did, sizeof(cfg.gateway_dev_id));
                // localKey(16位)= MQTT 2.3 载荷 AES-GCM 密钥,缺它状态解不开
                strlcpy(cfg.session_key, lk, sizeof(cfg.session_key));
                Serial.printf("[zs] 网关自动发现: %s (%s) localKey=%s\n", did, nm, cfg.session_key);
              }
            }
            zdevtab::save();
            zlog::add("设备表已存 %d 台(网关 %s)", (int)zdevtab::subs.size(),
                      cfg.gateway_dev_id[0] ? cfg.gateway_dev_id : "未发现");
          }
        } else {
          Serial.printf("[zs] 网关发现失败: %s\n", derr.c_str());
        }
      }
    } else {
      Serial.printf("[zs] 网关发现跳过(家庭列表失败): %s\n", derr.c_str());
    }
    if (!cfg.gateway_dev_id[0])
      Serial.println("[zs] ⚠️ 未发现网关 devId,灯光扫描将无数据(可在高级配置手动填 gw_dev)");
  }

  r.ok = true;
  r.msg = cfg.gateway_dev_id[0]
              ? String("登录成功,凭据已配置,网关已自动发现(") + cfg.gateway_dev_id + ")"
              : "登录成功,凭据已配置;⚠️ 网关未发现,灯光扫描不可用(高级配置手动填 gw_dev)";
  zlog::add("智好生活登录成功 mobile=%s 网关=%s", mobile.c_str(),
            cfg.gateway_dev_id[0] ? cfg.gateway_dev_id : "未发现");
  return r;
}

// 通用加密 API 调用:带会话时 sid 进参数、postData/响应用 ecode 密钥
String api_call(const String &a_method, const String &v, const String &post_json,
                bool with_sid, String &err) {
  String sid, ecode;
  {
    Preferences p;
    p.begin("zshbridge", true);
    sid = p.getString("zs_sid", "");
    ecode = p.getString("zs_ecode", "");
    p.end();
  }
  if (with_sid && !sid.length()) {
    err = "无会话,请先在第3步登录智好生活";
    return "";
  }
  String raw, reqid;
  String r = api_post(a_method, v, post_json, with_sid ? sid : "",
                      with_sid ? ecode : String(""), raw, reqid);
  if (!r.length()) {
    err = "网络请求失败(超时/TLS)";
    return "";
  }
  String inner = decrypt_response(reqid, r, with_sid ? ecode : String(""));
  const char *src = inner.length() ? inner.c_str() : r.c_str();
  JsonDocument d;
  if (deserializeJson(d, src) != DeserializationError::Ok) {
    err = "响应解析失败: " + r.substring(0, 100);
    return "";
  }
  bool ok = (d["success"] | false) || ((int)(d["code"] | 0) == 200);
  if (!ok) {
    err = err_msg(d);
    return "";
  }
  return String(src);
}

}  // namespace zslogin
