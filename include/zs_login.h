#pragma once
#include <Arduino.h>
#include "config.h"

// ============================================================
// 智好生活云端登录链(6.0.0 完整加密协议,2026-12-03 全链实测通过)
// 签名   = HMAC-SHA256(KEY183, 排序白名单"k=v||k=v"; postData→swap32(md5hex))
// 登录   = mobile.token.get(v1) → mobile.passwd.login(v3, ifencrypt=0, passwd=md5hex)
// MQTT用户名 = partnerIdentity_v1_APP_KEY_CH_KEY_mb_{sid}{md5(md5hex(APP_KEY)+ecode)[-16:]}
// MQTT密码   = MD5( MD5(KEY183).hex + ecode ).hex[8:24]
// (SdkMqttCertificationInfo.java dqqbdqb 实锤 + CONNECT 抓包逐字节验证)
// ============================================================
namespace zslogin {

struct LoginResult {
  bool ok;
  String msg;              // 人读结果(含错误)
  String sid;              // 会话 id(MQTT 用户名 mb 段)
  String accessToken;      // 登录响应令牌(当前响应无此字段,留空)
  String ecode;            // MQTT 凭据派生输入
  String partner;          // partnerIdentity(p+数字,MQTT 用户名前缀)
  String ownerId;          // uid(ay 串,备用)
  String mqtt_user;        // 组装好的 MQTT 用户名
  String mqtt_pass;        // 组装好的 MQTT 密码
};

// 完整登录链:预检 → 登录 → 派生 MQTT 凭据;成功后填充 cfg 涂鸦字段并保存
LoginResult login_and_configure(const String &country_code, const String &mobile,
                                const String &password, BridgeConfig &cfg);

// 通用加密 API 调用(登录后可用):签名/加密/解密全内部处理
// with_sid=true 带会话(sid 参数 + ecode 密钥解响应);失败返回空串,err 带原因
// 成功返回内层信封 JSON({"success":true,"result":...})
String api_call(const String &a_method, const String &v, const String &post_json,
                bool with_sid, String &err);

// 单独测试签名(自检)
String sign_params(const std::vector<std::pair<String, String>> &params);

}  // namespace zslogin
