#include "zlog.h"
#include <stdarg.h>

namespace zlog {

static const uint8_t CAP = 40;
static char buf[40][128];
static uint32_t ts[40];
static uint8_t head = 0;    // 下一个写入位
static uint8_t count = 0;

void add(const char *fmt, ...) {
  char tmp[120];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(tmp, sizeof(tmp), fmt, ap);
  va_end(ap);
  uint8_t idx = head;
  snprintf(buf[idx], sizeof(buf[idx]), "[%lus] %s",
           (unsigned long)(millis() / 1000), tmp);
  ts[idx] = millis();
  head = (head + 1) % CAP;
  if (count < CAP) count++;
}

String dump() {
  String out;
  for (uint8_t i = 0; i < count; i++) {
    uint8_t idx = (head + CAP - count + i) % CAP;  // 旧→新
    out += buf[idx];
    out += '\n';
  }
  return out;
}

void clear() { head = 0; count = 0; }

}  // namespace zlog
