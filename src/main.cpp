#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <time.h>
#include <Preferences.h>
#include "config.h"
#include "config_store.h"
#include "bridge_mqtt.h"
#include "gateway.h"

// 全局网关实例(main 持有,指针传给桥)
static GatewaySide gw("", "", "");

// ================= 运行时状态 =================
static BridgeConfig cfg;
static WebServer web(80);
static bool wifi_ok = false;
static bool ap_mode = false;          // 配网模式(WiFi 连不上时开热点)
static unsigned long wifi_started = 0;

// ================= 设备查找(统一:动态 NVS 表优先,静态表兜底)=================
struct DynDev {
  String aid, name, cid, type, state_dp;
  String knx_sw, knx_temp, knx_mode, knx_fan, module;
  uint8_t ctype = 0; bool status_only = false; uint8_t temp_lo = 0, temp_hi = 0;
};
static std::vector<DynDev> dyn_devs;          // 网关发现的动态设备(气候类)
static bool dyn_loaded = false;               // NVS 是否有动态表
std::vector<DevRef> all_devs;          // 统一设备视图(消费方只看这个)

static void refresh_dev_view() {
  all_devs.clear();
  if (dyn_loaded) {
    for (auto &d : dyn_devs)
      all_devs.push_back({d.aid.c_str(), d.name.c_str(), d.cid.c_str(), d.type.c_str(), d.state_dp.c_str(),
                          d.knx_sw.c_str(), d.knx_temp.c_str(), d.knx_mode.c_str(), d.knx_fan.c_str(), d.module.c_str(),
                          d.ctype, d.status_only, d.temp_lo, d.temp_hi});
    // 静态表中的非气候设备(灯光/窗帘/开关)保留:网关发现不了它们
    for (uint8_t i = 0; i < DEVICE_COUNT; i++) {
      const DevEntry &d = DEVICES[i];
      if (!strcmp(d.type, "ac") || !strcmp(d.type, "thermostat") || !strcmp(d.type, "freshair")) continue;
      all_devs.push_back({d.aid, d.name, d.cid, d.type, d.state_dp, d.knx_sw, d.knx_temp, d.knx_mode, d.knx_fan,
                          d.module, d.ctype, d.status_only, d.temp_lo, d.temp_hi});
    }
  } else {
    for (uint8_t i = 0; i < DEVICE_COUNT; i++) {
      const DevEntry &d = DEVICES[i];
      all_devs.push_back({d.aid, d.name, d.cid, d.type, d.state_dp, d.knx_sw, d.knx_temp, d.knx_mode, d.knx_fan,
                          d.module, d.ctype, d.status_only, d.temp_lo, d.temp_hi});
    }
  }
  Serial.printf("[dev] 统一设备视图 %d 台(动态 %s)\n", all_devs.size(), dyn_loaded ? "是" : "否");
}

static const DevRef *find_dev(const char *aid) {
  for (auto &d : all_devs)
    if (strcmp(d.aid, aid) == 0) return &d;
  return nullptr;
}
static const char *aid_of(const char *cid) {
  for (auto &d : all_devs)
    if (strcmp(d.cid, cid) == 0) return d.aid;
  for (uint8_t i = 0; i < PANEL_COUNT; i++)
    if (strcmp(PANELS[i].cid, cid) == 0) return PANELS[i].aid;
  return nullptr;
}

// ================= 目录采集器(未知设备回报日志)=================
struct ReportEntry { String ts, cid, dp, val; };
static std::vector<ReportEntry> report_log;   // 环形:最多 50 条
static bool report_mode = false;              // 目录采集开关(默认开)

static void log_report(const char *cid, const char *dp, const char *val) {
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  char ts[16];
  strftime(ts, sizeof(ts), "%H:%M:%S", &t);
  ReportEntry e;
  e.ts = ts; e.cid = cid; e.dp = dp; e.val = val;
  if (report_log.size() >= 50) report_log.erase(report_log.begin());
  report_log.push_back(e);
  Serial.printf("[report] cid=%s dp=%s val=%s\n", cid, dp, val);
}

// ================= 命令路由(KNX 本地直控,毫秒级)=================
static void route_state(const char *aid, const char *dp, const char *value);
static void route_command(const char *aid, const char *dp, const char *value, uint8_t ctype) {
  (void)ctype;  // 全本地执行,ctype 仅作日志
  const DevRef *dev = find_dev(aid);
  if (!dev) { Serial.printf("[exec] 未知设备 %s\n", aid); return; }
  bool bval = (strcmp(value, "true") == 0);
  int ival = atoi(value);

  const char *addr = nullptr;
  int type = 0;
  int val = 0;
  if (strcmp(dp, "1") == 0 && dev->knx_sw) {
    addr = dev->knx_sw; type = 0; val = bval ? 1 : 0;
  } else if ((strcmp(dp, "32") == 0 || strcmp(dp, "2") == 0) && dev->knx_temp) {
    addr = dev->knx_temp; type = 2; val = ival;
  } else if (strcmp(dp, "4") == 0 && dev->knx_mode) {
    addr = dev->knx_mode; type = 1; val = ival;
  } else if (strcmp(dp, "5") == 0 && dev->knx_fan) {
    addr = dev->knx_fan; type = 1; val = ival;
  } else if (dev->knx_sw) {
    // 任意回路 dp(面板灯 24-27):一律走 knx_sw 开关语义
    addr = dev->knx_sw; type = 0; val = bval ? 1 : 0;
  }
  // 回显值:开关类 true/false,数值类(温度/模式/风速)保持数字
  String echo = (strcmp(value, "true") == 0 || strcmp(value, "false") == 0) ? String(value) : String(ival);
  if (strcmp(dev->type, "curtain") == 0) echo = (ival > 0) ? "true" : "false";
  if (addr && gw.control_knx(addr, type, val)) {
    Serial.printf("[exec] %s dp%s=%s via KNX %s\n", aid, dp, value, addr);
    // 立即回显状态(乐观更新,轮询会校正)
    route_state(dev->aid, dp, echo.c_str());
    return;
  }
  // 无 KNX 地址(灯光/窗帘,zigbee 面板回路)→ 涂鸦云端 ctype 路径
  String val2 = value;
  const char *dp2 = dp;
  if (strcmp(dev->type, "curtain") == 0) {
    dp2 = "1";  // 枚举控制 dp
    val2 = (bval || strcmp(value, "false") == 0 || ival > 0) ? (bval || ival > 0 ? "open" : "close") : value;
    if (strcmp(value, "true") == 0) val2 = "open";
    if (strcmp(value, "false") == 0) val2 = "close";
  }
  if (tuya::publish_dps(dev->cid, dp2, val2.c_str(), ctype)) {
    Serial.printf("[exec] %s dp%s=%s via 涂鸦云 ctype%d\n", aid, dp2, val2.c_str(), ctype);
    route_state(dev->aid, dp, echo.c_str());
    return;
  }
  Serial.printf("[exec] %s dp%s 执行失败(KNX 无地址且涂鸦云未连)\n", aid, dp);
}

// ================= 状态路由 =================
static void route_state(const char *aid, const char *dp, const char *value) {
  const DevRef *st_dev = find_dev(aid);
  if (st_dev && strcmp(st_dev->type, "curtain") == 0 && strcmp(dp, st_dev->state_dp) == 0) {
    value = (atoi(value) > 0 || strcmp(value, "true") == 0) ? "true" : "false";
  }
  // HA 状态:温度走 temp_state,其余走 state
  // HA 状态:温度走 temp_state,其余走 state
  const DevRef *dev = find_dev(aid);
  bool is_temp = (strcmp(dp, "32") == 0 || strcmp(dp, "2") == 0 ||
                  (strcmp(dp, "24") == 0 && dev && strcmp(dev->type, "thermostat") == 0));
  String payload = String("{\"") + dp + "\":" + (strcmp(value, "true") == 0 || strcmp(value, "false") == 0 ? value : String(atoi(value)).c_str()) + "}";
  if (is_temp) ha::publish_temp_state(aid, dp, strcmp(value, "true") == 0 ? "1" : value);
  else {
    ha::publish_state(aid, payload.c_str());
    bemfa::sync_state(aid, dp, value);
  }
}

// ================= 状态轮询(queryKnx 循环;气候类 dp 键控)=================
struct PollMod {
  char id[16];
  const DevRef *dev;      // 一模块对一台气候设备
};
static PollMod poll_mods[16];
static uint8_t poll_count = 0;
static uint8_t poll_idx = 0;
static unsigned long last_poll = 0;

// 数值型 dp(温度/模式/风速);其余按开关布尔处理
static bool numeric_dp(const DevRef *dev, const char *dp) {
  if (strcmp(dp, "2") == 0 || strcmp(dp, "32") == 0 || strcmp(dp, "4") == 0 || strcmp(dp, "5") == 0) return true;
  if (strcmp(dp, "24") == 0 && strcmp(dev->type, "thermostat") == 0) return true;
  if (strcmp(dp, "102") == 0) return true;
  return false;
}

static void poll_build() {
  poll_count = 0;
  for (auto &d : all_devs) {
    const char *m = d.module;
    if (!m || !m[0]) continue;
    bool dup = false;
    for (uint8_t j = 0; j < poll_count; j++)
      if (strcmp(poll_mods[j].id, m) == 0) { dup = true; break; }
    if (!dup) {
      strlcpy(poll_mods[poll_count].id, m, 16);
      poll_mods[poll_count].dev = &d;
      poll_count++;
    }
  }
  Serial.printf("[poll] 轮询模块 %d 个\n", poll_count);
}

// ================= 网关自动发现(气候类设备 → 动态设备表)=================
static void walk_elements(JsonVariant v, DynDev &d) {
  if (v.is<JsonObject>()) {
    JsonObject o = v.as<JsonObject>();
    String ename = o["name"] | "";
    int etype = o["type"] | -1;
    String addr = o["addr"] | "";
    if (addr.length() && etype == 2) {   // type=2 = 发送地址(type=1 是反馈)
      if (ename == "开关") d.knx_sw = addr;
      else if (ename == "温度设置") d.knx_temp = addr;
      else if (ename == "工作模式") d.knx_mode = addr;
      else if (ename.indexOf("风速") >= 0) d.knx_fan = addr;
    }
    for (JsonPair kv : o) walk_elements(kv.value(), d);
  } else if (v.is<JsonArray>()) {
    for (JsonVariant e : v.as<JsonArray>()) walk_elements(e, d);
  }
}

static void gw_discover() {
  Serial.println("[disc] 开始网关设备发现…");
  dyn_devs.clear();
  gw.ensure_login();
  String mods = gw.load_modules("-1");
  JsonDocument doc;
  if (deserializeJson(doc, mods) != DeserializationError::Ok) { Serial.println("[disc] loadModules 解析失败"); return; }
  JsonArray arr = doc["data"].as<JsonArray>();
  if (!arr) { Serial.println("[disc] 无模块数据"); return; }
  for (JsonObject mod : arr) {
    int id = mod["id"] | 0;
    String name = mod["name"] | "";
    String mtype = mod["type"] | "";
    String dtype;
    if (mtype == "空调") dtype = "ac";
    else if (mtype == "地暖") dtype = "thermostat";
    else if (mtype == "新风") dtype = "freshair";
    else continue;   // v1 只做气候类
    DynDev d;
    d.aid = String("gw") + id;
    d.name = name;
    d.type = dtype;
    d.ctype = 0;
    d.state_dp = "1";
    d.module = String(id);
    if (dtype == "thermostat") { d.temp_lo = 5; d.temp_hi = 35; } else { d.temp_lo = 16; d.temp_hi = 32; }
    String els = gw.load_elements(String(id).c_str());
    JsonDocument edoc;
    if (deserializeJson(edoc, els) == DeserializationError::Ok) walk_elements(edoc.as<JsonVariant>(), d);
    dyn_devs.push_back(d);
    Serial.printf("[disc] %s → aid=%s sw=%s temp=%s\n", name.c_str(), d.aid.c_str(), d.knx_sw.c_str(), d.knx_temp.c_str());
    delay(200);
  }
  if (dyn_devs.empty()) { Serial.println("[disc] 未发现气候设备"); return; }
  JsonDocument sdoc;
  JsonArray sarr = sdoc["devs"].to<JsonArray>();
  for (auto &d : dyn_devs) {
    JsonObject o = sarr.add<JsonObject>();
    o["aid"] = d.aid; o["name"] = d.name; o["type"] = d.type;
    o["sw"] = d.knx_sw; o["temp"] = d.knx_temp; o["mode"] = d.knx_mode; o["fan"] = d.knx_fan;
    o["mod"] = d.module; o["lo"] = d.temp_lo; o["hi"] = d.temp_hi;
  }
  String out; serializeJson(sdoc, out);
  Preferences p; p.begin("zshbridge", false); p.putString("gw_devs", out); p.end();
  dyn_loaded = true;
  refresh_dev_view();
  poll_build();
  Serial.printf("[disc] 发现 %d 台气候设备,已存 NVS ✓\n", dyn_devs.size());
}

static void gw_discover_reset() {
  Preferences p; p.begin("zshbridge", false); p.remove("gw_devs"); p.end();
  dyn_loaded = false;
  dyn_devs.clear();
  refresh_dev_view();
  poll_build();
  Serial.println("[disc] 已恢复静态设备表");
}

static void dyn_load() {
  Preferences p; p.begin("zshbridge", true);
  String out = p.getString("gw_devs", "");
  p.end();
  if (!out.length()) { Serial.println("[dev] 无动态设备表,使用静态表"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, out) != DeserializationError::Ok) return;
  dyn_devs.clear();
  for (JsonObject o : doc["devs"].as<JsonArray>()) {
    DynDev d;
    d.aid = o["aid"] | ""; d.name = o["name"] | ""; d.type = o["type"] | "";
    d.knx_sw = o["sw"] | ""; d.knx_temp = o["temp"] | ""; d.knx_mode = o["mode"] | ""; d.knx_fan = o["fan"] | "";
    d.module = o["mod"] | ""; d.temp_lo = o["lo"] | 16; d.temp_hi = o["hi"] | 32;
    d.ctype = 0; d.state_dp = "1";
    dyn_devs.push_back(d);
  }
  if (dyn_devs.size()) dyn_loaded = true;
}

static void poll_once() {
  if (poll_count == 0 || !wifi_ok) return;
  PollMod &pm = poll_mods[poll_idx];
  poll_idx = (poll_idx + 1) % poll_count;
  String resp = gw.query_knx(pm.id);
  if (resp.length() == 0) return;
  JsonDocument doc;
  if (deserializeJson(doc, resp) != DeserializationError::Ok) return;
  JsonObject data = doc["data"].as<JsonObject>();
  if (!data) return;
  for (JsonPair kv : data) {
    const char *dp = kv.key().c_str();
    String raw = kv.value().as<String>();
    String val;
    if (numeric_dp(pm.dev, dp)) val = raw;
    else {
      int n = raw.toInt();
      val = (n == 1) ? "true" : (n == 0) ? "false" : raw;
    }
    route_state(pm.dev->aid, dp, val.c_str());
  }
}

// ================= Web 配置页 =================
static void handle_root() {
  String html = "<html><head><meta charset=utf-8><title>桥配置</title></head><body>"
                "<h2>全屋桥配置</h2>"
                "<h3>WiFi(首次必配)</h3>"
                "WiFi 名称: <input name=wifi_ssid value=''><br>"
                "WiFi 密码: <input name=wifi_pass type=password value=''><br>"
                "<h3>服务凭据</h3>"
                "<form method=POST action=/save>"
                "bemfa uid: <input name=bemfa_uid value='" + String(cfg.bemfa_uid) + "'><br>"
                "巴法云控制台JWT: <input name=bemfa_jwt value='" + String(cfg.bemfa_jwt) + "'><br>"
                "<a href=/bemfa/provision>一键自动创建主题(按设备表)</a><br>"
                "<a href=/gw/discover>从网关自动发现气候设备</a> | <a href=/gw/reset>恢复静态表</a><br>"
                "<a href=/reports>目录采集(未知设备回报)</a><br>"
                "涂鸦 user: <input name=tuya_user value='" + String(cfg.tuya_user) + "'><br>"
                "涂鸦 pass: <input name=tuya_pass value='" + String(cfg.tuya_pass) + "'><br>"
                "涂鸦 clientId: <input name=tuya_cid value='" + String(cfg.tuya_client_id) + "'><br>"
                "会话 localKey: <input name=session_key value='" + String(cfg.session_key) + "'><br>"
                "网关 devId: <input name=gw_dev value='" + String(cfg.gateway_dev_id) + "'><br>"
                "HA broker: <input name=ha_host value='" + String(cfg.ha_host) + "'><br>"
                "网关地址: <input name=gw_host value='" + String(cfg.gw_host) + "'><br>"
                "网关账号: <input name=gw_user value='" + String(cfg.gw_user) + "'><br>"
                "网关密码: <input name=gw_pass value='" + String(cfg.gw_pass) + "'><br>"
                "<input type=submit value=保存并重启></form>"
                "<p><a href=/topics>主题管理(米家/小爱入口)</a> | <a href=/devices>设备对照表</a></p></body></html>";
  web.send(200, "text/html", html);
}

static void handle_save() {
  if (web.hasArg("bemfa_uid")) strlcpy(cfg.bemfa_uid, web.arg("bemfa_uid").c_str(), sizeof(cfg.bemfa_uid));
  if (web.hasArg("bemfa_jwt")) strlcpy(cfg.bemfa_jwt, web.arg("bemfa_jwt").c_str(), sizeof(cfg.bemfa_jwt));
  if (web.hasArg("tuya_user")) strlcpy(cfg.tuya_user, web.arg("tuya_user").c_str(), sizeof(cfg.tuya_user));
  if (web.hasArg("tuya_pass")) strlcpy(cfg.tuya_pass, web.arg("tuya_pass").c_str(), sizeof(cfg.tuya_pass));
  if (web.hasArg("tuya_cid")) strlcpy(cfg.tuya_client_id, web.arg("tuya_cid").c_str(), sizeof(cfg.tuya_client_id));
  if (web.hasArg("session_key")) strlcpy(cfg.session_key, web.arg("session_key").c_str(), sizeof(cfg.session_key));
  if (web.hasArg("gw_dev")) strlcpy(cfg.gateway_dev_id, web.arg("gw_dev").c_str(), sizeof(cfg.gateway_dev_id));
  if (web.hasArg("ha_host")) strlcpy(cfg.ha_host, web.arg("ha_host").c_str(), sizeof(cfg.ha_host));
  if (web.hasArg("gw_host")) strlcpy(cfg.gw_host, web.arg("gw_host").c_str(), sizeof(cfg.gw_host));
  if (web.hasArg("gw_user")) strlcpy(cfg.gw_user, web.arg("gw_user").c_str(), sizeof(cfg.gw_user));
  if (web.hasArg("gw_pass")) strlcpy(cfg.gw_pass, web.arg("gw_pass").c_str(), sizeof(cfg.gw_pass));
  config_save(cfg);
  if (web.hasArg("wifi_ssid") && web.arg("wifi_ssid").length() > 0) {
    Preferences wp;
    wp.begin("wifi", false);
    wp.putString("ssid", web.arg("wifi_ssid"));
    wp.putString("pass", web.arg("wifi_pass"));
    wp.end();
  }
  bool has_wifi = false;
  {
    Preferences wp;
    wp.begin("wifi", true);
    has_wifi = wp.getString("ssid", "").length() > 0;
    wp.end();
  }
  web.send(200, "text/html",
           String("已保存。") + (has_wifi ? "WiFi 已配置,3 秒后重启连家里网络…" : "WiFi 未配置,重启后进入配网热点…"));
  delay(1500);
  ESP.restart();
}

// ================= setup / loop =================
static unsigned long last_wifi_check = 0;

void setup_wifi() {
  Preferences p;
  p.begin("wifi", true);
  String ssid = p.getString("ssid", "");
  String pass = p.getString("pass", "");
  p.end();
  if (ssid.length() == 0) { ssid = "YOUR_WIFI_SSID"; pass = "YOUR_WIFI_PASS"; }/* 邻居部署时在此写入目标 WiFi */   // 邻居板内置 WiFi(首次无 NVS 时)
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), pass.c_str());
  int wait = 0;
  while (WiFi.status() != WL_CONNECTED && wait < 30) { delay(500); wait++; }
  wifi_ok = WiFi.status() == WL_CONNECTED;
  if (!wifi_ok) {
    // 配网模式:开热点 ZSH-Bridge,手机连 192.168.4.1 配置
    ap_mode = true;
    WiFi.mode(WIFI_AP);
    WiFi.softAP("ZSH-Bridge", "zsh12345");
    Serial.println("[wifi] AP 模式:连接热点 ZSH-Bridge,浏览器开 192.168.4.1 配置");
  } else {
    ap_mode = false;
    Serial.printf("[wifi] %s OK\n", WiFi.localIP().toString().c_str());
  }
  configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org");
}

void setup() {
  Serial.begin(115200);
  delay(200);
  config_load(cfg);
  setup_wifi();

  // OTA
  ArduinoOTA.setHostname("zsh-bridge");
  ArduinoOTA.setPassword("zshota");
  ArduinoOTA.begin();

  // 回调接线(bemfa/HA 命令 → route_command;涂鸦状态 cid→aid → route_state)
  command_cb = route_command;
  state_cb = [](const char *cid, const char *dp, const char *value) {
    const char *aid = aid_of(cid);
    if (aid) route_state(aid, dp, value);
    else if (report_mode) log_report(cid, dp, value);   // 目录采集:未知设备回报
  };

  // 网关 + 三路 MQTT(气候 KNX 直控;灯光/窗帘涂鸦 ctype;状态 queryKnx 轮询 + 涂鸦回执)
  gw.configure(cfg.gw_host, cfg.gw_user, cfg.gw_pass);

  // 动态设备表加载 + 首次自动发现(网关凭据已配且无动态表时)
  dyn_load();
  if (!dyn_loaded && strlen(cfg.gw_host) && strlen(cfg.gw_user)) gw_discover();

  refresh_dev_view();
  tuya::setup(cfg);
  bemfa::setup(cfg);
  ha::setup(cfg);
  poll_build();

  // Web 配置页
  web.on("/", HTTP_GET, handle_root);
  web.on("/save", HTTP_POST, handle_save);
  web.on("/topics", HTTP_GET, []() {
    String html = "<html><head><meta charset=utf-8><title>主题管理</title></head><body>"
                  "<h2>bemfa 主题管理</h2><h3>现有主题</h3><ul>";
    String tj = bemfa::topics_json();
    JsonDocument doc;
    if (deserializeJson(doc, tj) == DeserializationError::Ok) {
      for (JsonObject o : doc.as<JsonArray>()) {
        html += "<li>" + String(o["topic"].as<const char*>()) + " → " +
                String(o["device"].as<const char*>()) + " (" + String(o["kind"].as<const char*>()) +
                " dp" + String(o["dp"].as<const char*>()) + ") <form style=display:inline method=POST action=/topics/del>"
                "<input type=hidden name=topic value='" + String(o["topic"].as<const char*>()) +
                "'><input type=submit value=删除></form></li>";
      }
    } else {
      html += "<li>(解析失败)</li>";
    }
    html += "</ul><h3>新增主题</h3><form method=POST action=/topics/add>"
            "主题名: <input name=topic><br>"
            "设备 aid: <input name=device><br>"
            "类型: <select name=kind>"
                "<option value=socket>插座(001)</option>"
                "<option value=light>灯(002)</option>"
                "<option value=fan>风扇(003)</option>"
                "<option value=sensor>传感器(004)</option>"
                "<option value=ac>空调(005)</option>"
                "<option value=switch>开关(006)</option>"
                "<option value=curtain>窗帘(009)</option>"
                "</select><br>"
            "主状态 dp: <input name=dp value=1><br>"
            "<input type=submit value=添加></form>"
            "<p><a href=/>返回配置页</a></p></body></html>";
    web.send(200, "text/html", html);
  });
  web.on("/topics/add", HTTP_POST, []() {
    if (web.hasArg("topic") && web.hasArg("device") && web.hasArg("kind"))
      bemfa::add_topic(web.arg("topic").c_str(), web.arg("device").c_str(),
                       web.arg("kind").c_str(), web.arg("dp").length() ? web.arg("dp").c_str() : "1");
    web.send(200, "text/html", "已添加,新增主题即时订阅生效。<a href=/topics>返回</a>");
  });
  web.on("/devices", HTTP_GET, []() {
    String html = "<html><head><meta charset=utf-8><title>设备对照表</title></head><body>"
                  "<h2>设备 aid 对照表(添加主题时用)</h2><table border=1 cellpadding=4>"
                  "<tr><th>aid</th><th>名称</th><th>类型</th><th>KNX 开关</th><th>KNX 温度</th><th>模块</th></tr>";
    for (uint8_t i = 0; i < DEVICE_COUNT; i++) {
      const DevEntry &dev = DEVICES[i];
      html += String("<tr><td>") + dev.aid + "</td><td>" + dev.name + "</td><td>" + dev.type +
              "</td><td>" + (dev.knx_sw ? dev.knx_sw : "-") + "</td><td>" +
              (dev.knx_temp ? dev.knx_temp : "-") + "</td><td>" + (dev.module[0] ? dev.module : "-") + "</td></tr>";
    }
    html += "</table><p><a href=/topics>返回主题管理</a> | <a href=/>返回配置页</a></p></body></html>";
    web.send(200, "text/html", html);
  });
  web.on("/topics/del", HTTP_POST, []() {
    if (web.hasArg("topic")) bemfa::del_topic(web.arg("topic").c_str());
    web.send(200, "text/html", "已删除。<a href=/topics>返回</a>");
  });
  web.on("/bemfa/provision", HTTP_GET, []() {
    bemfa::provision_topics();
    web.send(200, "text/html", "自动建主题完成,串口看结果。<a href=/topics>查看主题</a> | <a href=/>返回</a>");
  });
  web.on("/gw/discover", HTTP_GET, []() {
    gw_discover();
    String n = String(dyn_devs.size());
    web.send(200, "text/html", "网关发现完成:发现 " + n + " 台气候设备(串口看详情)。<a href=/devices>设备表</a> | <a href=/>返回</a>");
  });
  web.on("/gw/reset", HTTP_GET, []() {
    gw_discover_reset();
    web.send(200, "text/html", "已恢复静态设备表。<a href=/devices>设备表</a> | <a href=/>返回</a>");
  });
  web.on("/reports", HTTP_GET, []() {
    String html = "<html><head><meta charset=utf-8><title>目录采集</title>"
                  "<meta http-equiv=refresh content=10></head><body>"
                  "<h2>目录采集(未知设备回报,最近 50 条,每 10 秒自动刷新)</h2>"
                  "<p>用法:走遍家里,按每个面板的每个键、开关每个灯。每条记录对应一个回路:"
                  "cid = 设备 nodeId,dp = 回路号。记下对照关系后填入 config.h 重新烧录。</p>"
                  "<p>采集开关:<a href=/reports/toggle>切换</a>(当前:"
                  + String(report_mode ? "开" : "关") + ")</p>"
                  "<table border=1 cellpadding=4><tr><th>时间</th><th>cid</th><th>dp</th><th>值</th></tr>";
    for (auto &r : report_log)
      html += String("<tr><td>") + r.ts + "</td><td>" + r.cid + "</td><td>" + r.dp + "</td><td>" + r.val + "</td></tr>";
    html += "</table><p><a href=/>返回</a></p></body></html>";
    web.send(200, "text/html", html);
  });
  web.on("/reports/toggle", HTTP_GET, []() {
    report_mode = !report_mode;
    web.send(200, "text/html", String("目录采集:") + (report_mode ? "开" : "关") + "。<a href=/reports>返回</a>");
  });
  web.begin();
}

void loop() {
  ArduinoOTA.handle();
  web.handleClient();
  tuya::loop();
  bemfa::loop();
  ha::loop();

  // 状态轮询:每 8s 查一个模块(顺序低频,避免打崩网关协议栈)
  if (millis() - last_poll > 8000) {
    last_poll = millis();
    poll_once();
  }

  // WiFi 重连
  if (millis() - last_wifi_check > 30000) {
    last_wifi_check = millis();
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect();
      WiFi.reconnect();
    }
  }
  delay(2);
}
