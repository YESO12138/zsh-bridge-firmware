#include "zdevtab.h"
#include <Preferences.h>
#include <ArduinoJson.h>

namespace zdevtab {

std::vector<Entry> subs;

void load() {
  subs.clear();
  Preferences p;
  p.begin("zshbridge", true);
  String json = p.getString("zdev_tab", "[]");
  p.end();
  JsonDocument doc;
  if (deserializeJson(doc, json) != DeserializationError::Ok) return;
  for (JsonObject o : doc.as<JsonArray>()) {
    Entry e;
    strlcpy(e.dev_id, o["d"] | "", sizeof(e.dev_id));
    strlcpy(e.local_key, o["k"] | "", sizeof(e.local_key));
    strlcpy(e.name, o["n"] | "", sizeof(e.name));
    if (e.dev_id[0]) subs.push_back(e);
  }
}

void save() {
  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (auto &e : subs) {
    JsonObject o = arr.add<JsonObject>();
    o["d"] = e.dev_id;
    o["k"] = e.local_key;
    o["n"] = e.name;
  }
  String out;
  serializeJson(doc, out);
  Preferences p;
  p.begin("zshbridge", false);
  p.putString("zdev_tab", out);
  p.end();
}

void clear() {
  subs.clear();
  Preferences p;
  p.begin("zshbridge", false);
  p.remove("zdev_tab");
  p.end();
}

String dump() {
  String out;
  for (auto &e : subs)
    out += String(e.name) + " = " + e.dev_id + "\n";
  return out;
}

}  // namespace zdevtab
