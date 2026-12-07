// alarm_core.cppのテスト。2026-12-07時点の動作を書き起こしたもの。
// 「現状の動作」と書いたケースは、望ましい動作かどうかを決めていない。変更する場合はテストも合わせて直す
#include <stdlib.h>
#include <time.h>

#include <string>
#include <utility>
#include <vector>

#include "alarm_core.h"
#include "check.h"

using core::Alarm;
using core::AlarmCore;
using core::Topic;

namespace {

// 下の時刻の定数はmain()より前に計算されるため、それより先にタイムゾーンを設定する
const bool TZ_READY = [] {
  setenv("TZ", "JST-9", 1);
  tzset();
  return true;
}();

// 送信、保存、ログを記録する。IDはid-1、id-2の順に払い出す
class RecordingPort : public core::AlarmCorePort {
public:
  std::vector<std::pair<Topic, std::string>> published;
  std::vector<std::string> persisted;
  std::vector<std::string> logs;
  int idSeq = 0;

  void publish(Topic topic, const std::string &payload) override {
    published.push_back({topic, payload});
  }
  void persist(const std::string &state) override { persisted.push_back(state); }
  std::string newId() override { return "id-" + std::to_string(++idSeq); }
  void log(const std::string &line) override { logs.push_back(line); }

  std::string lastPayload(Topic topic) const {
    for (auto it = published.rbegin(); it != published.rend(); ++it) {
      if (it->first == topic)
        return it->second;
    }
    return "";
  }
  void clear() {
    published.clear();
    persisted.clear();
  }
};

// JSTの日時をtime_tにする。main.cppでTZをJST-9に設定している
time_t jst(int y, int mon, int d, int h, int mi, int s = 0) {
  struct tm t = {};
  t.tm_year = y - 1900;
  t.tm_mon = mon - 1;
  t.tm_mday = d;
  t.tm_hour = h;
  t.tm_min = mi;
  t.tm_sec = s;
  t.tm_isdst = -1;
  return mktime(&t);
}

// 2026-12-07は月曜
const time_t MON_0600 = jst(2026, 12, 7, 6, 0);
const time_t MON_0700 = jst(2026, 12, 7, 7, 0);

Alarm alarmAt(int hour, int minute, uint8_t days) {
  Alarm a;
  a.hour = hour;
  a.minute = minute;
  a.days = days;
  return a;
}

const uint8_t MON = 1 << 1;
const uint8_t TUE = 1 << 2;
const uint8_t SAT = 1 << 6;
const uint8_t EVERYDAY = 0x7F;

const char *ADD_0700_MON =
    R"({"type":"add","time":"07:00","days_of_week":["Mon"],"is_enabled":true,"stop_method_id":"sm-1","is_nfc_enabled":false})";

// 06:00に07:00のアラームを登録し、時刻同期を済ませた状態を作る
struct Fixture {
  RecordingPort port;
  AlarmCore core{port};
  Fixture() {
    core.onTimeSynced(MON_0600);
    core.handleCommand(ADD_0700_MON, MON_0600, 0);
    port.clear();
  }
  void ringAt0700() {
    core.checkSchedule(MON_0700);
    port.clear();
  }
};

} // namespace

// ---------- 次回の発火時刻 ----------

TEST_CASE("無効なアラームは発火しない") {
  Alarm a = alarmAt(7, 0, EVERYDAY);
  a.enabled = false;
  CHECK_EQ(core::computeNextWakeup(a, MON_0600), (time_t)0);
}

TEST_CASE("曜日が空のアラームは発火しない") {
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, 0), MON_0600), (time_t)0);
}

TEST_CASE("同じ日のこれからの時刻なら当日に発火する") {
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, MON), MON_0600), MON_0700);
}

TEST_CASE("当日の時刻を過ぎていれば次の該当曜日に発火する") {
  time_t mon0800 = jst(2026, 12, 7, 8, 0);
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, MON | TUE), mon0800),
           jst(2026, 12, 8, 7, 0));
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, SAT), mon0800),
           jst(2026, 12, 12, 7, 0));
}

TEST_CASE("毎週1回のアラームは当日を過ぎると7日後になる") {
  time_t mon0800 = jst(2026, 12, 7, 8, 0);
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, MON), mon0800),
           jst(2026, 12, 14, 7, 0));
}

TEST_CASE("予定時刻ちょうどと1秒の猶予の扱い") {
  Alarm a = alarmAt(7, 0, MON);
  CHECK_EQ(core::computeNextWakeup(a, MON_0700), MON_0700);
  // 1秒過ぎると当日分は対象外になる
  CHECK_EQ(core::computeNextWakeup(a, MON_0700 + 1), jst(2026, 12, 14, 7, 0));
}

TEST_CASE("月と年をまたいで計算する") {
  // 2026-12-31は木曜。次の土曜は2027-01-02
  time_t thu = jst(2026, 12, 31, 23, 59);
  CHECK_EQ(core::computeNextWakeup(alarmAt(7, 0, SAT), thu),
           jst(2027, 1, 2, 7, 0));
}

// ---------- 時刻同期と発火 ----------

TEST_CASE("時刻同期の前は予定時刻を過ぎても発火しない") {
  RecordingPort port;
  AlarmCore core(port);
  core.handleCommand(ADD_0700_MON, MON_0600, 0);
  core.checkSchedule(MON_0700);
  CHECK(!core.anyRinging());
  CHECK(!core.scheduleReady());
}

TEST_CASE("予定時刻に鳴動し、鳴動開始時刻と次回の予定を保存する") {
  Fixture f;
  f.core.checkSchedule(MON_0700 - 1);
  CHECK(!f.core.anyRinging());

  f.core.checkSchedule(MON_0700);
  CHECK(f.core.anyRinging());
  const Alarm &a = f.core.alarms()[0];
  CHECK_EQ(a.ringingSince, MON_0700);
  CHECK_EQ(a.nextWakeup, jst(2026, 12, 14, 7, 0));
  CHECK_EQ(f.port.persisted.size(), (size_t)1);
}

TEST_CASE("鳴動した同じ時刻には再び発火しない") {
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(R"({"type":"stop"})", MON_0700 + 5, 0);
  f.core.checkSchedule(MON_0700 + 60);
  CHECK(!f.core.anyRinging());
}

TEST_CASE("予定時刻にloopが止まっていても、後から発火する") {
  Fixture f;
  f.core.checkSchedule(MON_0700 + 30);
  CHECK(f.core.anyRinging());
  CHECK_EQ(f.core.alarms()[0].ringingSince, MON_0700);
}

TEST_CASE("直近の予定は最も早い発火時刻") {
  Fixture f;
  f.core.handleCommand(
      R"({"type":"add","time":"06:30","days_of_week":["Mon"],"is_enabled":true,"stop_method_id":null})",
      MON_0600, 0);
  CHECK_EQ(f.core.soonestWakeup(), jst(2026, 12, 7, 6, 30));
}

// ---------- コマンド ----------

TEST_CASE("addは新しいIDで登録して保存し、何も送信しない") {
  RecordingPort port;
  AlarmCore core(port);
  core.onTimeSynced(MON_0600);
  port.clear();
  core.handleCommand(ADD_0700_MON, MON_0600, 0);

  CHECK_EQ(core.alarms().size(), (size_t)1);
  const Alarm &a = core.alarms()[0];
  CHECK_EQ(a.id, std::string("id-1"));
  CHECK_EQ((int)a.hour, 7);
  CHECK_EQ((int)a.days, (int)MON);
  CHECK_EQ(a.stopMethodId, std::string("sm-1"));
  CHECK_EQ(a.nextWakeup, MON_0700);
  CHECK_EQ(port.persisted.size(), (size_t)1);
  CHECK_EQ(port.published.size(), (size_t)0);
}

TEST_CASE("addで範囲外や欠けた時刻は登録しない") {
  RecordingPort port;
  AlarmCore core(port);
  core.handleCommand(R"({"type":"add","time":"24:00","days_of_week":["Mon"]})", MON_0600, 0);
  core.handleCommand(R"({"type":"add","time":"07:60","days_of_week":["Mon"]})", MON_0600, 0);
  core.handleCommand(R"({"type":"add","days_of_week":["Mon"]})", MON_0600, 0);
  core.handleCommand(R"({"type":"add","time":"7:0","days_of_week":["Mon"]})", MON_0600, 0);
  CHECK_EQ(core.alarms().size(), (size_t)0);
  CHECK_EQ(port.persisted.size(), (size_t)0);
}

TEST_CASE("is_enabledが欠けていれば有効、知らない曜日名は無視する") {
  RecordingPort port;
  AlarmCore core(port);
  core.handleCommand(R"({"type":"add","time":"07:00","days_of_week":["mon","Xyz"]})", MON_0600, 0);
  CHECK(core.alarms()[0].enabled);
  CHECK_EQ((int)core.alarms()[0].days, (int)MON);
  CHECK(!core.alarms()[0].hasStopMethod);
}

TEST_CASE("listは時刻の順に全件を送信する") {
  Fixture f;
  f.core.handleCommand(
      R"({"type":"add","time":"06:30","days_of_week":["Sun","Mon"],"is_enabled":false,"stop_method_id":null})",
      MON_0600, 0);
  f.port.clear();
  f.core.handleCommand(R"({"type":"list"})", MON_0600, 0);

  CHECK_EQ(f.port.published.size(), (size_t)1);
  CHECK(f.port.published[0].first == Topic::Alarms);
  CHECK_EQ(f.port.published[0].second,
           std::string(
               R"([{"id":"id-2","time":"06:30","days_of_week":["Mon","Sun"],"is_enabled":false,"stop_method_id":null,"is_nfc_enabled":false,"is_nfc_verified":false},)"
               R"({"id":"id-1","time":"07:00","days_of_week":["Mon"],"is_enabled":true,"stop_method_id":"sm-1","is_nfc_enabled":false,"is_nfc_verified":false}])"));
}

TEST_CASE("statusは固定の文字列を送信する") {
  RecordingPort port;
  AlarmCore core(port);
  core.handleCommand(R"({"type":"status"})", MON_0600, 0);
  CHECK(port.published[0].first == Topic::Status);
  CHECK_EQ(port.published[0].second, std::string(R"({"online":true})"));
}

TEST_CASE("ringing_statusは鳴動中のIDを送信する") {
  Fixture f;
  f.core.handleCommand(R"({"type":"ringing_status"})", MON_0600, 0);
  CHECK_EQ(f.port.lastPayload(Topic::Ringing),
           std::string(R"({"ringing_ids":[],"is_ringing":false})"));

  f.ringAt0700();
  f.core.handleCommand(R"({"type":"ringing_status"})", MON_0700, 0);
  CHECK_EQ(f.port.lastPayload(Topic::Ringing),
           std::string(R"({"ringing_ids":["id-1"],"is_ringing":true})"));
}

TEST_CASE("editは全項目を置き換え、次回の予定を計算し直す") {
  Fixture f;
  f.core.handleCommand(
      R"({"type":"edit","id":"id-1","time":"08:00","days_of_week":["Tue"],"is_enabled":true,"stop_method_id":null})",
      MON_0600, 0);
  CHECK_EQ(f.core.alarms().size(), (size_t)1);
  const Alarm &a = f.core.alarms()[0];
  CHECK_EQ((int)a.hour, 8);
  CHECK(!a.hasStopMethod);
  CHECK_EQ(a.nextWakeup, jst(2026, 12, 8, 8, 0));
  CHECK_EQ(f.port.persisted.size(), (size_t)1);
}

TEST_CASE("editで未知のIDを受けると、そのIDで新規に作成する") {
  Fixture f;
  f.core.handleCommand(
      R"({"type":"edit","id":"unknown","time":"08:00","days_of_week":["Mon"]})",
      MON_0600, 0);
  CHECK_EQ(f.core.alarms().size(), (size_t)2);
  CHECK_EQ(f.core.alarms()[1].id, std::string("unknown"));
}

TEST_CASE("deleteは該当のIDだけを削除し、未知のIDでは何も削除しない") {
  Fixture f;
  f.core.handleCommand(R"({"type":"delete","id":"unknown"})", MON_0600, 0);
  CHECK_EQ(f.core.alarms().size(), (size_t)1);
  f.core.handleCommand(R"({"type":"delete","id":"id-1"})", MON_0600, 0);
  CHECK_EQ(f.core.alarms().size(), (size_t)0);
}

TEST_CASE("壊れたJSON、typeのないJSON、知らないコマンドは無視する") {
  Fixture f;
  f.core.handleCommand("{not json", MON_0600, 0);
  f.core.handleCommand(R"({"time":"07:00"})", MON_0600, 0);
  f.core.handleCommand(R"({"type":"reboot"})", MON_0600, 0);
  CHECK_EQ(f.port.published.size(), (size_t)0);
  CHECK_EQ(f.port.persisted.size(), (size_t)0);
  CHECK_EQ(f.core.alarms().size(), (size_t)1);
}

// ---------- 停止と一時停止 ----------

TEST_CASE("stopで鳴動が止まり、次回の予定は翌週になる") {
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(R"({"type":"stop"})", MON_0700 + 10, 0);
  CHECK(!f.core.anyRinging());
  CHECK_EQ(f.core.alarms()[0].ringingSince, (time_t)0);
  CHECK_EQ(f.core.alarms()[0].nextWakeup, jst(2026, 12, 14, 7, 0));
  CHECK_EQ(f.port.persisted.size(), (size_t)1);
  // stopには応答しない
  CHECK_EQ(f.port.published.size(), (size_t)0);
}

TEST_CASE("現状の動作: 鳴動していないときのstopも、予定を計算し直して保存する") {
  // known-issues.mdの2
  Fixture f;
  f.core.handleCommand(R"({"type":"stop"})", MON_0600, 0);
  CHECK_EQ(f.port.persisted.size(), (size_t)1);
  CHECK_EQ(f.core.alarms()[0].nextWakeup, MON_0700);
}

TEST_CASE("pauseの間はビープ音を鳴らさず、鳴動状態も送信しない") {
  Fixture f;
  f.ringAt0700();
  CHECK_EQ(f.core.ringBeepMs(1000), (uint32_t)450);
  CHECK(f.port.published.size() == 1 && f.port.published[0].first == Topic::Ringing);

  f.port.clear();
  f.core.handleCommand(R"({"type":"pause","duration_ms":5000})", MON_0700, 1000);
  // pauseには応答しない
  CHECK_EQ(f.port.published.size(), (size_t)0);
  CHECK(f.core.isMuted(5999));
  CHECK_EQ(f.core.ringBeepMs(5999), (uint32_t)0);
  CHECK_EQ(f.port.published.size(), (size_t)0);
  // 期限が来たら鳴動に戻る
  CHECK_EQ(f.core.ringBeepMs(6000), (uint32_t)450);
  CHECK(!f.core.isMuted(6000));
  // pauseは鳴動状態を変えない
  CHECK(f.core.anyRinging());
}

TEST_CASE("pauseは上書きし、0を送ると一時停止をやめる") {
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(R"({"type":"pause","duration_ms":60000})", MON_0700, 0);
  f.core.handleCommand(R"({"type":"pause","duration_ms":1000})", MON_0700, 500);
  CHECK(!f.core.isMuted(1500));

  f.core.handleCommand(R"({"type":"pause","duration_ms":60000})", MON_0700, 2000);
  f.core.handleCommand(R"({"type":"pause","duration_ms":0})", MON_0700, 2500);
  CHECK(!f.core.isMuted(2500));
}

TEST_CASE("鳴動していないときのpauseは無視する") {
  Fixture f;
  f.core.handleCommand(R"({"type":"pause","duration_ms":5000})", MON_0600, 0);
  CHECK(!f.core.isMuted(1));
}

TEST_CASE("millisが一周しても一時停止の期限を判定できる") {
  Fixture f;
  f.ringAt0700();
  uint32_t nearWrap = 0xFFFFFF00u;
  f.core.handleCommand(R"({"type":"pause","duration_ms":1000})", MON_0700, nearWrap);
  CHECK(f.core.isMuted(nearWrap + 500));
  CHECK(!f.core.isMuted(nearWrap + 1000));
}

TEST_CASE("NFCが必須で未認証の鳴動中は、stopとpauseを受け付けない") {
  RecordingPort port;
  AlarmCore core(port);
  core.onTimeSynced(MON_0600);
  core.handleCommand(
      R"({"type":"add","time":"07:00","days_of_week":["Mon"],"is_nfc_enabled":true})",
      MON_0600, 0);
  core.checkSchedule(MON_0700);

  core.handleCommand(R"({"type":"pause","duration_ms":5000})", MON_0700, 0);
  CHECK(!core.isMuted(1));
  core.handleCommand(R"({"type":"stop"})", MON_0700, 0);
  CHECK(core.anyRinging());

  core.handleCommand(R"({"type":"verify_nfc"})", MON_0700, 0);
  CHECK_EQ(core.ringBeepMs(0), (uint32_t)250);
  core.handleCommand(R"({"type":"stop"})", MON_0700, 0);
  CHECK(!core.anyRinging());
  // 停止時にNFC認証をリセットする
  CHECK(!core.alarms()[0].isNfcVerified);
}

// ---------- 鳴動中の編集 ----------

// known-issues.mdの4。アプリ側で防ぐため機器側は修正しないと2026-12-07に決めた
TEST_CASE("鳴動中のアラームをeditすると鳴動が止まる") {
  // editは全項目を置き換えるため、ringingもfalseになる。アプリは鳴動中の編集を画面で防いでいる
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(
      R"({"type":"edit","id":"id-1","time":"07:00","days_of_week":["Mon"],"is_enabled":true,"stop_method_id":"sm-1"})",
      MON_0700 + 5, 0);
  CHECK(!f.core.anyRinging());
}

TEST_CASE("鳴動中のアラームをdeleteすると鳴動が止まる") {
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(R"({"type":"delete","id":"id-1"})", MON_0700 + 5, 0);
  CHECK(!f.core.anyRinging());
}

TEST_CASE("鳴動中に別のアラームをadd、edit、deleteしても鳴動は続く") {
  Fixture f;
  f.ringAt0700();
  f.core.handleCommand(
      R"({"type":"add","time":"09:00","days_of_week":["Mon"]})", MON_0700, 0);
  f.core.handleCommand(
      R"({"type":"edit","id":"id-2","time":"10:00","days_of_week":["Mon"]})", MON_0700, 0);
  f.core.handleCommand(R"({"type":"delete","id":"id-2"})", MON_0700, 0);
  CHECK(f.core.anyRinging());
}

// ---------- 保存と再起動 ----------

TEST_CASE("保存形式") {
  Fixture f;
  f.ringAt0700();
  CHECK_EQ(f.core.serializeState(),
           std::string(
               R"({"alarms":[{"id":"id-1","time":"07:00","days_of_week":["Mon"],"is_enabled":true,"stop_method_id":"sm-1","is_nfc_enabled":false,"is_nfc_verified":false}],)"
               R"("ringing":[{"id":"id-1","since":)" +
               std::to_string((long long)MON_0700) + "}]}"));
}

TEST_CASE("保存した状態を読み込むと同じアラームが復元される") {
  Fixture f;
  std::string saved = f.core.serializeState();

  RecordingPort port2;
  AlarmCore restored(port2);
  restored.loadState(saved);
  restored.onTimeSynced(MON_0600);
  CHECK_EQ(restored.alarms().size(), (size_t)1);
  CHECK_EQ(restored.alarms()[0].id, std::string("id-1"));
  CHECK_EQ(restored.alarms()[0].stopMethodId, std::string("sm-1"));
  CHECK_EQ(restored.alarms()[0].nextWakeup, MON_0700);
  CHECK_EQ(restored.serializeState(), saved);
}

TEST_CASE("鳴動開始から5分以内に再起動したら鳴動を再開する") {
  Fixture f;
  f.ringAt0700();
  std::string saved = f.core.serializeState();

  RecordingPort port2;
  AlarmCore restored(port2);
  restored.loadState(saved);
  // 時刻同期の前は鳴動しない
  CHECK(!restored.anyRinging());
  restored.onTimeSynced(MON_0700 + 300);
  CHECK(restored.anyRinging());
  CHECK_EQ(restored.alarms()[0].ringingSince, MON_0700);
}

TEST_CASE("鳴動開始から5分を過ぎて再起動したら鳴動を再開しない") {
  Fixture f;
  f.ringAt0700();
  std::string saved = f.core.serializeState();

  RecordingPort port2;
  AlarmCore restored(port2);
  restored.loadState(saved);
  restored.onTimeSynced(MON_0700 + 301);
  CHECK(!restored.anyRinging());
  CHECK_EQ(restored.alarms()[0].nextWakeup, jst(2026, 12, 14, 7, 0));
}

TEST_CASE("現状の動作: NFCの2項目は保存されるが読み込まれない") {
  RecordingPort port;
  AlarmCore core(port);
  core.loadState(
      R"({"alarms":[{"id":"a","time":"07:00","days_of_week":["Mon"],"is_nfc_enabled":true,"is_nfc_verified":true}]})");
  CHECK(!core.alarms()[0].isNfcEnabled);
  CHECK(!core.alarms()[0].isNfcVerified);
}

TEST_CASE("古い形式の保存値は欠けた項目を既定値で補って読み込む") {
  RecordingPort port;
  AlarmCore core(port);
  core.loadState(R"({"alarms":[{"id":"a","days_of_week":["Sat"]}]})");
  const Alarm &a = core.alarms()[0];
  CHECK_EQ((int)a.hour, 0);
  CHECK_EQ((int)a.minute, 0);
  CHECK(a.enabled);
  CHECK(!a.hasStopMethod);
}

TEST_CASE("壊れた保存値と空の保存値は空で起動する") {
  RecordingPort port;
  AlarmCore core(port);
  core.loadState("{broken");
  core.loadState("");
  CHECK_EQ(core.alarms().size(), (size_t)0);
}

TEST_CASE("現状の動作: 保存サイズはアラーム1件あたり約170から240バイト") {
  // known-issues.mdの3。NVSの文字列の上限は約4000バイト
  RecordingPort port;
  AlarmCore core(port);
  for (int i = 0; i < 23; i++) {
    core.handleCommand(
        R"({"type":"add","time":"07:00","days_of_week":["Mon","Tue","Wed","Thu","Fri","Sat","Sun"],"stop_method_id":"0123456789abcdef0123456789abcdef0123"})",
        MON_0600, 0);
  }
  // テストのIDはid-1のように短いため、実機の36文字のUUIDとの差を足して見積もる
  size_t uuidLen = 36;
  size_t estimated = core.serializeState().size();
  for (const auto &a : core.alarms())
    estimated += uuidLen - a.id.size();
  CHECK(estimated > 4000);
}
