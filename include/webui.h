#pragma once
#include <Arduino.h>

// ============================================================
// WebUI 内嵌资源(PROGROM,离线可用):暗色主题样式 + 页面外壳
// ============================================================
static const char WEBUI_CSS[] PROGMEM = R"CSS(
:root{--bg:#0f172a;--card:#1e293b;--line:#334155;--txt:#e2e8f0;--dim:#94a3b8;--ac:#38bdf8;--ok:#22c55e;--warn:#f59e0b;--err:#ef4444}
*{box-sizing:border-box}
body{background:var(--bg);color:var(--txt);font:15px/1.6 system-ui,-apple-system,"Segoe UI",Roboto,"PingFang SC","Microsoft YaHei",sans-serif;margin:0 auto;padding:0 14px 46px;max-width:780px}
h2{font-size:21px;margin:18px 0 6px}
h3{font-size:15px;color:var(--ac);margin:18px 0 8px;border-bottom:1px solid var(--line);padding-bottom:4px}
p{margin:8px 0}
a{color:var(--ac);text-decoration:none}a:hover{text-decoration:underline}
.card{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:14px 16px;margin:12px 0}
.pill{display:inline-block;padding:2px 10px;border-radius:99px;font-size:12px;font-weight:600}
.ok{background:#14321f;color:var(--ok);border:1px solid #14532d}
.err{background:#3a1420;color:var(--err);border:1px solid #7f1d1d}
.dim{background:#1a2233;color:var(--dim);border:1px solid var(--line)}
.step{display:flex;align-items:center;gap:12px;background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px 16px;margin:10px 0}
.step .num{width:34px;height:34px;border-radius:50%;display:flex;align-items:center;justify-content:center;font-weight:700;flex-shrink:0}
.step.done{border-color:#14532d}
.step.done .num{background:var(--ok);color:#04210f}
.step.todo .num{background:var(--ac);color:#04121f}
.step.lock{opacity:.55}
.step.lock .num{background:var(--line);color:var(--dim)}
.step.lock a{color:var(--dim);pointer-events:none}
.step a{font-weight:700;font-size:16px}
.step .det{color:var(--dim);font-size:13px}
input,select{background:#0b1220;color:var(--txt);border:1px solid var(--line);border-radius:8px;padding:8px 10px;font-size:14px;margin:4px 0;width:100%;max-width:520px}
input[type=submit],button{background:var(--ac);color:#04121f;border:none;border-radius:8px;padding:9px 18px;font-weight:700;cursor:pointer;margin-top:8px;width:auto}
input[type=submit]:hover,button:hover{filter:brightness(1.12)}
input[type=checkbox]{width:auto}
input[type=hidden]{display:none}
table{border-collapse:collapse;width:100%;margin:8px 0;font-size:14px}
th{color:var(--dim);text-align:left;font-weight:600}
th,td{border-bottom:1px solid var(--line);padding:6px 8px;word-break:break-all}
code{background:#0b1220;padding:2px 6px;border-radius:6px;color:var(--ac)}
.nav{display:flex;flex-wrap:wrap;gap:10px;margin:14px 0}
.nav a{background:var(--card);border:1px solid var(--line);border-radius:10px;padding:8px 12px;font-size:13px}
.nav a:hover{border-color:var(--ac)}
.small{color:var(--dim);font-size:12px}
#toast{position:fixed;bottom:16px;left:50%;transform:translateX(-50%);background:var(--ac);color:#04121f;padding:10px 20px;border-radius:10px;font-weight:700;display:none;z-index:9}
.inline{display:inline}
)CSS";

// 页面外壳:统一 <!DOCTYPE> + 样式注入
inline String webui_shell(const char *title, const String &body) {
  return String("<!DOCTYPE html><html><head><meta charset=utf-8>"
                "<meta name=viewport content='width=device-width,initial-scale=1'>"
                "<title>") + title + " · 全屋桥</title><style>" + WEBUI_CSS +
         "</style></head><body>" + body + "</body></html>";
}

// 状态徽章
inline String pill_ok(const String &text)  { return String("<span class='pill ok'>✓ ") + text + "</span>"; }
inline String pill_err(const String &text) { return String("<span class='pill err'>✗ ") + text + "</span>"; }
inline String pill_dim(const String &text) { return String("<span class='pill dim'>") + text + "</span>"; }
