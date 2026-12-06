#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <time.h>
#include <map>
#include <Preferences.h>
#include "config.h"
#include "config_store.h"
#include "bridge_mqtt.h"
#include "gateway.h"
#include "bemfa_api.h"
#include "webui.h"
#include "zs_login.h"
#include "zs_scene.h"
#include "zlog.h"

// 全局网关实例(main 持有,指针传给桥)
static GatewaySide gw("", "", "");

// ================= 运行时状态 =================
static BridgeConfig cfg;
static WebServer web(80);
static bool wifi_ok = false;
static bool ap_mode = false;          // 配网模式(WiFi 连不上时开热点)
static unsigned long wifi_started = 0;

// ================= 设备查找 =================
static const DevEntry *find_dev(const char *aid) {
  for (uint8_t i = 0; i < DEVICE_COUNT; i++)
    if (strcmp(DEVICES[i].aid, aid) == 0) return &DEVICES[i];
  return nullptr;
}
static const char *aid_of(const char *cid) {
  for (uint8_t i = 0; i < DEVICE_COUNT; i++)
    if (strcmp(DEVICES[i].cid, cid) == 0) return DEVICES[i].aid;
  for (uint8_t i = 0; i < PANEL_COUNT; i++)
    if (strcmp(PANELS[i].cid, cid) == 0) return PANELS[i].aid;
  return nullptr;
}

// ================= 灯光扫描(目录采集模式)=================
// state_cb 期间收集 (cid, dp, value);触发:sigQry + 用户按墙面板
static bool scan_active = false;
static unsigned long scan_deadline = 0;
struct ScanHit { String cid, dp, val; };
static std::vector<ScanHit> scan_hits;
static void scan_feed(const char *cid, const char *dp, const char *value) {
  for (auto &h : scan_hits)
    if (h.cid == cid && h.dp == dp) { h.val = value; return; }
  scan_hits.push_back({cid, dp, value});
  Serial.printf("[scan] %s dp%s=%s (累计 %d)\n", cid, dp, value, (int)scan_hits.size());
}

// ===== 场景按钮指纹匹配:2.5s 内 ≥2 条状态变化 = 一次"爆发" =====
struct ScanEv { unsigned long t; String cid, dp, val; };
struct BurstHit { String scene_name, rule_id; int matched, total; String detail; };
static std::vector<ScanEv> burst;
static std::vector<BurstHit> burst_hits;
static std::vector<zsscene::SceneInfo> scene_cache;   // /scan/start 时预载
static bool scene_cache_ok = false;

static void burst_close() {
  if (burst.size() >= 2 && scene_cache_ok) {
    int best_score = 0;
    size_t best_idx = SIZE_MAX;
    for (size_t i = 0; i < scene_cache.size(); i++) {
      const auto &sc = scene_cache[i];
      if (sc.actions.empty()) continue;
      int score = 0;
      for (const auto &act : sc.actions) {
        for (const auto &ev : burst) {
          if (ev.cid == act.entity_id && ev.dp == act.dp &&
              (act.val == "toggle" || act.val == ev.val)) {
            score++;
            break;
          }
        }
      }
      if (score > best_score) { best_score = score; best_idx = i; }
    }
    if (best_idx != SIZE_MAX && best_score >= 2 &&
        best_score >= (int)(scene_cache[best_idx].actions.size() * 2 / 3 + 1)) {
      const auto &sc = scene_cache[best_idx];
      String detail;
      for (const auto &ev : burst)
        detail += String(detail.length() ? "; " : "") + ev.cid.substring(0, 10) + " dp" + ev.dp + "=" + ev.val;
      burst_hits.push_back({sc.name, sc.rule_id, best_score, (int)sc.actions.size(), detail});
      Serial.printf("[scan] ★ 场景指纹命中「%s」(%d/%d 动作) ruleId=%s\n",
                    sc.name.c_str(), best_score, (int)sc.actions.size(), sc.rule_id.c_str());
    }
  }
  burst.clear();
}

static void scan_burst_feed(const char *cid, const char *dp, const char *value) {
  if (!scan_active) return;
  unsigned long now = millis();
  if (burst.size() && now - burst.back().t > 2500) burst_close();  // 爆发窗口闭合
  burst.push_back({now, cid, dp, value});
}

// ================= 命令路由(KNX 本地直控,毫秒级)=================
static void route_state(const char *aid, const char *dp, const char *value);
static void route_command(const char *aid, const char *dp, const char *value, uint8_t ctype) {
  const DevEntry *dev = find_dev(aid);
  if (!dev) {
    // 静态表没有 → aid 字段即涂鸦 nodeId(主题绑定的面板回路,cid 直控)
    if (tuya::publish_dps(aid, dp, value, ctype)) {
      Serial.printf("[exec] %s dp%s=%s via 涂鸦云 cid直控 ctype%d\n", aid, dp, value, ctype);
      bemfa::sync_state(aid, dp, value);
      return;
    }
    Serial.printf("[exec] 未知设备 %s 且涂鸦云未连\n", aid);
    return;
  }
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
  // ⚠️ available() 门控:网关不可达时绝不走 KNX(单次最长 ~16s 阻塞),立即落涂鸦通路
  if (addr && gw.available() && gw.control_knx(addr, type, val)) {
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
  const DevEntry *st_dev = find_dev(aid);
  if (st_dev && strcmp(st_dev->type, "curtain") == 0 && strcmp(dp, st_dev->state_dp) == 0) {
    // dp2 位置数字(>0 开) / dp1 枚举(open|true 开;close|stop 关)
    bool open = (strcmp(value, "true") == 0 || strcmp(value, "open") == 0 || atoi(value) > 0);
    value = open ? "true" : "false";
  }
  // HA 状态:温度走 temp_state,其余走 state
  // HA 状态:温度走 temp_state,其余走 state
  const DevEntry *dev = find_dev(aid);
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
  const DevEntry *dev;    // 一模块对一台气候设备
};
static PollMod poll_mods[16];
static uint8_t poll_count = 0;
static uint8_t poll_idx = 0;
static unsigned long last_poll = 0;

// 数值型 dp(温度/模式/风速);其余按开关布尔处理
static bool numeric_dp(const DevEntry *dev, const char *dp) {
  if (strcmp(dp, "2") == 0 || strcmp(dp, "32") == 0 || strcmp(dp, "4") == 0 || strcmp(dp, "5") == 0) return true;
  if (strcmp(dp, "24") == 0 && strcmp(dev->type, "thermostat") == 0) return true;
  if (strcmp(dp, "102") == 0) return true;
  return false;
}

static void poll_build() {
  poll_count = 0;
  for (uint8_t i = 0; i < DEVICE_COUNT && poll_count < 16; i++) {
    const char *m = DEVICES[i].module;
    if (!m || !m[0]) continue;
    bool dup = false;
    for (uint8_t j = 0; j < poll_count; j++)
      if (strcmp(poll_mods[j].id, m) == 0) { dup = true; break; }
    if (!dup) {
      strlcpy(poll_mods[poll_count].id, m, 16);
      poll_mods[poll_count].dev = &DEVICES[i];
      poll_count++;
    }
  }
  Serial.printf("[poll] 轮询模块 %d 个\n", poll_count);
}

static uint8_t gw_fail_streak = 0;
static unsigned long gw_backoff_until = 0;  // 网关连续失败后静默期(loop 不能被 32s HTTP 阻塞饿死)

static void poll_once() {
  if (poll_count == 0 || !wifi_ok) return;
  if (millis() < gw_backoff_until) return;
  PollMod &pm = poll_mods[poll_idx];
  poll_idx = (poll_idx + 1) % poll_count;
  String resp = gw.query_knx(pm.id);
  if (resp.length() == 0) {
    // 2 连败 → 退避 2 分钟(网关断电/离网时保住 web/MQTT/OTA 响应性)
    if (++gw_fail_streak >= 2) {
      gw_fail_streak = 0;
      gw_backoff_until = millis() + 120000UL;
      Serial.println("[poll] 网关连续失败,轮询暂停 2 分钟");
    }
    return;
  }
  gw_fail_streak = 0;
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

// ================= Web 配置页(引导式向导)=================
static bool gw_ok = false;   // 网关登录/模块加载最近一次结果(向导步骤 2)

// 五步状态摘要行
static String step_row(int no, const char *name, bool ok, const String &detail, const char *href) {
  String mark = ok ? "✅" : "⬜";
  return String("<p>") + mark + " 第" + no + "步 <a href='" + href + "'><b>" + name +
         "</b></a> — " + detail + "</p>";
}

static void handle_root() {
  String body = "<h2>全屋桥配置向导</h2>"
    "<div class=step id=s1><div class='num todo' id=c1>1</div><div><a href=/setup/wifi>连接 WiFi</a><div class=det id=d1>…</div></div></div>"
    "<div class=step id=s2><div class='num todo' id=c2>2</div><div><a href=/setup/gw>连接中枢网关</a><div class=det id=d2>…</div></div></div>"
    "<div class=step id=s3><div class='num todo' id=c3>3</div><div><a href=/setup/bemfa>巴法云</a><div class=det id=d3>…</div></div></div>"
    "<div class=step id=s4><div class='num todo' id=c4>4</div><div><a href=/setup/tuya>认证配置(智好生活)</a><div class=det id=d4>…</div></div></div>"
    "<div class=step id=s5><div class='num todo' id=c5>5</div><div><a href=/setup/verify>验证</a><div class=det id=d5>…</div></div></div>"
    "<p>—— 常用工具 ——</p><div class=nav>"
    "<a href=/topics>主题绑定</a><a href=/btopic>巴法云主题云管理</a><a href=/scan>灯光扫描绑定</a>"
    "<a href=/scenes>智好生活场景</a>"
    "<a href=/devices>设备对照表</a><a href=/log>运行日志</a>"
    "<a href=/advanced>高级配置</a></div>"
    "<script>function up(){fetch('/api/status').then(r=>r.json()).then(s=>{"
    "const st={1:{ok:s.wifi,open:true,txt:s.wifi?('IP '+s.ip):'热点 192.168.4.1'},"
    "2:{ok:s.gw,open:s.wifi,txt:!s.wifi?'🔒 先完成第1步':(s.gw?'登录正常':'未验证/失败')},"
    "3:{ok:s.bemfa,open:s.gw,txt:!s.gw?'🔒 先完成第2步':(s.bemfa?'uid 已配':'待配置')},"
    "4:{ok:s.tuya,open:s.bemfa,txt:!s.bemfa?'🔒 先完成第3步':(s.tuya?'已连接':'未连接')},"
    "5:{ok:s.scan>0,open:s.tuya,txt:!s.tuya?'🔒 先完成第4步':(s.scan+' 条灯光记录')}}"
    "for(let i=1;i<=5;i++){const o=st[i],c=document.getElementById('c'+i),d=document.getElementById('d'+i),"
    "w=document.getElementById('s'+i);if(!c)return;"
    "c.className='num '+(o.ok?'done':(o.open?'todo':'lock'));"
    "c.textContent=o.ok?'✓':(o.open?i:'🔒');d.textContent=o.txt;"
    "w.className='step '+(o.ok?'done':(o.open?'todo':'lock'));}"
    "}).catch(()=>{})}up();setInterval(up,10000);</script>";
  web.send(200, "text/html", webui_shell("配置向导", body));
}

// 步骤页公共头(卡片化内容的前置)
static String page_head(const char *title) {
  return String("<h2>") + title + "</h2><p><a href=/>&larr; 向导总览</a></p>";
}

// 按真实语音链路给主题发一条命令(bemfa 命令同路径);scene 类型走 rule.trigger
static bool topic_send(const String &topic, const String &value, String &detail) {
  String tj = bemfa::topics_json();
  JsonDocument doc;
  if (deserializeJson(doc, tj) != DeserializationError::Ok) {
    detail = "绑定表解析失败";
    return false;
  }
  for (JsonObject o : doc.as<JsonArray>()) {
    if (strcmp(o["topic"] | "", topic.c_str()) == 0) {
      const char *dev = o["device"] | "";
      const char *dp = o["dp"] | "1";
      const char *kind = o["kind"] | "light";
      if (strcmp(kind, "scene") == 0) {
        String err;
        bool ok = zsscene::run(dev, err);
        detail = String("场景「") + (o["name"] | dev) + "」" + (ok ? "已执行" : ("失败:" + err));
        return ok;
      }
      uint8_t ctype = (strcmp(kind, "ac") == 0) ? 0 : 1;
      route_command(dev, dp, value.c_str(), ctype);
      detail = String(dev) + " dp" + dp + " = " + value;
      return true;
    }
  }
  detail = "未找到该主题的绑定";
  return false;
}

// 已绑主题管理表:每条主题带 验证(开/关) + 重新配置 + 删除
static String topics_manager_html() {
  String tj = bemfa::topics_json();
  JsonDocument doc;
  if (deserializeJson(doc, tj) != DeserializationError::Ok)
    return "<p>(绑定表解析失败)</p>";
  String html;
  if (doc.as<JsonArray>().size() == 0)
    return "<p>暂无绑定主题。到 <a href=/scan>灯光扫描绑定</a> 或 <a href=/scenes>智好生活场景</a> 添加。</p>";
  for (JsonObject o : doc.as<JsonArray>()) {
    String topic(o["topic"] | "");
    String dev(o["device"] | "");
    String kind(o["kind"] | "light");
    String dp(o["dp"] | "1");
    html += String("<div class=card><b>") + topic + "</b> <span class=small>[" + kind + " dp" + dp +
             " → " + dev + "]</span>"
             "<form style=display:inline method=POST action=/topics/verify>" +
             "<input type=hidden name=topic value='" + topic + "'>" +
             "<select name=value><option value=true>开</option><option value=false>关</option>"
             "<option value=open>开帘</option><option value=close>关帘</option></select>" +
             "<input type=submit value=验证></form>"
             "<form style=display:inline method=POST action=/topics/del>" +
             "<input type=hidden name=topic value='" + topic + "'>" +
             "<input type=submit value=删除></form>"
             "<form method=POST action=/topics/rebind>" +
             "<input type=hidden name=topic value='" + topic + "'>" +
             "设备/规则ID: <input name=device value='" + dev + "' size=30> "
             "类型: <select name=kind>";
    const char *kinds[] = {"light", "curtain", "ac", "scene", "switch", "socket"};
    for (const char *k : kinds)
      html += String("<option value=") + k + (kind == k ? " selected" : "") + ">" + k + "</option>";
    html += String("</select> dp: <input name=dp value='" + dp + "' size=4>" +
            "<input type=submit value=重新绑定></form></div>");
  }
  return html;
}

// /api/status:向导总览 5 秒轮询的数据源
static void handle_api_status() {
  JsonDocument doc;
  doc["wifi"] = wifi_ok;
  doc["ip"] = WiFi.localIP().toString();
  doc["ap"] = ap_mode;
  doc["gw"] = gw_ok || gw.available();   // 手动验证过 或 当前会话有效
  doc["bemfa"] = strlen(cfg.bemfa_uid) > 0;
  doc["tuya"] = tuya::connected;
  doc["scan"] = scan_hits.size();
  String out;
  serializeJson(doc, out);
  web.send(200, "application/json", out);
}

// 步骤 1:WiFi(支持自动扫描,下拉选择)
static void handle_setup_wifi() {
  String cur = wifi_ok ? String("✅ 已连接 ") + WiFi.localIP().toString()
                       : String("❌ 未连接(若首次配置,本页在热点 192.168.4.1 下)");
  String html = page_head("第1步 连接 WiFi");
  html += String("<p>当前: ") + cur + "</p>";

  bool do_scan = web.hasArg("scan");
  if (do_scan) {
    // 阻塞扫描(约 2-4 秒,浏览器会等待)
    int n = WiFi.scanNetworks();
    std::map<String, int> best;  // ssid → 最强 rssi
    std::map<String, bool> locked;
    for (int i = 0; i < n; i++) {
      String ssid = WiFi.SSID(i);
      if (!ssid.length()) continue;  // 跳过隐藏网络
      int rssi = WiFi.RSSI(i);
      auto it = best.find(ssid);
      if (it == best.end() || rssi > it->second) {
        best[ssid] = rssi;
        locked[ssid] = WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
      }
    }
    // 按信号强度排序
    std::vector<std::pair<int, String>> sorted;
    for (auto &kv : best) sorted.push_back({kv.second, kv.first});
    std::sort(sorted.begin(), sorted.end(),
              [](const auto &a, const auto &b) { return a.first > b.first; });
    int found = (int)sorted.size();

    html += String("<p>扫描到 <b>") + found + "</b> 个网络(按信号排序):</p>"
            "<form method=POST action=/setup/save>"
            "<input type=hidden name=step value=wifi>"
            "WiFi 名称: <select name=wifi_ssid>";
    for (auto &s : sorted) {
      String label = s.second + " (" + String(s.first) + "dBm" +
                     (locked[s.second] ? " 🔒" : " 开放") + ")";
      html += "<option value='" + s.second + "'>" + label + "</option>";
    }
    html += "</select><br>WiFi 密码: <input name=wifi_pass type=password><br>"
            "<input type=submit value=连接所选 WiFi></form>"
            "<p class=small>隐藏网络或扫描不到?手动填写: </p>";
  } else {
    html += "<div class=card><a href=/setup/wifi?scan=1><b>📡 扫描附近 WiFi</b></a>(约 3 秒)</div>";
  }

  html += "<form method=POST action=/setup/save>"
          "<input type=hidden name=step value=wifi>"
          "WiFi 名称(手动): <input name=wifi_ssid><br>"
          "WiFi 密码: <input name=wifi_pass type=password><br>"
          "<input type=submit value=连接></form>";
  web.send(200, "text/html", webui_shell("第1步 连接 WiFi", html));
}

// 步骤门禁:顺序 = 1 WiFi → 2 网关 → 3 巴法云 → 4 认证 → 5 验证
static bool wizard_locked(int no, bool ok, const char *msg) {
  if (ok) return false;
  String next_url = "/";
  String next_name = "向导总览";
  if (no == 1) { next_url = "/setup/gw"; next_name = "中枢网关"; }
  else if (no == 2) { next_url = "/setup/bemfa"; next_name = "巴法云"; }
  else if (no == 3) { next_url = "/setup/tuya"; next_name = "认证配置"; }
  else if (no == 4) { next_url = "/setup/verify"; next_name = "验证"; }
  web.send(200, "text/html", webui_shell("步骤未解锁",
    String("<h2>🔒 第") + no + "步未解锁</h2><p class=dim>" + msg +
    "</p><div class=card>"
    "<p><a href=" + next_url + ">⏭ 跳过此步,直接配置" + next_name + " →</a>(条件具备后可回来补做)</p>"
    "<p><a href=/>← 返回向导总览</a></p></div>"));
  return true;
}

static void handle_setup_gw() {
  if (wizard_locked(2, wifi_ok, "先完成第 1 步:连接 WiFi")) return;
  String html = page_head("第2步 连接中枢网关(HC5)");
  html += String("<p>当前: ") + (gw_ok ? "✅ 登录正常" : "⬜ 未验证") +
           "(网关是 KNX 全屋执行的核心,连不上则只剩涂鸦云通路)</p>"
           "<form method=POST action=/setup/save>"
           "<input type=hidden name=step value=gw>"
           "网关地址: <input name=gw_host value='" + String(cfg.gw_host) + "'><br>"
           "网关账号: <input name=gw_user value='" + String(cfg.gw_user) + "'><br>"
           "网关密码: <input name=gw_pass type=password value='" + String(cfg.gw_pass) + "'><br>"
           "<input type=submit value=保存并测试></form>";
  web.send(200, "text/html", webui_shell("第2步 连接中枢网关", html));
}

// 步骤 3:巴法云
static void handle_setup_bemfa() {
  if (wizard_locked(3, gw_ok, "先完成第 2 步:连接中枢网关")) return;
  String html = page_head("第3步 巴法云(米家/小爱入口)");
  html += String("<p>当前: ") + (strlen(cfg.bemfa_uid) ? String("✅ uid 已配") : String("⬜ 未配")) +
           "(uid = 巴法云控制台的私钥,主题创建/订阅全靠它;无需账号密码)</p>"
           "<form method=POST action=/setup/save>"
           "<input type=hidden name=step value=bemfa>"
           "bemfa uid: <input name=bemfa_uid size=36 value='" + String(cfg.bemfa_uid) + "'><br>"
           "<input type=submit value=保存并测试></form>"
           "<p>配好后到 <a href=/btopic>巴法云主题云管理</a> 建主题(小爱入口主题必须在 MQTT 设备云)。</p>";
  web.send(200, "text/html", webui_shell("第2步 巴法云", html));
}

// 步骤 4:认证配置(智好生活 → 涂鸦会话)
static void handle_setup_tuya() {
  if (wizard_locked(4, strlen(cfg.bemfa_uid) > 0, "先完成第 3 步:巴法云")) return;
  String html = page_head("第4步 认证配置(智好生活账号 → 涂鸦会话,灯光/窗帘通路)");
  html += String("<p>当前: ") + (tuya::connected ? String("✅ 已连接") : String("⬜ 未连接")) +
           "(凭据来自智好生活 App 会话;灯光/窗帘面板回路走这条通路)</p>"
           "<div class=card><h3>方式 A:智好生活账号自动获取(推荐)</h3>"
           "<p class=small>输入 App 登录账号密码,设备自动完成登录并提取全部会话凭据。</p>"
           "<form method=POST action=/setup/zs/login>"
           "手机号: <input name=zs_mobile value='" + String(cfg.zs_mobile) + "'><br>"
           "密码: <input name=zs_pass type=password><br>"
           "<input type=submit value=自动登录并提取凭据></form></div>"
           "<div class=card><h3>方式 B:手动填写</h3>"
           "<form method=POST action=/setup/save>"
           "<input type=hidden name=step value=tuya>"
           "涂鸦 user: <input name=tuya_user size=60 value='" + String(cfg.tuya_user) + "'><br>"
           "涂鸦 pass: <input name=tuya_pass value='" + String(cfg.tuya_pass) + "'><br>"
           "涂鸦 clientId: <input name=tuya_cid size=60 value='" + String(cfg.tuya_client_id) + "'><br>"
           "会话 localKey(16位): <input name=session_key value='" + String(cfg.session_key) + "'><br>"
           "网关 devId(HC5): <input name=gw_dev size=26 value='" + String(cfg.gateway_dev_id) + "'><br>"
           "<input type=submit value=保存并测试></form></div>";
  web.send(200, "text/html", webui_shell("第3步 认证配置", html));
}

// 智好生活账号登录(自动提取涂鸦凭据)
static void handle_zs_login() {
  String mobile = web.arg("zs_mobile");
  String pass = web.arg("zs_pass");
  if (!mobile.length() || !pass.length()) {
    web.send(200, "text/html", webui_shell("智好生活登录", "<h2>智好生活登录</h2><p>手机号/密码不能为空。</p><p><a href=/setup/tuya>返回</a></p>"));
    return;
  }
  BridgeConfig cfg_local = cfg;
  zslogin::LoginResult r = zslogin::login_and_configure("86", mobile, pass, cfg_local);
  if (r.ok) {
    cfg = cfg_local;
    tuya::setup(cfg);
    tuya::reconnect_now();
  }
  String body = String("<h2>智好生活登录</h2><p>") + (r.ok ? "✅ " : "❌ ") + r.msg + "</p>";
  if (r.ok) {
    body += String("<div class=card>"
                   "<p>涂鸦 user: <code>") + r.mqtt_user.substring(0, 40) + "...</code></p>"
                   "<p>涂鸦 pass: <code>" + r.mqtt_pass + "</code></p>"
                   "<p>ecode: <code>" + r.ecode + "</code></p>"
                   "<p class=small>凭据已保存;涂鸦连接状态见向导总览。</p></div>";
  }
  body += "<p><a href=/setup/tuya>返回认证配置</a> | <a href=/>向导总览</a> | <a href=/setup/verify>验证 →</a></p>";
  web.send(200, "text/html", webui_shell("智好生活登录", body));
}

// 步骤 5:验证
static void handle_setup_verify() {
  if (wizard_locked(5, tuya::connected, "先完成第 4 步:认证配置")) return;
  String html = page_head("第5步 验证");
  html += String("<p>链路状态:WiFi ") + (wifi_ok ? String("✅") : String("❌")) +
           " | 网关 " + (gw_ok ? String("✅") : String("❌")) +
           " | 巴法云 uid " + (strlen(cfg.bemfa_uid) ? String("✅") : String("❌")) +
           " | 涂鸦 " + (tuya::connected ? String("✅") : String("❌")) + "</p>"
           "<p><b>灯光全链路验证</b>:到 <a href=/scan>灯光扫描绑定</a> 页 → 开始采集 → 按墙面板按键 → "
           "绑定主题到回路 → 发送验证(真语音链路)。</p>"
           "<p><b>场景验证</b>:到 <a href=/scenes>智好生活场景</a> 页 → 直接「执行」测试整组动作,或绑定主题后语音触发。</p>"
           "<p><b>语音验证</b>:巴法云主题建好后,直接对小爱说话(主题必须在 MQTT 设备云,见 <a href=/btopic>巴法云主题管理</a>)。</p>"
           "<p><b>自动化/状态</b>:<a href=/topics>主题绑定列表</a> | <a href=/devices>设备对照表</a></p>"
           "<h3>已绑主题(就地验证 / 重新配置)</h3>" + topics_manager_html() +
           "<div class=card><a href=/wizard/done><b>✅ 全部验证通过?完成配置,关闭管理热点</b></a>"
           "<p class=small>关闭后可用局域网 IP 或 OTA(zsh-bridge / 密码 zshota)继续访问。</p></div>";
  web.send(200, "text/html", webui_shell("第5步 验证", html));
}

// 统一保存:按 step 保存对应字段并立即实测
static void handle_setup_save() {
  String step = web.arg("step");
  if (step == "wifi") {
    if (web.hasArg("wifi_ssid") && web.arg("wifi_ssid").length() > 0) {
      Preferences wp;
      wp.begin("wifi", false);
      wp.putString("ssid", web.arg("wifi_ssid"));
      wp.putString("pass", web.arg("wifi_pass"));
      wp.end();
    }
    // AP_STA 双模式:连接新 WiFi 的同时保持热点,响应页能直接报告结果
    WiFi.mode(WIFI_AP_STA);
    WiFi.disconnect();
    Preferences wp;
    wp.begin("wifi", true);
    String ssid = wp.getString("ssid", "");
    String pass = wp.getString("pass", "");
    wp.end();
    WiFi.begin(ssid.c_str(), pass.c_str());
    int wait = 0;
    while (WiFi.status() != WL_CONNECTED && wait < 24) { delay(500); wait++; }
    wifi_ok = WiFi.status() == WL_CONNECTED;
    if (wifi_ok) {
      // ⚠️ 不做自动跳转:热点网段可能与运营商路由冲突,新 IP 未必可达
      // 用户留在热点 192.168.4.1 继续向导(本页所有步骤都在热点可用)
      String new_ip = WiFi.localIP().toString();
      String body = String("<h2>✅ WiFi 连接成功!</h2>"
                      "<div class=card><p>板子已连上 <b>") + ssid + "</b></p>"
                      "<p>局域网地址: <b>http://" + new_ip + "</b> <span class=small>(回家后用这个访问)</span></p>"
                      "<p class=small>⚠️ 继续配置请<b>留在本页(热点 192.168.4.1)</b>,向导后续步骤都在热点可用。</p>"
                      "<p><a href=/>继续向导 第2步 网关</a></p></div>";
      web.send(200, "text/html", webui_shell("WiFi 连接成功", body));
      // 热点保持开放:用户在热点里继续向导后续步骤
      Serial.println("[wifi] 向导继续中,热点保持开放");
      WiFi.mode(WIFI_STA);
      Serial.printf("[wifi] 切换完成,新地址 %s = http://zshbridge.local\n", WiFi.localIP().toString().c_str());
    } else {
      web.send(200, "text/html", webui_shell("WiFi 连接失败",
               String("<h2>❌ WiFi 连接失败</h2><p>密码错误或信号不足,仍处于热点模式。</p>"
                      "<p><a href=/setup/wifi?scan=1>← 重新扫描选择</a> | <a href=/>向导总览</a></p>")));
      WiFi.mode(WIFI_AP);
    }
    return;
  }
  if (step == "gw") {
    if (wizard_locked(2, wifi_ok, "先完成第 1 步:连接 WiFi")) return;
    if (web.hasArg("gw_host")) strlcpy(cfg.gw_host, web.arg("gw_host").c_str(), sizeof(cfg.gw_host));
    if (web.hasArg("gw_user")) strlcpy(cfg.gw_user, web.arg("gw_user").c_str(), sizeof(cfg.gw_user));
    if (web.hasArg("gw_pass")) strlcpy(cfg.gw_pass, web.arg("gw_pass").c_str(), sizeof(cfg.gw_pass));
    config_save(cfg);
    gw.configure(cfg.gw_host, cfg.gw_user, cfg.gw_pass);
    String mods = gw.load_modules("-1");
    gw_ok = mods.length() > 0 && mods.indexOf("\"code\":200") >= 0;
    int count = 0;
    if (gw_ok) {
      JsonDocument doc;
      if (deserializeJson(doc, mods) == DeserializationError::Ok) count = doc["data"].as<JsonArray>().size();
    }
    web.send(200, "text/html", webui_shell("网关", String(gw_ok ? "✅ 网关登录+模块加载正常(" : "❌ 连接失败(") + count + " 模块)。<a href=/setup/gw>重试</a> | <a href=/setup/bemfa>下一步:巴法云 →</a>"));
    return;
  }
  if (step == "bemfa") {
    if (wizard_locked(3, gw_ok, "先完成第 2 步:连接中枢网关")) return;
    if (web.hasArg("bemfa_uid")) strlcpy(cfg.bemfa_uid, web.arg("bemfa_uid").c_str(), sizeof(cfg.bemfa_uid));
    config_save(cfg);
    bemfa::setup(cfg);
    String j = bemfa_api::all_topics(cfg.bemfa_uid, bemfa_api::CLOUD_MQTT);
    int count = 0;
    bool ok = j.indexOf("\"code\":0") >= 0;
    if (ok) {
      JsonDocument doc;
      if (deserializeJson(doc, j) == DeserializationError::Ok) count = doc["data"]["data"].as<JsonArray>().size();
    }
    web.send(200, "text/html", webui_shell("巴法云", String(ok ? "✅ 巴法云 API 正常,MQTT 云现有 " : "❌ 查询失败(uid 无效或网络不通),") + count +
             " 个主题。<a href=/btopic>主题云管理</a> | <a href=/setup/tuya>下一步:认证配置 →</a>"));
    return;
  }
  if (step == "tuya") {
    if (wizard_locked(4, strlen(cfg.bemfa_uid) > 0, "先完成第 3 步:巴法云")) return;
    if (web.hasArg("tuya_user")) strlcpy(cfg.tuya_user, web.arg("tuya_user").c_str(), sizeof(cfg.tuya_user));
    if (web.hasArg("tuya_pass")) strlcpy(cfg.tuya_pass, web.arg("tuya_pass").c_str(), sizeof(cfg.tuya_pass));
    if (web.hasArg("tuya_cid")) strlcpy(cfg.tuya_client_id, web.arg("tuya_cid").c_str(), sizeof(cfg.tuya_client_id));
    if (web.hasArg("session_key")) strlcpy(cfg.session_key, web.arg("session_key").c_str(), sizeof(cfg.session_key));
    if (web.hasArg("gw_dev")) strlcpy(cfg.gateway_dev_id, web.arg("gw_dev").c_str(), sizeof(cfg.gateway_dev_id));
    config_save(cfg);
    tuya::setup(cfg);
    bool ok = tuya::reconnect_now();
    web.send(200, "text/html", webui_shell("涂鸦认证", String(ok ? "✅ 涂鸦云已连接(会话有效)" : "❌ 连接失败(会话过期或参数错;串口看 CONNACK)") +
             "。<a href=/setup/tuya>重试</a> | <a href=/setup/verify>下一步:验证 →</a>"));
    return;
  }
  web.send(200, "text/html", webui_shell("配置", "未知步骤。<a href=/>返回</a>"));
}

// 高级配置(旧全量表单,向导之外的后门)
static void handle_advanced() {
  String html = page_head("高级配置(全量表单,保存后重启)");
  html += String("<form method=POST action=/save>"
                "bemfa uid: <input name=bemfa_uid value='" + String(cfg.bemfa_uid) + "'><br>"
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
                "<p><a href=/>返回向导</a></p>");
  web.send(200, "text/html", webui_shell("高级配置", html));
}

static void handle_save() {
  if (web.hasArg("bemfa_uid")) strlcpy(cfg.bemfa_uid, web.arg("bemfa_uid").c_str(), sizeof(cfg.bemfa_uid));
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
  if (ssid.length() == 0) { ssid = "YOUR_WIFI_SSID"; pass = "YOUR_WIFI_PASS"; }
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
    // 向导未完成 → 热点常驻(用户在 192.168.4.1 继续配置;部分热点隔离客户端流量)
    Preferences wz;
    wz.begin("zshbridge", true);
    bool wizard_done = wz.getBool("wizard_done", false);
    wz.end();
    if (!wizard_done) {
      WiFi.mode(WIFI_AP_STA);
      WiFi.softAP("ZSH-Bridge", "zsh12345");
      Serial.printf("[wifi] %s OK;向导未完成,管理热点常驻 192.168.4.1\n", WiFi.localIP().toString().c_str());
    } else {
      WiFi.mode(WIFI_STA);
      Serial.printf("[wifi] %s OK\n", WiFi.localIP().toString().c_str());
    }
  }
  configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org");
}

void setup() {
  Serial.begin(115200);
  delay(200);
  config_load(cfg);
  setup_wifi();

  // mDNS:固定域名 http://zshbridge.local(换 WiFi 后地址不再未知)
  if (MDNS.begin("zshbridge")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("[mdns] http://zshbridge.local 就绪");
  }

  // OTA
  ArduinoOTA.setHostname("zsh-bridge");
  ArduinoOTA.setPassword("zshota");
  ArduinoOTA.begin();

  // 回调接线(bemfa/HA 命令 → route_command;涂鸦状态 cid→aid → route_state)
  command_cb = route_command;
  state_cb = [](const char *cid, const char *dp, const char *value) {
    if (scan_active) { scan_feed(cid, dp, value); scan_burst_feed(cid, dp, value); }
    const char *aid = aid_of(cid);
    if (aid) route_state(aid, dp, value);
    else bemfa::sync_state(cid, dp, value);  // cid 直绑主题的状态回显
  };

  // 网关 + 三路 MQTT(气候 KNX 直控;灯光/窗帘涂鸦 ctype;状态 queryKnx 轮询 + 涂鸦回执)
  gw.configure(cfg.gw_host, cfg.gw_user, cfg.gw_pass);
  gw_ok = gw.ensure_login();   // 开机自动登录结果同步到向导状态(修复"已认证却显示未认证")
  // 会话被踢/过期(rc=5)→ 用 NVS 里的账号密码自动重登并刷新涂鸦凭据
  tuya::set_relogin_callback([]() {
    if (!strlen(cfg.zs_mobile) || !strlen(cfg.zs_pass)) {
      Serial.println("[tuya] 自动重登跳过:无存储账号");
      return false;
    }
    Serial.printf("[tuya] 自动重登 %s…\n", cfg.zs_mobile);
    BridgeConfig cfg_new = cfg;
    zslogin::LoginResult r = zslogin::login_and_configure("86", cfg.zs_mobile, cfg.zs_pass, cfg_new);
    if (!r.ok) {
      Serial.printf("[tuya] 自动重登失败: %s\n", r.msg.c_str());
      return false;
    }
    cfg = cfg_new;
    tuya::setup(cfg);
    Serial.println("[tuya] 自动重登成功,凭据已刷新");
    return true;
  });
  tuya::setup(cfg);
  bemfa::setup(cfg);
  ha::setup(cfg);
  poll_build();

  // Web 配置页(引导式向导)
  web.on("/", HTTP_GET, handle_root);
  web.on("/setup/wifi", HTTP_GET, handle_setup_wifi);
  web.on("/setup/gw", HTTP_GET, handle_setup_gw);
  web.on("/setup/bemfa", HTTP_GET, handle_setup_bemfa);
  web.on("/setup/tuya", HTTP_GET, handle_setup_tuya);
  web.on("/setup/verify", HTTP_GET, handle_setup_verify);
  web.on("/setup/save", HTTP_POST, handle_setup_save);
  web.on("/setup/zs/login", HTTP_POST, handle_zs_login);
  web.on("/advanced", HTTP_GET, handle_advanced);
  web.on("/api/status", HTTP_GET, handle_api_status);
  web.on("/log", HTTP_GET, []() {
    String html = page_head("运行日志(最近事件,旧→新)");
    html += String("<p class=small>链路:WiFi ") + (wifi_ok ? "✅" : "❌") +
            " | 网关 " + (gw_ok ? "✅" : "❌") + " | 巴法云 " + (bemfa::connected ? "✅" : "❌") +
            " | 涂鸦 " + (tuya::connected ? "✅" : "❌") + " | HA " + (ha::connected ? "✅" : "❌") + "</p>";
    html += String("<p class=small>网关 devId: ") +
            (cfg.gateway_dev_id[0] ? String(cfg.gateway_dev_id) : String("⚠️ 未配置(灯光扫描/状态回报不可用)")) + "</p>";
    html += String("<p class=small>localKey(解密密钥): ") +
            (strlen(cfg.session_key) ? String("已配(") + strlen(cfg.session_key) + " 字符)" : String("⚠️ 缺失——mb/in 状态将全部解密失败,重新登录可补")) + "</p>";
    html += "<pre>" + zlog::dump() + "</pre>";
    html += "<meta http-equiv=refresh content=10>"
            "<p><a href=/>向导总览</a> | <a href=/scan>灯光扫描</a> | <a href=/setup/tuya>认证配置</a></p>";
    web.send(200, "text/html", webui_shell("运行日志", html));
  });
  web.on("/save", HTTP_POST, handle_save);
  web.on("/topics", HTTP_GET, []() {
    String html = page_head("主题绑定(验证 / 重新配置 / 删除)");
    html += topics_manager_html();
    html += String("<h3>新增主题</h3><form method=POST action=/topics/add>"
            "主题名: <input name=topic><br>"
            "设备 aid: <input name=device><br>"
            "类型: <select name=kind>"
                "<option value=light>灯</option>"
                "<option value=curtain>窗帘</option>"
                "<option value=ac>空调</option>"
                "<option value=scene>场景(设备=ruleId)</option>"
                "<option value=switch>开关</option>"
                "<option value=socket>插座</option>"
                "</select><br>"
            "主状态 dp: <input name=dp value=1><br>"
            "<input type=submit value=添加></form>"
            "<p><a href=/setup/verify>返回验证</a> | <a href=/>向导总览</a></p>");
    web.send(200, "text/html", webui_shell("主题绑定", html));
  });
  web.on("/topics/verify", HTTP_POST, []() {
    String topic = web.arg("topic"), value = web.arg("value");
    String detail;
    bool ok = topic_send(topic, value, detail);
    Serial.printf("[verify] %s = %s → %s\n", topic.c_str(), value.c_str(),
                  ok ? detail.c_str() : "失败");
    web.send(200, "text/html", webui_shell("主题验证",
             String(ok ? "✓ 已发送: " : "✗ ") + detail + "(观察设备动作)。<a href=/topics>返回</a> | <a href=/setup/verify>验证页</a>"));
  });
  web.on("/topics/rebind", HTTP_POST, []() {
    String topic = web.arg("topic");
    bool ok = bemfa::update_topic(topic.c_str(), web.arg("device").c_str(),
                                  web.arg("kind").c_str(), web.arg("dp").c_str());
    web.send(200, "text/html", webui_shell("重新绑定",
             String(ok ? "✓ 已更新 " : "✗ 未找到 ") + topic +
             " → " + web.arg("device") + " (" + web.arg("kind") + " dp" + web.arg("dp") + ")" +
             "。<a href=/topics>返回</a> | <a href=/topics/verify>去验证</a>"));
  });
  web.on("/topics/add", HTTP_POST, []() {
    if (web.hasArg("topic") && web.hasArg("device") && web.hasArg("kind"))
      bemfa::add_topic(web.arg("topic").c_str(), web.arg("device").c_str(),
                       web.arg("kind").c_str(), web.arg("dp").length() ? web.arg("dp").c_str() : "1");
    web.send(200, "text/html", webui_shell("主题绑定", "已添加,新增主题即时订阅生效。<a href=/topics>返回</a>"));
  });
  web.on("/wizard/done", HTTP_GET, []() {
    Preferences wz;
    wz.begin("zshbridge", false);
    wz.putBool("wizard_done", true);
    wz.end();
    web.send(200, "text/html", webui_shell("配置完成",
      "<h2>✅ 配置完成</h2><p>管理热点已关闭。设备正常工作,后续可通过局域网 IP 或 OTA 访问。</p>"
      "<p><a href=/>返回配置页</a></p>"));
    delay(2000);
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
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
    html += "</table><p><a href=/topics>返回主题管理</a> | <a href=/>返回配置页</a></p>";
    web.send(200, "text/html", webui_shell("设备对照表", html));
  });
  web.on("/topics/del", HTTP_POST, []() {
    if (web.hasArg("topic")) bemfa::del_topic(web.arg("topic").c_str());
    web.send(200, "text/html", webui_shell("主题绑定", "已删除。<a href=/topics>返回</a>"));
  });

  // ===== 巴法云主题云管理(创建/删除/MQTT 云迁移;只需 uid,无需账号密码)=====
  web.on("/btopic", HTTP_GET, []() {
    String html = "<html><head><meta charset=utf-8><title>巴法云主题</title></head><body>"
                  "<h2>巴法云主题云管理</h2>"
                  "<h3>MQTT 设备云(type=3,小爱入口必须在这)</h3><ul>";
    String j3 = bemfa_api::all_topics(cfg.bemfa_uid, bemfa_api::CLOUD_MQTT);
    {
      JsonDocument doc;
      if (deserializeJson(doc, j3) == DeserializationError::Ok) {
        for (JsonObject o : doc["data"]["data"].as<JsonArray>()) {
          html += "<li>" + String(o["topic"].as<const char*>()) + " (" + String(o["name"].as<const char*>()) +
                  ") <form style=display:inline method=POST action=/btopic/delete>"
                  "<input type=hidden name=topic value='" + String(o["topic"].as<const char*>()) +
                  "'><input type=submit value=删除云端></form></li>";
        }
      }
    }
    html += "</ul><h3>TCP 智能云(type=3,旧主题;小爱收不到,建议迁移或删除)</h3><ul>";
    String j1 = bemfa_api::all_topics(cfg.bemfa_uid, bemfa_api::CLOUD_TCP);
    {
      JsonDocument doc;
      if (deserializeJson(doc, j1) == DeserializationError::Ok) {
        for (JsonObject o : doc["data"]["data"].as<JsonArray>()) {
          html += "<li>" + String(o["topic"].as<const char*>()) + " (" + String(o["name"].as<const char*>()) +
                  ") <form style=display:inline method=POST action=/btopic/delete_tcp>" +
                  "<input type=hidden name=topic value='" + String(o["topic"].as<const char*>()) +
                  "'><input type=submit value=删除></form></li>";
        }
      }
    }
    html += "</ul>"
            "<h3>创建主题(自动带类型后缀校验:001插座/002灯/003风扇/005空调/009窗帘)</h3>"
            "<form method=POST action=/btopic/create>"
            "主题名: <input name=topic><br>"
            "显示名: <input name=name><br>"
            "<input type=submit value=创建到MQTT云></form>"
            "<form method=POST action=/btopic/migrate>"
            "<input type=submit value='一键迁移:TCP云全部→MQTT云'></form>"
            "<p><a href=/topics>本地主题绑定</a> | <a href=/scan>灯光扫描绑定</a> | <a href=/>返回配置页</a></p>";
    web.send(200, "text/html", webui_shell("巴法云主题云管理", html));
  });
  web.on("/btopic/create", HTTP_POST, []() {
    String topic = web.arg("topic"), name = web.arg("name");
    bool ok = bemfa_api::create_topic(cfg.bemfa_uid, topic.c_str(), bemfa_api::CLOUD_MQTT, name.c_str());
    web.send(200, "text/html", webui_shell("巴法云主题", String(ok ? "✓ 已创建到 MQTT 设备云" : "✗ 创建失败(看串口日志)") +
             "。<a href=/btopic>返回</a>"));
  });
  web.on("/btopic/delete", HTTP_POST, []() {
    bool ok = bemfa_api::delete_topic(cfg.bemfa_uid, web.arg("topic").c_str(), bemfa_api::CLOUD_MQTT);
    web.send(200, "text/html", webui_shell("巴法云主题", String(ok ? "✓ 已删除" : "✗ 删除失败") + "。<a href=/btopic>返回</a>"));
  });
  web.on("/btopic/delete_tcp", HTTP_POST, []() {
    bool ok = bemfa_api::delete_topic(cfg.bemfa_uid, web.arg("topic").c_str(), bemfa_api::CLOUD_TCP);
    web.send(200, "text/html", webui_shell("巴法云主题", String(ok ? "✓ TCP 云主题已删除" : "✗ 删除失败") + "。<a href=/btopic>返回</a>"));
  });
  web.on("/btopic/migrate", HTTP_GET, []() {
    String j1 = bemfa_api::all_topics(cfg.bemfa_uid, bemfa_api::CLOUD_TCP);
    int ok = 0, fail = 0;
    JsonDocument doc;
    if (deserializeJson(doc, j1) == DeserializationError::Ok) {
      for (JsonObject o : doc["data"]["data"].as<JsonArray>()) {
        const char *t = o["topic"] | "";
        const char *n = o["name"] | "";
        if (bemfa_api::create_topic(cfg.bemfa_uid, t, bemfa_api::CLOUD_MQTT, n)) ok++;
        else fail++;
        delay(200);
      }
    }
    web.send(200, "text/html", webui_shell("主题迁移", String("迁移完成:成功 ") + ok + " 个,失败 " + fail +
             " 个。<a href=/btopic>返回查看</a>"));
  });

  // ===== 智好生活场景(获取/执行/语音绑定)=====
  web.on("/scenes", HTTP_GET, []() {
    String html = page_head("智好生活场景(App 里配置的一键场景)");
    std::vector<zsscene::SceneInfo> list;
    String err;
    if (zsscene::fetch(list, err)) {
      html += String("<p>共 ") + list.size() + " 个场景。执行=App 内同款整组动作;"
               "绑主题后小爱说\"打开<主题名>\"即执行。</p>";
      for (auto &s : list) {
        html += String("<div class=card><b>") + s.name + "</b>" + (s.enabled ? "" : " (已禁用)") +
                " <form style=display:inline method=POST action=/scenes/run>" +
                "<input type=hidden name=rid value='" + s.rule_id + "'>" +
                "<input type=hidden name=name value='" + s.name + "'>" +
                "<input type=submit value='▶ 执行'></form> "
                "<form style=display:inline method=POST action=/scenes/bind>" +
                "<input type=hidden name=rid value='" + s.rule_id + "'>" +
                "<input type=hidden name=name value='" + s.name + "'>" +
                "绑主题: <input name=topic placeholder=主题名 size=14>" +
                "<label><input type=checkbox name=cloud value=1 checked>建到巴法云</label>" +
                "<input type=submit value=绑定></form></div>";
      }
    } else {
      html += String("<p>拉取失败: ") + err +
              "</p><p class=small>需要先完成第3步登录;若提示无会话或过期,重新登录即可。</p>";
    }
    html += "<p><a href=/setup/verify>返回验证</a> | <a href=/>向导总览</a></p>";
    web.send(200, "text/html", webui_shell("智好生活场景", html));
  });
  web.on("/scenes/run", HTTP_POST, []() {
    String rid = web.arg("rid"), name = web.arg("name");
    String err;
    bool ok = zsscene::run(rid, err);
    Serial.printf("[scene] web 执行 %s(%s): %s\n", name.c_str(), rid.c_str(), ok ? "OK" : err.c_str());
    web.send(200, "text/html", webui_shell("场景执行",
             String(ok ? "✓ 已执行「" : "✗ 执行失败「") + name + "」" + (ok ? ",观察灯光/窗帘动作。" : " " + err) +
             "。<a href=/scenes>返回</a>"));
  });
  web.on("/scenes/bind", HTTP_POST, []() {
    String rid = web.arg("rid"), name = web.arg("name"), topic = web.arg("topic");
    if (!topic.length()) {
      web.send(200, "text/html", webui_shell("场景绑定", "主题名不能为空。<a href=/scenes>返回</a>"));
      return;
    }
    bemfa::add_topic(topic.c_str(), rid.c_str(), "scene", "1");
    String msg = "✓ 本地绑定已生效(小爱说\"打开" + topic + "\"即执行「" + name + "」)";
    if (web.hasArg("cloud") && web.arg("cloud") == "1") {
      bool ok = bemfa_api::create_topic(cfg.bemfa_uid, topic.c_str(), bemfa_api::CLOUD_MQTT, name.c_str());
      msg += String(ok ? ";✓ 云端主题已创建" : ";✗ 云端创建失败(看串口)");
    }
    msg += "。<a href=/scenes>返回</a>";
    web.send(200, "text/html", webui_shell("场景绑定", msg));
  });

  // ===== 灯光扫描(墙面板回路发现)+ 主题绑定 + 控制验证 =====
  web.on("/scan", HTTP_GET, []() {
    String html = "<html><head><meta charset=utf-8>";
    if (scan_active) html += "<meta http-equiv=refresh content=5>";
    html += "<title>灯光扫描</title></head><body><h2>灯光扫描(目录采集)</h2>";
    if (scan_active) {
      html += "<p><b>采集中</b>——现在去按墙面板的每个键、开关每路灯;每 5 秒自动刷新。</p><table border=1 cellpadding=4>"
              "<tr><th>cid(nodeId)</th><th>dp</th><th>当前值</th></tr>";
      for (auto &h : scan_hits)
        html += "<tr><td>" + h.cid + "</td><td>" + h.dp + "</td><td>" + h.val + "</td></tr>";
      html += "</table><form method=POST action=/scan/start><input type=hidden name=dur value=0>"
              "<input type=submit value=停止></form>";
    } else {
      html += "<p>开始采集后:① 设备会发 sigQry 拉一次全量状态 ② 你按墙面板每个键/开关每路灯,"
              "回报会实时进表(墙面板回路 dp=灯回路地址)。场景键会以指纹匹配识别。</p>"
              "<form method=POST action=/scan/start>采集时长(秒): <input name=dur value=120>"
              "<input type=submit value=开始采集></form>";
      if (!cfg.gateway_dev_id[0]) {
        html += "<p><b>⚠️ 网关 devId 未配置</b>——这是扫描无数据的头号原因。"
                "请到 <a href=/setup/tuya>认证配置</a> 重新登录一次(会自动发现网关),"
                "或到 <a href=/advanced>高级配置</a> 手动填 gw_dev。</p>";
      }
      if (!tuya::connected) {
        html += "<p><b>⚠️ 涂鸦云未连接</b>——sigQry 发不出去。检查第4步认证或看 <a href=/log>运行日志</a>。</p>";
      }
      if (burst_hits.size()) {
        html += "<h3>★ 识别到的场景按钮(" + String(burst_hits.size()) + " 个)</h3>";
        for (auto &b : burst_hits) {
          html += String("<div class=card><b>") + b.scene_name + "</b> <span class=small>动作命中 " +
                  b.matched + "/" + b.total + " · " + b.detail + "</span>"
                  "<form style=display:inline method=POST action=/scan/bind>"
                  "<input type=hidden name=cid value='" + b.rule_id + "'>"
                  "<input type=hidden name=dp value=1>"
                  "<input type=hidden name=kind value=scene>"
                  "绑主题(小爱说\"打开<主题名>\"即执行): <input name=topic size=16>"
                  "<label><input type=checkbox name=cloud value=1 checked>建到巴法云</label>"
                  "<input type=submit value=绑定></form></div>";
        }
      }
      if (scan_hits.size()) {
        html += "<h3>上次采集结果(" + String(scan_hits.size()) + " 条)</h3><table border=1 cellpadding=4>"
                "<tr><th>cid</th><th>dp</th><th>值</th></tr>";
        for (auto &h : scan_hits)
          html += "<tr><td>" + h.cid + "</td><td>" + h.dp + "</td><td>" + h.val + "</td></tr>";
        html += "</table>";
      }
    }
    html += "<h3>绑定主题到回路</h3><form method=POST action=/scan/bind>"
            "主题名: <input name=topic><br>"
            "cid(nodeId): <input name=cid size=36><br>"
            "dp: <input name=dp size=4><br>"
            "类型: <select name=kind>"
                "<option value=light>灯(002)</option>"
                "<option value=curtain>窗帘(009)</option>"
                "<option value=switch>开关(006)</option></select><br>"
            "同时创建到巴法云 MQTT 云: <input type=checkbox name=cloud value=1 checked><br>"
            "<input type=submit value=绑定></form>"
            "<h3>绑定后验证(真控制)</h3><form method=POST action=/scan/verify>"
            "主题名: <input name=topic><br>"
            "动作: <select name=value><option value=true>开</option><option value=false>关</option></select>"
            "<input type=submit value=发送验证></form>"
            "<p><a href=/topics>本地绑定列表</a> | <a href=/btopic>巴法云主题管理</a> | <a href=/>返回配置页</a></p>";
    web.send(200, "text/html", webui_shell("灯光扫描", html));
  });
  web.on("/scan/start", HTTP_POST, []() {
    int dur = web.arg("dur").toInt();
    if (dur <= 0) { scan_active = false; web.send(200, "text/html", webui_shell("灯光扫描", "已停止。<a href=/scan>返回</a>")); return; }
    scan_hits.clear();
    burst.clear();
    burst_hits.clear();
    scan_active = true;
    scan_deadline = millis() + (unsigned long)dur * 1000UL;
    bool q = tuya::publish_query();
    zlog::add("扫描启动 %ds sigQry=%s gw=%s tuya=%s", dur, q ? "已发" : "未发",
              cfg.gateway_dev_id[0] ? "已配" : "缺失", tuya::connected ? "连" : "断");
    // 预载场景指纹(面板场景按钮识别用;失败不阻塞扫描)
    scene_cache.clear();
    String serr;
    scene_cache_ok = zsscene::fetch(scene_cache, serr);
    Serial.printf("[scan] 场景指纹预载 %s (%d 个)\n", scene_cache_ok ? "OK" : serr.c_str(),
                  (int)scene_cache.size());
    web.send(200, "text/html", webui_shell("灯光扫描", String("开始采集 ") + dur + " 秒(sigQry " + (q ? "已发" : "未发,涂鸦未连") +
             ";场景指纹 " + (scene_cache_ok ? String(scene_cache.size()) + " 个已载" : "未载:" + serr) + ")。<a href=/scan>实时查看</a>"));
  });
  web.on("/scan/bind", HTTP_POST, []() {
    String topic = web.arg("topic"), cid = web.arg("cid"), dp = web.arg("dp"), kind = web.arg("kind");
    if (!topic.length() || !cid.length() || !dp.length()) {
      web.send(200, "text/html", webui_shell("灯光扫描", "参数不全。<a href=/scan>返回</a>"));
      return;
    }
    bemfa::add_topic(topic.c_str(), cid.c_str(), kind.c_str(), dp.c_str());
    String msg = "✓ 本地绑定已生效(即时订阅)";
    if (web.hasArg("cloud") && web.arg("cloud") == "1") {
      bool ok = bemfa_api::create_topic(cfg.bemfa_uid, topic.c_str(), bemfa_api::CLOUD_MQTT, String(cid + " dp" + dp).c_str());
      msg += String(ok ? ";✓ 云端主题已创建" : ";✗ 云端创建失败(看串口)");
    }
    msg += String("。<a href=/scan/verify?topic=") + topic + ">去验证</a> | <a href=/scan>返回</a>";
    web.send(200, "text/html", webui_shell("绑定结果", msg));
  });
  web.on("/scan/verify", HTTP_GET, []() {
    web.send(200, "text/html", "请用 POST 提交。<a href=/scan>返回</a>");
  });
  web.on("/scan/verify", HTTP_POST, []() {
    String topic = web.arg("topic"), value = web.arg("value");
    String detail;
    bool sent = topic_send(topic, value, detail);
    web.send(200, "text/html", webui_shell("验证", String(sent ? "✓ 已按真实语音链路发送: " : "✗ ") + detail +
             "(观察灯光动作)。<a href=/scan>返回</a>"));
  });
  web.begin();
}

void loop() {
  ArduinoOTA.handle();
  web.handleClient();
  tuya::loop();
  bemfa::loop();
  ha::loop();

  // 扫描窗口到期自动停止
  if (scan_active && millis() > scan_deadline) {
    if (burst.size()) burst_close();
    scan_active = false;
    Serial.printf("[scan] 采集结束,共 %d 条\n", (int)scan_hits.size());
  }
  // 爆发窗口闭合(无新事件 2.5s)
  if (scan_active && burst.size() && millis() - burst.back().t > 2500) burst_close();

  // 状态轮询:每 8s 查一个模块(顺序低频,避免打崩网关协议栈)
  if (millis() - last_poll > 8000) {
    last_poll = millis();
    poll_once();
  }

  // WiFi 重连(⚠️ AP 配网模式下跳过:disconnect/reconnect 会扰动软 AP,手机连接被抖断)
  if (millis() - last_wifi_check > 30000) {
    last_wifi_check = millis();
    if (!ap_mode && WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect();
      WiFi.reconnect();
    }
  }
  delay(2);
}
