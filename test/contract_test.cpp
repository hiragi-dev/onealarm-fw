// onealarm-appのcontract/edge-contract.jsonの共通テストケースを、alarm_core.cppに対して実行する。
// 同じケースをonealarm-appのcontract.test.tsが疑似機器のfake-edge.tsに対して実行する。
// 両方が通れば、疑似機器の電文と返事の有無が実機のロジックと一致している。
// 形式はonealarm-appのcontract/README.mdを参照する。
//
//   ./test/build/contract_test [edge-contract.jsonのパス]
//
// パスを省略すると、ビルド時のCONTRACT_JSONを使う。既定は../onealarm-app/contract/edge-contract.json
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <ArduinoJson.h>

#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "alarm_core.h"

using core::AlarmCore;
using core::Topic;

namespace {

class RecordingPort : public core::AlarmCorePort {
public:
  std::vector<std::pair<Topic, std::string>> published;
  int idSeq = 0;

  void publish(Topic topic, const std::string &payload) override {
    published.push_back({topic, payload});
  }
  void persist(const std::string &) override {}
  std::string newId() override { return "id-" + std::to_string(++idSeq); }
  void log(const std::string &) override {}
};

const char *topicName(Topic t) {
  switch (t) {
  case Topic::Alarms:
    return "alarms";
  case Topic::Status:
    return "status";
  case Topic::Ringing:
    return "ringing_status";
  }
  return "?";
}

using Vars = std::map<std::string, std::string>;

const std::regex VAR_RE(R"(^\$\{(\w+)\}$)");

// "${名前}"なら名前を返す。それ以外は空文字列
std::string varName(const char *s) {
  std::cmatch m;
  if (s && std::regex_match(s, m, VAR_RE))
    return m[1].str();
  return "";
}

std::string dump(JsonVariantConst v) {
  std::string out;
  serializeJson(v, out);
  return out;
}

// srcをdstに写し、覚えた"${名前}"を値に置き換える
void substitute(JsonVariantConst src, JsonVariant dst, const Vars &vars) {
  if (src.is<const char *>()) {
    std::string name = varName(src.as<const char *>());
    auto it = vars.find(name);
    dst.set(it != vars.end() ? it->second : std::string(src.as<const char *>()));
  } else if (src.is<JsonArrayConst>()) {
    JsonArray arr = dst.to<JsonArray>();
    for (JsonVariantConst e : src.as<JsonArrayConst>())
      substitute(e, arr.add<JsonVariant>(), vars);
  } else if (src.is<JsonObjectConst>()) {
    JsonObject obj = dst.to<JsonObject>();
    for (JsonPairConst kv : src.as<JsonObjectConst>())
      substitute(kv.value(), obj[std::string(kv.key().c_str())].to<JsonVariant>(), vars);
  } else {
    dst.set(src);
  }
}

// expectedとactualを比べ、違いがあればその場所を返す。一致すれば空文字列。
// まだ覚えていない"${名前}"は、actualの文字列を覚えて一致とみなす
std::string match(JsonVariantConst expected, JsonVariantConst actual, Vars &vars,
                  const std::string &at) {
  std::string mismatch = at + ": " + dump(expected) + " を期待したが " + dump(actual);

  if (expected.is<const char *>()) {
    std::string name = varName(expected.as<const char *>());
    if (!name.empty() && vars.find(name) == vars.end()) {
      if (!actual.is<const char *>())
        return mismatch;
      vars[name] = actual.as<const char *>();
      return "";
    }
    std::string want = name.empty() ? expected.as<const char *>() : vars[name];
    if (!actual.is<const char *>() || want != actual.as<const char *>())
      return at + ": \"" + want + "\" を期待したが " + dump(actual);
    return "";
  }

  if (expected.is<JsonArrayConst>()) {
    JsonArrayConst e = expected.as<JsonArrayConst>();
    if (!actual.is<JsonArrayConst>() || actual.as<JsonArrayConst>().size() != e.size())
      return mismatch;
    JsonArrayConst a = actual.as<JsonArrayConst>();
    for (size_t i = 0; i < e.size(); i++) {
      std::string err = match(e[i], a[i], vars, at + "[" + std::to_string(i) + "]");
      if (!err.empty())
        return err;
    }
    return "";
  }

  if (expected.is<JsonObjectConst>()) {
    if (!actual.is<JsonObjectConst>())
      return mismatch;
    JsonObjectConst e = expected.as<JsonObjectConst>();
    JsonObjectConst a = actual.as<JsonObjectConst>();
    for (JsonPairConst kv : a) {
      if (e[kv.key()].isUnbound())
        return at + ": 余分な項目 " + kv.key().c_str();
    }
    for (JsonPairConst kv : e) {
      std::string key = kv.key().c_str();
      if (a[key].isUnbound())
        return at + "." + key + ": 項目がない";
      std::string err = match(kv.value(), a[key], vars, at + "." + key);
      if (!err.empty())
        return err;
    }
    return "";
  }

  if (expected.isNull())
    return actual.isNull() ? "" : mismatch;
  if (expected.is<bool>())
    return actual.is<bool>() && actual.as<bool>() == expected.as<bool>() ? "" : mismatch;
  if (expected.is<double>())
    return actual.is<double>() && actual.as<double>() == expected.as<double>() ? "" : mismatch;
  return mismatch;
}

// JSTの2026-12-07(月)06:00。contract/README.mdの開始時刻
time_t startTime() {
  struct tm t = {};
  t.tm_year = 2026 - 1900;
  t.tm_mon = 11;
  t.tm_mday = 7;
  t.tm_hour = 6;
  t.tm_isdst = -1;
  return mktime(&t);
}

// 1件のケースを実行する。失敗したら理由を返す
std::string runCase(JsonObjectConst c) {
  RecordingPort port;
  AlarmCore core(port);
  time_t now = startTime();
  uint32_t nowMs = 1000;

  // 開始時の状態を保存データの形で読み込む。鳴動中のアラームは鳴動開始を現在時刻とし、
  // 時刻同期のときに復元させる
  JsonDocument state;
  state["alarms"].set(c["given"]["alarms"]);
  if (state["alarms"].isNull())
    state["alarms"].to<JsonArray>();
  JsonArray ringing = state["ringing"].to<JsonArray>();
  for (JsonVariantConst id : c["given"]["ringing_ids"].as<JsonArrayConst>()) {
    JsonObject r = ringing.add<JsonObject>();
    r["id"] = id.as<std::string>();
    r["since"] = (int64_t)now;
  }
  std::string raw;
  serializeJson(state, raw);
  core.loadState(raw);
  core.onTimeSynced(now);
  port.published.clear();

  Vars vars;
  int i = 0;
  for (JsonObjectConst step : c["steps"].as<JsonArrayConst>()) {
    std::string at = "steps[" + std::to_string(i++) + "]";
    if (!step["wait_ms"].isNull()) {
      uint32_t ms = step["wait_ms"].as<uint32_t>();
      nowMs += ms;
      now += ms / 1000;
      continue;
    }

    std::string payload;
    if (!step["send_raw"].isNull()) {
      payload = step["send_raw"].as<std::string>();
    } else {
      JsonDocument send;
      substitute(step["send"], send.to<JsonVariant>(), vars);
      serializeJson(send, payload);
    }
    core.handleCommand(payload, now, nowMs);

    JsonDocument received;
    JsonArray list = received.to<JsonArray>();
    for (const auto &p : port.published) {
      JsonObject o = list.add<JsonObject>();
      o["topic"] = topicName(p.first);
      JsonDocument body;
      if (deserializeJson(body, p.second))
        return at + ": 機器の電文がJSONではない: " + p.second;
      o["payload"].set(body.as<JsonVariantConst>());
    }
    port.published.clear();

    std::string err = match(step["expect"], received.as<JsonVariantConst>(), vars, at);
    if (!err.empty())
      return err + "\n    送信: " + payload + "\n    受信: " + dump(received.as<JsonVariantConst>());
  }
  return "";
}

std::string readFile(const char *path) {
  std::ifstream f(path);
  if (!f)
    return "";
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

} // namespace

int main(int argc, char **argv) {
  // 実機のconfigTzTimeと同じタイムゾーンで計算する
  setenv("TZ", "JST-9", 1);
  tzset();

  const char *path = argc >= 2 ? argv[1] : CONTRACT_JSON;
  std::string text = readFile(path);
  if (text.empty()) {
    printf("共通テストケースを読み込めない: %s\n", path);
    return 2;
  }
  JsonDocument doc;
  if (DeserializationError e = deserializeJson(doc, text)) {
    printf("共通テストケースのJSONが不正: %s\n", e.c_str());
    return 2;
  }

  int total = 0, failed = 0;
  for (JsonObjectConst c : doc["cases"].as<JsonArrayConst>()) {
    total++;
    std::string err = runCase(c);
    printf("%s %s\n", err.empty() ? "ok  " : "FAIL", c["name"].as<const char *>());
    if (!err.empty()) {
      failed++;
      printf("  %s\n", err.c_str());
    }
  }
  printf("\n%s\n%d件中%d件が失敗\n", path, total, failed);
  return failed == 0 && total > 0 ? 0 : 1;
}
