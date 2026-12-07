// main.inoから移したアラームのロジック。処理の内容は移す前と同じにしている
#include "alarm_core.h"

#include <ArduinoJson.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <algorithm>

namespace core {

const char *const WD_NAMES[7] = {"Sun", "Mon", "Tue", "Wed",
                                 "Thu", "Fri", "Sat"};
// 出力はMonからSunの順
static const int WD_ORDER[7] = {1, 2, 3, 4, 5, 6, 0};

// ArduinoのString(nullptr)と同じく、nullptrを空文字列として扱う
static std::string str(const char *s) { return s ? std::string(s) : std::string(); }

int wdayFromName(const char *s) {
  if (!s)
    return -1;
  for (int i = 0; i < 7; i++) {
    if (strcasecmp(s, WD_NAMES[i]) == 0)
      return i;
  }
  return -1;
}

time_t computeNextWakeup(const Alarm &a, time_t from) {
  if (!a.enabled || a.days == 0)
    return 0;

  struct tm base;
  localtime_r(&from, &base);

  for (int i = 0; i < 8; i++) {
    struct tm cand = base;
    cand.tm_mday += i;
    cand.tm_hour = a.hour;
    cand.tm_min = a.minute;
    cand.tm_sec = 0;
    cand.tm_isdst = -1;

    // ここで日付が正規化される
    time_t c = mktime(&cand);
    if (c == (time_t)-1)
      continue;

    struct tm norm;
    localtime_r(&c, &norm);
    if ((a.days & (1 << norm.tm_wday)) == 0)
      continue;

    // candidate + tolerance > now
    if (c + 1 > from) {
      return (c > from) ? c : from;
    }
  }
  return 0;
}

void AlarmCore::logf(const char *fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  port_.log(buf);
}

Alarm *AlarmCore::findAlarm(const std::string &id) {
  for (auto &a : alarms_) {
    if (a.id == id)
      return &a;
  }
  return nullptr;
}

void AlarmCore::rescheduleAll(time_t from) {
  for (auto &a : alarms_) {
    a.nextWakeup = computeNextWakeup(a, from);
  }
}

// ---------- 永続化。NVSに保存し、Rust版のalarms.jsonに相当する ----------
static void alarmToJson(const Alarm &a, JsonObject o) {
  o["id"] = a.id;
  char t[6];
  snprintf(t, sizeof(t), "%02u:%02u", a.hour, a.minute);
  o["time"] = t;
  JsonArray days = o["days_of_week"].to<JsonArray>();
  for (int i = 0; i < 7; i++) {
    int w = WD_ORDER[i];
    if (a.days & (1 << w))
      days.add(WD_NAMES[w]);
  }
  o["is_enabled"] = a.enabled;
  if (a.hasStopMethod) {
    o["stop_method_id"] = a.stopMethodId;
  } else {
    o["stop_method_id"] = nullptr;
  }
  o["is_nfc_enabled"] = a.isNfcEnabled;
  o["is_nfc_verified"] = a.isNfcVerified;
}

std::string AlarmCore::serializeState() const {
  JsonDocument doc;
  JsonArray arr = doc["alarms"].to<JsonArray>();
  for (const auto &a : alarms_)
    alarmToJson(a, arr.add<JsonObject>());
  // 鳴動中のアラームは鳴動開始時刻も保存する。再起動時の復元判定に使用する
  JsonArray ring = doc["ringing"].to<JsonArray>();
  for (const auto &a : alarms_) {
    if (!a.ringing)
      continue;
    JsonObject o = ring.add<JsonObject>();
    o["id"] = a.id;
    o["since"] = (int64_t)a.ringingSince;
  }

  std::string out;
  serializeJson(doc, out);
  return out;
}

void AlarmCore::persist() { port_.persist(serializeState()); }

void AlarmCore::loadState(const std::string &raw) {
  if (raw.empty())
    return;

  JsonDocument doc;
  if (deserializeJson(doc, raw)) {
    logf("[store] 保存データが壊れています。空で起動します");
    return;
  }

  JsonArrayConst arr = doc["alarms"].as<JsonArrayConst>();
  for (JsonObjectConst o : arr) {
    Alarm a;
    a.id = str(o["id"].as<const char *>());
    const char *t = o["time"] | "00:00";
    a.hour = atoi(t);
    a.minute = atoi(t + 3);
    for (JsonVariantConst d : o["days_of_week"].as<JsonArrayConst>()) {
      int w = wdayFromName(d.as<const char *>());
      if (w >= 0)
        a.days |= (1 << w);
    }
    a.enabled = o["is_enabled"] | true;
    if (!o["stop_method_id"].isNull()) {
      a.hasStopMethod = true;
      a.stopMethodId = str(o["stop_method_id"].as<const char *>());
    }
    alarms_.push_back(a);
  }

  // 終了時に鳴動中だったアラーム。ここではringingをtrueにしない。
  // NTP同期前は、時刻を過ぎたアラームかどうかを判定できないため、
  // 時刻が確定してからrestoreRinging()で判定する
  for (JsonObjectConst o : doc["ringing"].as<JsonArrayConst>()) {
    const char *id = o["id"];
    if (!id)
      continue;
    ringRestore_.push_back({std::string(id), (time_t)(o["since"] | (int64_t)0)});
  }
}

void AlarmCore::onTimeSynced(time_t now) {
  rescheduleAll(now);
  restoreRinging(now);
  scheduleReady_ = true;
}

/*
 * 再起動前に鳴動していたアラームの鳴動を復元する。時刻が確定してから一度だけ呼び出すこと。
 * Rust版のwith_ringer_and_storeはringing_idsを無条件にstart_ringingするが、
 * こちらは鳴動開始からRINGING_RESUME_GRACE_SEC以内のものだけを復元する。
 * 電源が切れている間に時刻を過ぎたアラームは、起動直後には鳴動せず、
 * computeNextWakeupで求めた次回の予定に回る。
 */
void AlarmCore::restoreRinging(time_t now) {
  for (const auto &r : ringRestore_) {
    Alarm *a = findAlarm(r.id);
    if (!a)
      continue;
    if (r.since <= 0 || now - r.since > RINGING_RESUME_GRACE_SEC) {
      logf("[boot] %s は時間が過ぎているため鳴動を復元しません", a->id.c_str());
      continue;
    }
    a->ringing = true;
    a->ringingSince = r.since;
    logf("[boot] %s の鳴動を再開します", a->id.c_str());
  }
  ringRestore_.clear();
  persist();
}

// ---------- MQTT ----------
void AlarmCore::publishAlarms() {
  std::vector<const Alarm *> sorted;
  for (const auto &a : alarms_)
    sorted.push_back(&a);
  std::sort(sorted.begin(), sorted.end(), [](const Alarm *x, const Alarm *y) {
    return (x->hour * 60 + x->minute) < (y->hour * 60 + y->minute);
  });

  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const Alarm *a : sorted)
    alarmToJson(*a, arr.add<JsonObject>());

  std::string out;
  serializeJson(doc, out);
  port_.publish(Topic::Alarms, out);
}

void AlarmCore::publishRingingStatus() {
  JsonDocument doc;
  JsonArray ids = doc["ringing_ids"].to<JsonArray>();
  for (const auto &a : alarms_) {
    if (a.ringing)
      ids.add(a.id);
  }
  doc["is_ringing"] = ids.size() > 0;

  std::string out;
  serializeJson(doc, out);
  port_.publish(Topic::Ringing, out);
}

void AlarmCore::publishStatus() { port_.publish(Topic::Status, "{\"online\":true}"); }

void AlarmCore::stopAllRinging(time_t now) {
  std::vector<std::string> stopped;
  for (auto &a : alarms_) {
    if (a.ringing) {
      a.ringing = false;
      // 停止時にNFC認証をリセットする
      a.isNfcVerified = false;
      a.ringingSince = 0;
      stopped.push_back(a.id);
    }
  }

  // 停止したアラームだけは現在時刻の2秒後を起点にし、1秒の猶予による即時の再発火を防ぐ。
  // 待機中だったアラームは、nowを起点に通常どおり再計算する。
  for (auto &a : alarms_) {
    bool wasRinging =
        std::find(stopped.begin(), stopped.end(), a.id) != stopped.end();
    a.nextWakeup = computeNextWakeup(a, wasRinging ? now + 2 : now);
  }
  persist();
}

// JSONからアラーム1件を作成する。addとeditで共通
static bool parseAlarmFields(JsonDocument &doc, Alarm &a) {
  const char *t = doc["time"];
  if (!t || strlen(t) < 4)
    return false;
  a.hour = atoi(t);
  a.minute = atoi(t + 3);
  if (a.hour > 23 || a.minute > 59)
    return false;

  a.days = 0;
  for (JsonVariantConst d : doc["days_of_week"].as<JsonArrayConst>()) {
    int w = wdayFromName(d.as<const char *>());
    if (w >= 0)
      a.days |= (1 << w);
  }
  a.enabled = doc["is_enabled"] | true;

  if (!doc["stop_method_id"].isNull()) {
    a.hasStopMethod = true;
    a.stopMethodId = str(doc["stop_method_id"].as<const char *>());
  } else {
    a.hasStopMethod = false;
    a.stopMethodId = "";
  }

  a.isNfcEnabled = doc["is_nfc_enabled"] | false;
  a.isNfcVerified = doc["is_nfc_verified"] | false;

  return true;
}

// 鳴動中のアラームに、NFCが必須で未認証のものが1つでも含まれているかを判定する。
// 最初に見つかった鳴動中のアラームだけを判定すると、NFCなしのアラームが先に
// 見つかった場合に、NFCが必須のアラームが認証なしで停止されてしまう
bool AlarmCore::nfcGateBlocking() const {
  for (const auto &a : alarms_) {
    if (a.ringing && a.isNfcEnabled && !a.isNfcVerified)
      return true;
  }
  return false;
}

void AlarmCore::handleCommand(const std::string &payload, time_t now,
                              uint32_t nowMs) {
  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    logf("[mqtt] 不正なペイロード: %s", payload.c_str());
    return;
  }
  const char *type = doc["type"];
  if (!type)
    return;

  if (strcmp(type, "add") == 0) {
    Alarm a;
    a.id = port_.newId();
    if (!parseAlarmFields(doc, a))
      return;

    a.nextWakeup = computeNextWakeup(a, now);
    alarms_.push_back(a);
    persist();
    logf("[cmd] added %s %02u:%02u %s", a.id.c_str(), a.hour, a.minute,
         a.isNfcEnabled ? "NFC" : "no NFC");

  } else if (strcmp(type, "edit") == 0) {
    const char *id = doc["id"];
    if (!id)
      return;
    Alarm a;
    a.id = std::string(id);
    if (!parseAlarmFields(doc, a))
      return;
    Alarm *old = findAlarm(a.id);
    if (old) {
      // 全項目を置き換え、項目ごとのマージはしない
      *old = a;
    } else {
      // Rust版と同じく、未知のidなら新規に作成する
      alarms_.push_back(a);
    }
    rescheduleAll(now);
    persist();
    logf("[cmd] edited %s %s", a.id.c_str(), a.isNfcEnabled ? "NFC" : "no NFC");

  } else if (strcmp(type, "delete") == 0) {
    const char *id = doc["id"];
    if (!id)
      return;
    std::string target(id);
    alarms_.erase(std::remove_if(alarms_.begin(), alarms_.end(),
                                 [&](const Alarm &a) { return a.id == target; }),
                  alarms_.end());
    rescheduleAll(now);
    persist();
    logf("[cmd] deleted %s", target.c_str());

  } else if (strcmp(type, "list") == 0) {
    publishAlarms();

  } else if (strcmp(type, "ringing_status") == 0) {
    publishRingingStatus();

  } else if (strcmp(type, "pause") == 0) {
    if (!anyRinging()) {
      logf("[cmd] pause failed: no ringing alarm found");
      return;
    }

    // 鳴動中のアラームのうち1つでもNFCが未認証なら、pauseを受け付けない
    if (nfcGateBlocking()) {
      logf("[cmd] pause failed: NFC認証が必要なアラームです");
      return;
    }

    uint32_t ms = doc["duration_ms"] | 0;
    // 上書きする。残り時間への加算はしない
    muteUntilMs_ = nowMs + ms;
    muteActive_ = ms > 0;
    logf("[cmd] paused %u ms", ms);

  } else if (strcmp(type, "verify_nfc") == 0) {
    Alarm *ringingAlarm = nullptr;
    for (auto &a : alarms_) {
      if (a.ringing) {
        ringingAlarm = &a;
        break;
      }
    }

    if (!ringingAlarm) {
      logf("[cmd] nfc_verify failed: no ringing alarm found");
      return;
    }

    ringingAlarm->isNfcVerified = true;
    persist();
    logf("[cmd] nfc_verify succeeded for %s", ringingAlarm->id.c_str());

  } else if (strcmp(type, "stop") == 0) {
    if (!anyRinging()) {
      logf("[cmd] stop failed: no ringing alarm found");
      stopAllRinging(now);
      return;
    }

    // pauseと同じく、鳴動中のアラームをすべて確認して判定する
    if (nfcGateBlocking()) {
      logf("[cmd] stop failed: NFC認証が必要なアラームです");
      return;
    }

    stopAllRinging(now);
    logf("[cmd] stopped all ringing alarms");

  } else if (strcmp(type, "status") == 0) {
    publishStatus();
  }
}

// ---------- 鳴動 ----------
void AlarmCore::checkSchedule(time_t now) {
  // NTP同期前に計算したnextWakeupは1970年を基準とした誤った値のため、
  // 同期後の再計算が完了するまでは発火しない
  if (!scheduleReady_)
    return;
  bool changed = false;

  for (auto &a : alarms_) {
    if (a.nextWakeup == 0 || now < a.nextWakeup)
      continue;
    if (!a.ringing) {
      a.ringing = true;
      a.ringingSince = a.nextWakeup;
      logf("[ring] %s %02u:%02u", a.id.c_str(), a.hour, a.minute);
    }
    // 発火後は2秒後を起点に次回を計算し、同じ日の再発火を防ぐ
    a.nextWakeup = computeNextWakeup(a, a.nextWakeup + 2);
    changed = true;
  }
  if (changed)
    persist();
}

bool AlarmCore::anyRinging() const {
  for (const auto &a : alarms_) {
    if (a.ringing)
      return true;
  }
  return false;
}

bool AlarmCore::isMuted(uint32_t nowMs) {
  if (!muteActive_)
    return false;
  if ((int32_t)(nowMs - muteUntilMs_) >= 0) {
    muteActive_ = false;
    return false;
  }
  return true;
}

uint32_t AlarmCore::ringBeepMs(uint32_t nowMs) {
  if (!anyRinging() || isMuted(nowMs))
    return 0;
  const Alarm *ringingAlarm = nullptr;
  for (const auto &a : alarms_) {
    if (a.ringing) {
      ringingAlarm = &a;
      break;
    }
  }
  publishRingingStatus();
  return ringingAlarm->isNfcVerified ? 250 : 450;
}

time_t AlarmCore::soonestWakeup() const {
  time_t soonest = 0;
  for (const auto &a : alarms_) {
    if (a.nextWakeup && (soonest == 0 || a.nextWakeup < soonest))
      soonest = a.nextWakeup;
  }
  return soonest;
}

} // namespace core
