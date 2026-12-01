#pragma once
#include <Arduino.h>
#include "config.h"

// ============================================================
// 智好生活云端登录链(native 算法还原版,2026-12-01)
// 签名   = HMAC-SHA256(KEY183, 排序白名单"k=v||k=v")
// 登录   = password.check.token.create → mobile.passwd.login
// MQTT密码 = MD5( MD5(KEY183).hex[:32] + ecode ).hex[8:24]
// ============================================================
namespace zslogin {

struct LoginResult {
  bool ok;
  String msg;              // 人读结果(含错误)
  String sid;              // 会话 id(后续 API 用)
  String accessToken;      // ay 令牌(MQTT 用户名段)
  String ecode;            // MQTT 密码派生输入
  String ownerId;          // p{ownerId} 前缀
  String mqtt_user;        // 组装好的 MQTT 用户名
  String mqtt_pass;        // 组装好的 MQTT 密码
};

// 完整登录链:预检 → 登录 → 派生 MQTT 凭据;成功后填充 cfg 涂鸦字段并保存
LoginResult login_and_configure(const String &country_code, const String &mobile,
                                const String &password, BridgeConfig &cfg);

// 单独测试签名(自检)
String sign_params(const std::vector<std::pair<String, String>> &params);

}  // namespace zslogin
