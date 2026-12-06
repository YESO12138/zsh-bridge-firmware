#include "bridge_mqtt.h"
#include "gateway.h"
#include <WiFi.h>
#include <mbedtls/gcm.h>
#include <time.h>
#include <Preferences.h>
#include "zlog.h"
#include "zdevtab.h"

// ===== 回调 =====
std::function<void(const char *aid, const char *dp, const char *value, uint8_t ctype)> command_cb;
std::function<void(const char *cid, const char *dp, const char *value)> state_cb;

// ===== 网关指针 =====
static GatewaySide *gw_ptr = nullptr;
void bridge_set_gateway(GatewaySide *g) { gw_ptr = g; }

// ============================================================
// AES-128-GCM
// ============================================================
static bool gcm_crypt(bool encrypt, const uint8_t *key, const uint8_t *nonce,
                      const uint8_t *aad, size_t aad_len,
                      const uint8_t *in, size_t in_len,
                      uint8_t *out, uint8_t *tag) {
  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  if (mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 128) != 0) {
    mbedtls_gcm_free(&ctx);
    return false;
  }
  int r = mbedtls_gcm_crypt_and_tag(&ctx,
      encrypt ? MBEDTLS_GCM_ENCRYPT : MBEDTLS_GCM_DECRYPT,
      in_len, nonce, 12, aad, aad_len, in, out, 16, tag);
  mbedtls_gcm_free(&ctx);
  return r == 0;
}

// ============================================================
// 涂鸦云 MQTT(2.3 协议)
// ============================================================
namespace tuya {

WiFiClientSecure secure;
PubSubClient client(secure);
bool connected = false;

static char gw_dev[32] = "";
static char user[128] = "";
static char pass[64] = "";
static char cid_client[128] = "";
static uint8_t key[17] = {0};
static uint32_t seq = 100;
static unsigned long last_reconnect = 0;
static unsigned long deadline_resp = 0;

static bool build_control(const char *cid, const char *dp, const char *value,
                          uint8_t ctype, uint8_t *out, size_t *out_len) {
  JsonDocument doc;
  JsonObject data = doc["data"].to<JsonObject>();
  data["cid"] = cid;
  data["ctype"] = ctype;
  JsonObject dps = data["dps"].to<JsonObject>();
  if (strcmp(value, "true") == 0) dps[dp] = true;
  else if (strcmp(value, "false") == 0) dps[dp] = false;
  else {
    bool numeric = true;
    for (const char *p = value; *p; p++)
      if (*p < '0' || *p > '9') { numeric = false; break; }
    if (numeric && value[0]) dps[dp] = atoi(value);
    else dps[dp] = value;   // 枚举字符串(窗帘 open/close/stop)
  }
  doc["protocol"] = 5;
  doc["t"] = (uint32_t)time(nullptr);
  char pt[256];
  size_t pt_len = serializeJson(doc, pt, sizeof(pt));
  if (pt_len == 0 || pt_len >= sizeof(pt)) return false;

  uint8_t header[12];
  header[0] = '2'; header[1] = '.'; header[2] = '3';
  uint32_t seq_be = htonl(seq);
  memcpy(header + 3, &seq_be, 4);
  header[7] = 0x00; header[8] = 0x09;
  header[9] = 0x14; header[10] = 0xfe; header[11] = 0x00;

  uint8_t nonce[12];
  for (int i = 0; i < 12; i++) nonce[i] = random(256);
  uint8_t ctb[336];
  if (!gcm_crypt(true, key, nonce, header, 12, (const uint8_t *)pt, pt_len, ctb, ctb + pt_len)) return false;

  memcpy(out, header, 12);
  memcpy(out + 12, nonce, 12);
  memcpy(out + 24, ctb, pt_len + 16);
  *out_len = 24 + pt_len + 16;
  return true;
}

// 解析并路由一个已解密(或明文)的状态 JSON
static bool parse_and_route(uint8_t *pt, size_t pt_len) {
  pt[pt_len] = 0;
  JsonDocument doc;
  if (deserializeJson(doc, pt, pt_len) != DeserializationError::Ok) return false;
  const char *cid = doc["data"]["cid"] | "";
  if (!cid[0]) return false;
  JsonObject dps = doc["data"]["dps"];
  for (JsonPair kv : dps) {
    const char *dp = kv.key().c_str();
    char val[16];
    if (kv.value().is<bool>()) strlcpy(val, kv.value().as<bool>() ? "true" : "false", sizeof(val));
    else strlcpy(val, String(kv.value().as<int>()).c_str(), sizeof(val));
    if (state_cb) state_cb(cid, dp, val);
  }
  return true;
}

static void on_message(char *topic, byte *payload, unsigned int length) {
  zlog::add("MQTT<< %s %uB head=%.24s", topic, length, (char *)payload);
  if (length == 0 || length >= 2048) return;
  static uint8_t buf[2048];
  memcpy(buf, payload, length);
  buf[length] = 0;
  // ① 明文 JSON 直通(部分设备通道不加密)
  if (buf[0] == '{') {
    if (!parse_and_route(buf, length))
      zlog::add("MQTT<< 明文但非状态结构: %.60s", (char *)buf);
    return;
  }
  // ② 2.3 GCM:header(12)+nonce(12)+密文(16 tag 末尾)
  if (length < 44) {
    zlog::add("MQTT<< 二进制长度 %u 不合 2.3 格式,头部 %.16s", length, (char *)buf);
    return;
  }
  static uint8_t pt[2048];
  mbedtls_gcm_context ctx;
  mbedtls_gcm_init(&ctx);
  // 密钥尝试顺序:网关 localKey → 各子设备 localKey
  const char *used = nullptr;
  int rr = -1;
  size_t n_keys = zdevtab::subs.size() + 1;
  for (size_t ki = 0; ki < n_keys && rr != 0; ki++) {
    const char *k16;
    if (ki == 0) k16 = (const char *)key;
    else k16 = zdevtab::subs[ki - 1].local_key;
    if (!k16[0]) continue;
    if (mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, (const uint8_t *)k16, 128) != 0) continue;
    rr = mbedtls_gcm_crypt_and_tag(&ctx, MBEDTLS_GCM_DECRYPT,
                                   length - 40, buf + 12, 12, buf, 12,
                                   buf + 24, pt, 16, buf + length - 16);
    if (rr == 0) used = k16;
  }
  mbedtls_gcm_free(&ctx);
  if (rr != 0) {
    zlog::add("MQTT<< %uB 解密失败(尝试 %d 把密钥,网关 key 长度 %d)",
              length, (int)n_keys, (int)strlen((const char *)key));
    return;
  }
  size_t pt_len = length - 40;
  if (parse_and_route(pt, pt_len)) {
    zlog::add("MQTT<< 状态 OK topic=%.24s key=%.4s…", topic, used ? used : "?");
  } else {
    zlog::add("MQTT<< 解密成功但非状态结构 topic=%.24s pt=%.50s", topic, (char *)pt);
  }
}

static uint8_t fail_streak = 0;  // 连续失败次数(指数退避)

// ===== 会话失效自动重登 =====
static std::function<bool()> relogin_cb;          // main 注入:用 NVS 账号密码重跑登录链
static unsigned long last_auto_relogin = 0;

void set_relogin_callback(std::function<bool()> cb) { relogin_cb = std::move(cb); }
static String zs_login_age() {
  Preferences p;
  p.begin("zshbridge", true);
  uint32_t ts = p.getULong("zs_login_ts", 0);
  p.end();
  if (!ts) return "(无登录记录)";
  uint32_t now = (uint32_t)time(nullptr);
  if (now < 1700000000) return "(时钟未同步)";
  uint32_t dt = now > ts ? now - ts : 0;
  char buf[32];
  snprintf(buf, sizeof(buf), "%ud%uh%um", dt / 86400, (dt % 86400) / 3600, (dt % 3600) / 60);
  return String(buf);
}

void reconnect() {
  // ⚠️ 无 STA 网络(AP 配网模式/掉线)时直接跳过:TLS 连接尝试会阻塞 loop
  // 数秒到十几秒,web 服务器 starvation → 配置页打不开
  if (WiFi.status() != WL_CONNECTED) return;
  unsigned long now = millis();
  // 首轮(含开机/恢复在线)5s 快速重连——NVS 凭据本就有效,别让用户等 45s
  // 失败后指数退避:45s × 2^(streak-1),上限 300s;成功后 streak 清零回到 5s 档
  unsigned long throttle;
  if (fail_streak == 0) {
    throttle = 5000;
  } else {
    throttle = 45000UL << min((uint8_t)(fail_streak - 1), (uint8_t)3);
    if (throttle > 300000UL) throttle = 300000UL;
  }
  if (now - last_reconnect < throttle) return;
  last_reconnect = now;
  String in_topic = String("smart/mb/in/") + gw_dev;
  client.setServer(TUYA_MQTT_HOST, TUYA_MQTT_PORT);
  Serial.printf("[tuya] TLS connect to %s:%d...\n", TUYA_MQTT_HOST, TUYA_MQTT_PORT);
  secure.setTimeout(6000);   // TLS 握手读限时
  int tcp_ok = secure.connect(TUYA_MQTT_HOST, TUYA_MQTT_PORT, 3000);  // TCP 连接限时 3s,总阻塞 ≤5s
  Serial.printf("[tuya] TCP/TLS result=%d\n", tcp_ok);
  if (tcp_ok == 1) {
    // 手工 MQTT CONNECT,看服务器原始响应
    size_t cid_l = strlen(cid_client), u_l = strlen(user), p_l = strlen(pass);
    size_t payload_len = 2 + cid_l + 2 + u_l + 2 + p_l;
    uint8_t pkt[512]; size_t oi = 0;
    size_t remain = 10 + payload_len;
    uint8_t rl[4]; size_t rl_n = 0;
    size_t x = remain;
    do { uint8_t d = x % 128; x /= 128; if (x) d |= 0x80; rl[rl_n++] = d; } while (x);
    pkt[oi++] = 0x10;
    memcpy(pkt + oi, rl, rl_n); oi += rl_n;
    pkt[oi++] = 0x00; pkt[oi++] = 0x04; memcpy(pkt + oi, "MQTT", 4); oi += 4;
    pkt[oi++] = 4; pkt[oi++] = 0xC2; pkt[oi++] = 0; pkt[oi++] = 60;
    pkt[oi++] = (cid_l >> 8) & 0xFF; pkt[oi++] = cid_l & 0xFF;
    memcpy(pkt + oi, cid_client, cid_l); oi += cid_l;
    pkt[oi++] = (u_l >> 8) & 0xFF; pkt[oi++] = u_l & 0xFF;
    memcpy(pkt + oi, user, u_l); oi += u_l;
    pkt[oi++] = (p_l >> 8) & 0xFF; pkt[oi++] = p_l & 0xFF;
    memcpy(pkt + oi, pass, p_l); oi += p_l;
    secure.write(pkt, oi);
    delay(800);
    uint8_t resp[64] = {0};
    int rn = 0;
    deadline_resp = millis() + 3000;
    while (millis() < deadline_resp && rn < 4) {
      int got = secure.read(resp + rn, 64 - rn);
      if (got > 0) rn += got;
      delay(20);
    }
    Serial.printf("[tuya] CONNACK(%d):", rn);
    for (int i = 0; i < rn; i++) Serial.printf(" %02X", resp[i]);
    Serial.println();
  }
  secure.stop();
  delay(100);
  if (client.connect(cid_client, user, pass)) {
    connected = true;
    fail_streak = 0;
    client.setCallback(on_message);
    if (!client.subscribe(in_topic.c_str(), 1))
      zlog::add("⚠️ mb/in 订阅失败 topic=%s", in_topic.c_str());
    else
      zlog::add("mb/in 已订阅: %s", in_topic.c_str());
    if (client.subscribe("smart/device/in/+", 1))
      zlog::add("已订阅通配: smart/device/in/+");
    else
      zlog::add("⚠️ 通配订阅被拒: smart/device/in/+");
    if (client.subscribe("smart/mb/in/+", 1))
      zlog::add("已订阅通配: smart/mb/in/+");
    else
      zlog::add("⚠️ 通配订阅被拒: smart/mb/in/+");
    if (client.subscribe("m/ug/+", 1))
      zlog::add("已订阅通配: m/ug/+");
    if (client.subscribe("+/mb/+", 1))
      zlog::add("已订阅通配: +/mb/+");
    if (client.subscribe("#", 1))
      zlog::add("已订阅根通配 #(全流量可见)");
    else
      zlog::add("⚠️ 根通配 # 被拒(ACL)");
    client.subscribe((String("smart/mb/out/") + gw_dev).c_str(), 1);  // 旁听云端命令(学习设备原生 dps 格式)
    Serial.printf("[tuya] connected (距登录 %s)\n", zs_login_age().c_str());
    zlog::add("涂鸦云已连接(距登录 %s)", zs_login_age().c_str());
  } else {
    fail_streak++;
    if (client.state() == 5) {
      // MQTT_CONNECT_BAD_CREDENTIALS:凭据被拒 → 会话被新登录踢掉或过期 → 自动重登
      zlog::add("涂鸦认证被拒(rc=5),距登录 %s,自动重登", zs_login_age().c_str());
      Serial.printf("[tuya] 认证被拒(rc=5): 距上次登录 %s, streak=%d —— 自动重登\n",
                    zs_login_age().c_str(), fail_streak);
      if (relogin_cb && millis() - last_auto_relogin > 300000UL) {
        last_auto_relogin = millis();
        if (relogin_cb()) {
          fail_streak = 0;
          last_reconnect = 0;  // 立即用新凭据重连
        }
      }
    } else {
      Serial.printf("[tuya] connect fail state=%d streak=%d\n", client.state(), fail_streak);
    }
  }
}

void loop() {
  if (!client.connected()) { reconnect(); }
  client.loop();
}

// 向导用:改凭据后立即重连(清节流),返回连接结果
bool reconnect_now() {
  last_reconnect = 0;
  connected = false;
  reconnect();
  return connected;
}

bool publish_dps(const char *cid, const char *dp, const char *value, uint8_t ctype) {
  if (!connected) return false;
  seq++;
  uint8_t out[512];
  size_t out_len = 0;
  if (!build_control(cid, dp, value, ctype, out, &out_len)) return false;
  String out_topic = String("smart/mb/out/") + gw_dev;
  bool ok = client.publish(out_topic.c_str(), out, out_len, false);
  if (!ok) zlog::add("涂鸦 publish 失败(gw=%s, 连接=%d)", gw_dev, (int)connected);
  return ok;
}

// sigQry(信号/状态查询):atop proto 0005,明文 {"reqType":"sigQry"} protocol 22
// marker 沿用本会话控制帧值(自家 14fe00);触发网关向云端刷状态报告 → mb/in → state_cb
bool publish_query() {
  if (!connected) return false;
  seq++;
  JsonDocument doc;
  doc["data"]["reqType"] = "sigQry";
  doc["protocol"] = 22;
  doc["t"] = (uint32_t)time(nullptr);
  char pt[128];
  size_t pt_len = serializeJson(doc, pt, sizeof(pt));
  if (pt_len == 0 || pt_len >= sizeof(pt)) return false;

  uint8_t header[12];
  header[0] = '2'; header[1] = '.'; header[2] = '3';
  uint32_t seq_be = htonl(seq);
  memcpy(header + 3, &seq_be, 4);
  header[7] = 0x00; header[8] = 0x05;              // proto 0005
  header[9] = 0x14; header[10] = 0xfe; header[11] = 0x00;

  uint8_t nonce[12];
  for (int i = 0; i < 12; i++) nonce[i] = random(256);
  uint8_t ctb[192];
  if (!gcm_crypt(true, key, nonce, header, 12, (const uint8_t *)pt, pt_len, ctb, ctb + pt_len)) return false;

  uint8_t out[224];
  memcpy(out, header, 12);
  memcpy(out + 12, nonce, 12);
  memcpy(out + 24, ctb, pt_len + 16);
  size_t out_len = 24 + pt_len + 16;
  String out_topic = String("smart/mb/out/") + gw_dev;
  return client.publish(out_topic.c_str(), out, out_len, false);
}

void setup(const BridgeConfig &cfg) {
  strlcpy(gw_dev, cfg.gateway_dev_id, sizeof(gw_dev));
  strlcpy(user, cfg.tuya_user, sizeof(user));
  strlcpy(pass, cfg.tuya_pass, sizeof(pass));
  strlcpy(cid_client, cfg.tuya_client_id, sizeof(cid_client));
  strlcpy((char *)key, cfg.session_key, 17);
  key[16] = 0;
  secure.setInsecure();
  client.setBufferSize(1024);
  zdevtab::load();
  Serial.printf("[tuya] 子设备表 %d 台\n", (int)zdevtab::subs.size());
  Serial.printf("[tuya] 凭据载入 %s (user %u 字符, pass %u 字符, localKey %u 字符)%s\n",
                user[0] ? "OK" : "为空", (unsigned)strlen(user), (unsigned)strlen(pass),
                (unsigned)strlen((char *)key),
                user[0] ? " —— 普通重刷不清 NVS,凭据持续有效" : " —— 全新设备/已全片擦除,请走向导配置");
}
}  // namespace tuya
