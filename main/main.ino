/*
 * OneAlarmのM5StickS3用ファームウェア
 * -------------------------------------------------------------------------
 * Raspberry Pi向けのRust実装hiragi-dev/eager-alarm-edgeのMQTT API v2を、
 * ESP32-S3を搭載したM5StickS3に移植したもの。
 *
 *   - MQTT over TLSでeager-alarm/<device_id>/commandを購読する
 *   - 対応するコマンドはadd、edit、delete、list、pause、stop、status、ringing_status
 *   - 曜日で繰り返すアラーム。項目はtime、days_of_week、is_enabled、stop_method_id
 *   - 鳴動時は内蔵スピーカーで1秒ごとにビープ音を鳴らす。スピーカーの部品はES8311とAW8737
 *   - アラームの設定と鳴動状態はNVSに保存し、再起動後に復元する。Rust版のalarms.jsonに相当する
 *
 * 必要なもの:
 *   ボードマネージャ: M5Stack 3.2.5以上。ボードはM5StickS3
 *   ライブラリ: M5Unified 0.2.12以上、M5GFX 0.2.18以上、
 *               knolleary版PubSubClient、ArduinoJson 7.0以上、
 *               tzapu版WiFiManager 2.0.17以上、lvgl 9.2.2
 *
 * 初期設定:
 *   シークレットはビルドに含まれない。未設定の状態で起動すると、本体がSSIDが
 *   OneAlarm-Setup、パスワードがonealarmのSoftAPを起動する。スマートフォンなどで
 *   接続し、http://192.168.4.1の設定ページからWi-Fi、MQTTのホスト、ユーザー、
 *   パスワード、Device IDを入力する。
 *   値はNVSに保存され、以降は通常どおり起動する。
 *   Aボタンを押しながら電源を入れ、約2秒保持すると設定ページを再度開ける。
 *   通常画面からは、Bボタンを3秒長押しして確認ダイアログを表示し、Aボタンで承認しても開ける。
 *   アラームの鳴動中は誤操作を防ぐため受け付けない。
 *
 * 電源:
 *   電源ボタンを押すだけでは電源が切れない。PM1のレジスタで、シングルクリックによる
 *   リセットとダブルクリックによる電源OFFを無効化している。電源を切るには、電源ボタンを
 *   ダブルクリックして確認ダイアログを表示し、Aボタンで承認する。
 *   Bボタンを押すか、10秒間操作がなければキャンセルする。
 *   書き換えができなくなる事態を防ぐため、電源ボタンの長押しによるダウンロードモードは残している。
 *   ただしアラームの鳴動中に限り、電源ボタンを完全に無効化する。ダウンロードモードへの
 *   移行も禁止し、ダブルクリックの確認ダイアログも表示しない。この状態でフリーズすると
 *   復旧できなくなるため、PM1のウォッチドッグを併用し、loopが60秒停止した場合は
 *   PM1がリセットを実行する。鳴動が30分続いた場合も、予防措置としてロックを解除する。
 * -------------------------------------------------------------------------
 */

#include <ArduinoJson.h>
#include <M5Unified.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiManager.h>
#include <algorithm>
#include <esp_random.h>
#include <freertos/semphr.h>
#include <time.h>
#include <vector>

#include <lvgl.h>
// 画面の描画処理。sim/のシミュレーターと共通
#include "src/ui/ui.h"

// ===================== ユーザー設定 =====================
// Wi-FiとMQTTの資格情報はビルドに含めず、SoftAPの設定ページから
// NVSのnamespace "config"に保存する。Wi-FiのSSIDとパスワードは、
// WiFiManagerがESP32のWi-Fi設定領域に保存する。
static const char *SETUP_AP_SSID = "OneAlarm-Setup";
// 設定ページの覗き見を防ぐ。8文字以上が必須
static const char *SETUP_AP_PASS = "onealarm";

struct AppConfig {
  // 例: xxxx.s1.eu.hivemq.cloud
  String mqttHost;
  // MQTT over TLSのポート
  uint16_t mqttPort = 8883;
  String mqttUser;
  String mqttPass;
  // トピックの{device_id}。Raspberry Pi版と同時に動作させる場合は別の値にする
  String deviceId = "sticks3";
};
static AppConfig g_cfg;

// POSIX TZ形式のタイムゾーン。JSTは"JST-9"
static const char *TZ_INFO = "JST-9";
static const char *NTP1 = "ntp.nict.jp";
static const char *NTP2 = "pool.ntp.org";

// スピーカーの音量。バッテリー駆動時は75%未満、つまり190以下を推奨
static const uint8_t SPK_VOLUME = 150;

// 再起動時に鳴動状態を復元する猶予の秒数。
// 電源が切れる直前に鳴動していたアラームは、鳴動開始からこの秒数以内であれば復帰後も鳴動を続ける。
// 瞬間的な停電で目覚ましが停止するのを防ぐため。この秒数を超えたものは時刻を過ぎたアラームとみなし、
// 復元せずに次回の予定に回す。
// 0にすると鳴動状態を一切復元しない。Rust版は無条件に復元する。
// 300秒は5分
static const time_t RINGING_RESUME_GRACE_SEC = 300;

// 1: ESP32内蔵のルート証明書バンドルで検証する。推奨
// 0: 証明書を検証しない。動作確認用で、本番では使用しない
#define USE_CERT_BUNDLE 1
#if USE_CERT_BUNDLE
extern const uint8_t
    rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootca_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");
#endif
// =======================================================

// ---------- アラームモデル ----------
struct Alarm {
  // UUID v4
  String id;
  uint8_t hour = 0;
  uint8_t minute = 0;
  // ビットnがtm_wdayのnに対応する。bit0が日曜、bit6が土曜
  uint8_t days = 0;
  bool enabled = true;
  bool hasStopMethod = false;
  // hasStopMethodがfalseの場合はnullとして扱う
  String stopMethodId;

  // 0はスケジュールなしを表す
  time_t nextWakeup = 0;
  bool ringing = false;
  // 鳴動を開始した予定時刻。ringingがfalseなら0
  time_t ringingSince = 0;
 
  // NFCを使用した二要素認証のアラームかどうか。
  // loadStateは保存値を読み込まないため、初期値がないと再起動後に不定値になる
  bool isNfcEnabled = false;
  // NFC認証に成功したかどうか
  bool isNfcVerified = false;
};

static std::vector<Alarm> g_alarms;

// NVSから読み込んだ、復元待ちの鳴動状態。時刻が確定してからrestoreRinging()で判定する
struct RingRestore {
  String id;
  time_t since;
};
static std::vector<RingRestore> g_ringRestore;

// NTP同期後にスケジュールを再計算したかどうか。再計算が完了するまでアラームを発火しない
static bool g_scheduleReady = false;

// pauseによるミュート期間。Rust版のMuteStatusに相当する
static bool g_muteActive = false;
static uint32_t g_muteUntilMs = 0;

// 電源ボタンを処理するM5PM1の制御。
// M5StickS3の電源ボタンは、ESP32-S3ではなくPMICのM5PM1が処理する。そのため、
// ファームウェアでボタンの入力を無視しても電源は切れる。PM1のレジスタで
// シングルクリックによるリセットとダブルクリックによる電源OFFを無効化し、ダブルクリックは
// 割り込みフラグとしてだけ受け取り、UIの確認ダイアログを経由した場合にのみ電源を切る。
// 長押しによるダウンロードモードへの移行は、DL_LOCKを設定せず意図的に許可している。禁止すると書き換えができなくなる。
// [2]ダブル、[1]ウェイク、[0]シングル。0を書き込むとクリアされる
static const uint8_t PM1_REG_IRQ_STATUS3 = 0x42;
// [7]BTN_FLAGは読み出すと自動でクリアされる。[0]はBTN_STATE
static const uint8_t PM1_REG_BTN_STATUS = 0x48;
// [7] DL_LOCK [0] SINGLE_RST_DIS
static const uint8_t PM1_REG_BTN_CFG_1 = 0x49;
// [0] DOUBLE_OFF_DIS
static const uint8_t PM1_REG_BTN_CFG_2 = 0x4A;
static const uint8_t PM1_BTN_FLAG = 1 << 7;
static const uint8_t PM1_BTN_STATE = 1 << 0;
static const uint8_t PM1_SINGLE_RST_DIS = 1 << 0;
static const uint8_t PM1_DOUBLE_OFF_DIS = 1 << 0;
// 設定するとダウンロードモードへの移行を禁止する
static const uint8_t PM1_BTN_CFG1_DL_LOCK = 1 << 7;
// ウォッチドッグの残り秒数。0で無効
static const uint8_t PM1_REG_WDT_CNT = 0x0A;
// 0xA5を書き込むとウォッチドッグのカウンタがリセットされる
static const uint8_t PM1_REG_WDT_KEY = 0x0B;
static const uint8_t PM1_WDT_FEED_KEY = 0xA5;

// 鳴動中は電源ボタンを完全に無効化し、ダウンロードモードへの移行も禁止する。
// この状態でフリーズすると、復旧手段がバッテリーの放電を待つことしかなくなる。
// そのためPM1のウォッチドッグを必ず併用し、loopが停止したらPM1が
// リセットを実行する。鳴動状態はNVSに残るため、復帰後もアラームは鳴動を続ける。
static const uint8_t RING_LOCK_WDT_SEC = 60;
// 鳴動が続いていても、この時間を超えたらロックを解除する。最後の予防措置
static const uint32_t RING_LOCK_MAX_MS = 30UL * 60UL * 1000UL;

// ダブルクリックはPM1の判定を使用せず、ファームウェアで判定する。理由はpowerButtonTaskのコメントを参照
// この間隔以内に2回押されたらダブルクリックとみなす
static const uint32_t PM1_DOUBLE_WINDOW_MS = 800;
// これ未満の間隔はチャタリングとして扱う
static const uint32_t PM1_DEBOUNCE_MS = 120;

// 確認ダイアログの表示時間。単位はミリ秒。操作がなければキャンセルとして扱う
static const uint32_t CONFIRM_TIMEOUT_MS = 10000;
// BtnBをこの時間押し続けると、設定モードの確認ダイアログを表示する
static const uint32_t SETUP_HOLD_MS = 3000;

// 確認ダイアログの種類。CONFIRM_NONEは非表示を表す
enum confirm_t : uint8_t {
  CONFIRM_NONE = 0,
  CONFIRM_POWEROFF,
  CONFIRM_SETUP,
};
static confirm_t g_confirm = CONFIRM_NONE;
// ダイアログの期限。millis()の値
static uint32_t g_confirmUntil = 0;

// 監視タスクからloopへの受け渡し用
static volatile bool g_powerOffRequested = false;
static volatile bool g_setupRequested = false;
// ダイアログの承認用。loopが停止していても押下を検出できるよう、
// 監視タスクでもエッジを検出する
static volatile bool g_btnAEdge = false;

// M5StickS3の本体ボタン。押下中はLowになる。loopが停止するとM5.update()が呼び出されず
// 長押しを検出できないため、監視タスクではGPIOを直接読み取る
static const uint8_t BTN_A_GPIO = 11;
static const uint8_t BTN_B_GPIO = 12;
// PM1へのI2Cアクセスを、監視タスクとloopの間で排他制御する
static SemaphoreHandle_t g_pm1Mutex = nullptr;

static WiFiClientSecure g_net;
static PubSubClient g_mqtt(g_net);
static Preferences g_prefs;

static String T_COMMAND, T_ALARMS, T_STATUS, T_RINGING;

// callbackの中ではpublishせず、ここに追加してloop()で処理する
static std::vector<String> g_pending;

// ---------- ユーティリティ ----------
static const char *WD_NAMES[7] = {"Sun", "Mon", "Tue", "Wed",
                                  "Thu", "Fri", "Sat"};
// 出力はMonからSunの順
static const int WD_ORDER[7] = {1, 2, 3, 4, 5, 6, 0};

static int wdayFromName(const char *s) {
  for (int i = 0; i < 7; i++) {
    if (strcasecmp(s, WD_NAMES[i]) == 0)
      return i;
  }
  return -1;
}

static String makeUuidV4() {
  uint8_t b[16];
  esp_fill_random(b, sizeof(b));
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  char buf[37];
  snprintf(
      buf, sizeof(buf),
      "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
      b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11],
      b[12], b[13], b[14], b[15]);
  return String(buf);
}

static bool timeIsSynced() {
  // 2023年11月以降であれば同期済みとみなす
  return time(nullptr) > 1700000000;
}

static bool isMuted() {
  if (!g_muteActive)
    return false;
  if ((int32_t)(millis() - g_muteUntilMs) >= 0) {
    g_muteActive = false;
    return false;
  }
  return true;
}

static Alarm *findAlarm(const String &id) {
  for (auto &a : g_alarms) {
    if (a.id == id)
      return &a;
  }
  return nullptr;
}

/*
 * 次の発火時刻を求める。Rust版のAlarm::next_wakeup_fromと同じ動作:
 *   - 無効、または曜日が空なら発火しない
 *   - 1秒の猶予を設け、わずかに過去の時刻は直ちに発火する時刻とみなす
 *   - その場合の発火時刻は、fromに渡された現在時刻に丸める
 */
static time_t computeNextWakeup(const Alarm &a, time_t from) {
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

static void rescheduleAll(time_t from) {
  for (auto &a : g_alarms) {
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

static void persistState() {
  JsonDocument doc;
  JsonArray arr = doc["alarms"].to<JsonArray>();
  for (const auto &a : g_alarms)
    alarmToJson(a, arr.add<JsonObject>());
  // 鳴動中のアラームは鳴動開始時刻も保存する。再起動時の復元判定に使用する
  JsonArray ring = doc["ringing"].to<JsonArray>();
  for (const auto &a : g_alarms) {
    if (!a.ringing)
      continue;
    JsonObject o = ring.add<JsonObject>();
    o["id"] = a.id;
    o["since"] = (int64_t)a.ringingSince;
  }

  String out;
  serializeJson(doc, out);
  // NVSの文字列の上限は約4000バイト
  g_prefs.putString("state", out);
}

static void loadState() {
  String raw = g_prefs.getString("state", "");
  if (raw.length() == 0)
    return;

  JsonDocument doc;
  if (deserializeJson(doc, raw)) {
    Serial.println("[store] 保存データが壊れています。空で起動します");
    return;
  }

  JsonArrayConst arr = doc["alarms"].as<JsonArrayConst>();
  for (JsonObjectConst o : arr) {
    Alarm a;
    a.id = String(o["id"].as<const char *>());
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
      a.stopMethodId = String(o["stop_method_id"].as<const char *>());
    }
    g_alarms.push_back(a);
  }

  // 終了時に鳴動中だったアラーム。ここではringingをtrueにしない。
  // NTP同期前は、時刻を過ぎたアラームかどうかを判定できないため、
  // 時刻が確定してからrestoreRinging()で判定する
  for (JsonObjectConst o : doc["ringing"].as<JsonArrayConst>()) {
    const char *id = o["id"];
    if (!id)
      continue;
    g_ringRestore.push_back({String(id), (time_t)(o["since"] | (int64_t)0)});
  }
}

/*
 * 再起動前に鳴動していたアラームの鳴動を復元する。時刻が確定してから一度だけ呼び出すこと。
 * Rust版のwith_ringer_and_storeはringing_idsを無条件にstart_ringingするが、
 * こちらは鳴動開始からRINGING_RESUME_GRACE_SEC以内のものだけを復元する。
 * 電源が切れている間に時刻を過ぎたアラームは、起動直後には鳴動せず、
 * computeNextWakeupで求めた次回の予定に回る。
 */
static void restoreRinging() {
  time_t now = time(nullptr);
  for (const auto &r : g_ringRestore) {
    Alarm *a = findAlarm(r.id);
    if (!a)
      continue;
    if (r.since <= 0 || now - r.since > RINGING_RESUME_GRACE_SEC) {
      Serial.printf("[boot] %s は時間が過ぎているため鳴動を復元しません\n",
                    a->id.c_str());
      continue;
    }
    a->ringing = true;
    a->ringingSince = r.since;
    Serial.printf("[boot] %s の鳴動を再開します\n", a->id.c_str());
  }
  g_ringRestore.clear();
  persistState();
}

// ---------- MQTT ----------
static void publishAlarms() {
  std::vector<const Alarm *> sorted;
  for (const auto &a : g_alarms)
    sorted.push_back(&a);
  std::sort(sorted.begin(), sorted.end(), [](const Alarm *x, const Alarm *y) {
    return (x->hour * 60 + x->minute) < (y->hour * 60 + y->minute);
  });

  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (const Alarm *a : sorted)
    alarmToJson(*a, arr.add<JsonObject>());

  String out;
  serializeJson(doc, out);
  g_mqtt.publish(T_ALARMS.c_str(), out.c_str());
}

static void publishRingingStatus() {
  JsonDocument doc;
  JsonArray ids = doc["ringing_ids"].to<JsonArray>();
  for (const auto &a : g_alarms) {
    if (a.ringing)
      ids.add(a.id);
  }
  doc["is_ringing"] = ids.size() > 0;

  String out;
  serializeJson(doc, out);
  g_mqtt.publish(T_RINGING.c_str(), out.c_str());
}

static void publishStatus() {
  g_mqtt.publish(T_STATUS.c_str(), "{\"online\":true}");
}

static void stopAllRinging() {
  std::vector<String> stopped;
  for (auto &a : g_alarms) {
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
  time_t now = time(nullptr);
  for (auto &a : g_alarms) {
    bool wasRinging =
        std::find(stopped.begin(), stopped.end(), a.id) != stopped.end();
    a.nextWakeup = computeNextWakeup(a, wasRinging ? now + 2 : now);
  }
  persistState();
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
    a.stopMethodId = String(doc["stop_method_id"].as<const char *>());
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
static bool nfcGateBlocking() {
  for (const auto &a : g_alarms) {
    if (a.ringing && a.isNfcEnabled && !a.isNfcVerified)
      return true;
  }
  return false;
}

static void handleCommand(const String &payload) {
  JsonDocument doc;
  if (deserializeJson(doc, payload)) {
    Serial.printf("[mqtt] 不正なペイロード: %s\n", payload.c_str());
    return;
  }
  const char *type = doc["type"];
  if (!type)
    return;

  time_t now = time(nullptr);

  if (strcmp(type, "add") == 0) {
    Alarm a;
    a.id = makeUuidV4();
    if (!parseAlarmFields(doc, a))
      return;


    a.nextWakeup = computeNextWakeup(a, now);
    g_alarms.push_back(a);
    persistState();
    Serial.printf("[cmd] added %s %02u:%02u %s\n", a.id.c_str(), a.hour, a.minute, a.isNfcEnabled ? "NFC" : "no NFC");

  } else if (strcmp(type, "edit") == 0) {
    const char *id = doc["id"];
    if (!id)
      return;
    Alarm a;
    a.id = String(id);
    if (!parseAlarmFields(doc, a))
      return;
    Alarm *old = findAlarm(a.id);
    if (old) {
      // 全項目を置き換え、項目ごとのマージはしない
      *old = a;
    } else {
      // Rust版と同じく、未知のidなら新規に作成する
      g_alarms.push_back(a);
    }
    rescheduleAll(now);
    persistState();
    Serial.printf("[cmd] edited %s %s\n", a.id.c_str(), a.isNfcEnabled ? "NFC" : "no NFC");

  } else if (strcmp(type, "delete") == 0) {
    const char *id = doc["id"];
    if (!id)
      return;
    String target(id);
    g_alarms.erase(
        std::remove_if(g_alarms.begin(), g_alarms.end(),
                       [&](const Alarm &a) { return a.id == target; }),
        g_alarms.end());
    rescheduleAll(now);
    persistState();
    Serial.printf("[cmd] deleted %s\n", target.c_str());

  } else if (strcmp(type, "list") == 0) {
    publishAlarms();

  } else if (strcmp(type, "ringing_status") == 0) {
    publishRingingStatus();

  } else if (strcmp(type, "pause") == 0) {
    Alarm *ringing_alarm = nullptr;
    for (const auto &a : g_alarms) {
      if (a.ringing) {
        ringing_alarm = const_cast<Alarm *>(&a);
        break;
      }
    }

    if (!ringing_alarm) {
      Serial.printf("[cmd] pause failed: no ringing alarm found\n");
      return;
    }

    // 鳴動中のアラームのうち1つでもNFCが未認証なら、pauseを受け付けない
    if (nfcGateBlocking()) {
      Serial.printf("[cmd] pause failed: NFC認証が必要なアラームです\n");
      return;
    }

    uint32_t ms = doc["duration_ms"] | 0;
    // 上書きする。残り時間への加算はしない
    g_muteUntilMs = millis() + ms;
    g_muteActive = ms > 0;
    Serial.printf("[cmd] paused %u ms\n", ms);

  } else if (strcmp(type, "verify_nfc") == 0) {
    Alarm *ringing_alarm = nullptr;
    for (const auto &a : g_alarms) {
      if (a.ringing) {
        ringing_alarm = const_cast<Alarm *>(&a);
        break;
      }
    }

    if (!ringing_alarm) {
      Serial.printf("[cmd] nfc_verify failed: no ringing alarm found\n");
      return;
    }

    ringing_alarm->isNfcVerified = true;
    persistState();
    Serial.printf("[cmd] nfc_verify succeeded for %s\n", ringing_alarm->id.c_str());
  } else if (strcmp(type, "stop") == 0) {
    Alarm *ringing_alarm = nullptr;
    for (const auto &a : g_alarms) {
      if (a.ringing) {
        ringing_alarm = const_cast<Alarm *>(&a);
        break;
      }
    }

    if (!ringing_alarm) {
      Serial.printf("[cmd] stop failed: no ringing alarm found\n");
      stopAllRinging();
      return;
    }

    // pauseと同じく、鳴動中のアラームをすべて確認して判定する
    if (nfcGateBlocking()) {
      Serial.printf("[cmd] stop failed: NFC認証が必要なアラームです\n");
      return;
    }
    
    stopAllRinging();
    Serial.println("[cmd] stopped all ringing alarms");

  } else if (strcmp(type, "status") == 0) {
    publishStatus();
  }
}

static void mqttCallback(char *topic, byte *payload, unsigned int len) {
  String s;
  s.reserve(len + 1);
  for (unsigned int i = 0; i < len; i++)
    s += (char)payload[i];
  if (g_pending.size() < 8)
    g_pending.push_back(s);
}

static void ensureWifi() {
  if (WiFi.status() == WL_CONNECTED)
    return;
  static uint32_t last = 0;
  if (millis() - last < 5000)
    return;
  last = millis();
  // 保存済みの資格情報で再接続する
  WiFi.begin();
}

// 接続失敗時の再試行の間隔。connect()はTLSハンドシェイクで数秒ブロックし、
// その間はloopが停止してボタン操作を受け付けられない。失敗が続く間は
// 間隔を2倍ずつ延ばし、停止する時間の割合を下げる
static const uint32_t MQTT_RETRY_MIN_MS = 3000;
static const uint32_t MQTT_RETRY_MAX_MS = 60000;

static void ensureMqtt() {
  if (WiFi.status() != WL_CONNECTED || g_mqtt.connected())
    return;
  static uint32_t last = 0;
  static uint32_t interval = MQTT_RETRY_MIN_MS;
  if (millis() - last < interval)
    return;
  last = millis();

  if (g_mqtt.connect(g_cfg.deviceId.c_str(), g_cfg.mqttUser.c_str(),
                     g_cfg.mqttPass.c_str())) {
    interval = MQTT_RETRY_MIN_MS;
    // PubSubClientはQoS 0と1のみに対応する。QoS 2で購読するRust版とはこの点が異なる
    g_mqtt.subscribe(T_COMMAND.c_str(), 1);
    Serial.println("[mqtt] connected");
  } else {
    Serial.printf("[mqtt] connect failed rc=%d (次は %lus 後)\n",
                  g_mqtt.state(), (unsigned long)(interval / 1000));
    interval = std::min<uint32_t>(interval * 2, MQTT_RETRY_MAX_MS);
  }
}

// ---------- 鳴動 & 画面 ----------
static void checkSchedule() {
  // NTP同期前に計算したnextWakeupは1970年を基準とした誤った値のため、
  // 同期後の再計算が完了するまでは発火しない
  if (!g_scheduleReady)
    return;
  time_t now = time(nullptr);
  bool changed = false;

  for (auto &a : g_alarms) {
    if (a.nextWakeup == 0 || now < a.nextWakeup)
      continue;
    if (!a.ringing) {
      a.ringing = true;
      a.ringingSince = a.nextWakeup;
      Serial.printf("[ring] %s %02u:%02u\n", a.id.c_str(), a.hour, a.minute);
    }
    // 発火後は2秒後を起点に次回を計算し、同じ日の再発火を防ぐ
    a.nextWakeup = computeNextWakeup(a, a.nextWakeup + 2);
    changed = true;
  }
  if (changed)
    persistState();
}

static bool anyRinging() {
  for (const auto &a : g_alarms) {
    if (a.ringing)
      return true;
  }
  return false;
}

static void ringTick() {
  static uint32_t last = 0;
  if (millis() - last < 1000)
    return;
  last = millis();
  if (anyRinging() && !isMuted()) {
    Alarm *ringing_alarm = nullptr;
    for (const auto &a : g_alarms) {
      if (a.ringing) {
        ringing_alarm = const_cast<Alarm *>(&a);
        break;
      }
    }

    if (!ringing_alarm) {
      Serial.println("[ring] error: no ringing alarm found");
      return;
    }

    if (ringing_alarm->isNfcVerified) {
      M5.Speaker.tone(2000, 250);
    } else {
      M5.Speaker.tone(2000, 450);
    }

    publishRingingStatus();
  }
}

// ---------- 電源ボタンとM5PM1 ----------
static bool pm1Available() {
  return M5.Power.getType() == m5::Power_Class::pmic_t::pmic_m5pm1;
}

// PM1は監視タスクとloopの両方からアクセスするため、I2Cを排他制御する
static bool pm1Lock() {
  return g_pm1Mutex && xSemaphoreTake(g_pm1Mutex, pdMS_TO_TICKS(1000)) == pdTRUE;
}
static void pm1Unlock() {
  if (g_pm1Mutex)
    xSemaphoreGive(g_pm1Mutex);
}

// PM1のボタン設定を書き換え、ボタンを押すだけでは電源が切れないようにする。
// この設定は揮発性で、PM1のリセットやシャットダウンで既定値に戻るため、毎回setup()で呼び出す。
static bool lockPowerButton() {
  if (!pm1Available()) {
    Serial.println("[power] M5PM1 が見つからない。電源ボタンをロックできません");
    return false;
  }
  if (!pm1Lock())
    return false;
  auto &pm1 = M5.Power.M5pm1;

  uint8_t cfg1 = pm1.readRegister8(PM1_REG_BTN_CFG_1);
  // シングルクリックによるリセットを無効化する
  cfg1 |= PM1_SINGLE_RST_DIS;
  // 長押しによるダウンロードモードへの移行は許可する。唯一の復旧手段のため
  cfg1 &= ~PM1_BTN_CFG1_DL_LOCK;
  bool ok = pm1.writeRegister8(PM1_REG_BTN_CFG_1, cfg1);
  // ダブルクリックによる電源OFFを無効化する
  ok &= pm1.bitOn(PM1_REG_BTN_CFG_2, PM1_DOUBLE_OFF_DIS);

  // 前回の鳴動中ロックで設定したウォッチドッグを解除する
  pm1.writeRegister8(PM1_REG_WDT_CNT, 0);
  // 起動前に記録されたフラグを破棄する
  pm1.writeRegister8(PM1_REG_IRQ_STATUS3, 0x00);
  Serial.printf("[power] 電源ボタンロック: %s (cfg1=0x%02X cfg2=0x%02X)\n",
                ok ? "OK" : "FAILED", pm1.readRegister8(PM1_REG_BTN_CFG_1),
                pm1.readRegister8(PM1_REG_BTN_CFG_2));
  pm1Unlock();
  return ok;
}

// 鳴動中の強化ロック。DL_LOCKを設定し、ダウンロードモードへの移行も禁止する。
// 単独で使用してはいけない。必ずウォッチドッグと同時に有効化と無効化を行う。
static bool g_hardLocked = false;

static void setPowerButtonHardLock(bool lock) {
  if (g_hardLocked == lock || !pm1Available())
    return;
  if (!pm1Lock())
    return;
  auto &pm1 = M5.Power.M5pm1;
  uint8_t cfg1 = pm1.readRegister8(PM1_REG_BTN_CFG_1);
  if (lock) {
    cfg1 |= PM1_BTN_CFG1_DL_LOCK;
    pm1.writeRegister8(PM1_REG_BTN_CFG_1, cfg1);
    // DL_LOCKの設定後に有効化する。カウンタのリセットが途絶えるとPM1がリセットを実行する
    pm1.writeRegister8(PM1_REG_WDT_CNT, RING_LOCK_WDT_SEC);
  } else {
    // DL_LOCKを解除する前にウォッチドッグを無効化する
    pm1.writeRegister8(PM1_REG_WDT_CNT, 0);
    cfg1 &= ~PM1_BTN_CFG1_DL_LOCK;
    pm1.writeRegister8(PM1_REG_BTN_CFG_1, cfg1);
  }
  pm1Unlock();
  g_hardLocked = lock;
  Serial.printf("[power] 鳴動中ロック: %s\n",
                lock ? "ON (DLモード封鎖 + WDT)" : "OFF");
}

// ウォッチドッグのカウンタをリセットする。ロック中だけ実行し、1秒に1回で足りる。
// 実行が途絶えると、RING_LOCK_WDT_SEC秒後にPM1がリセットを実行する
static void feedPowerWatchdog() {
  if (!g_hardLocked || !pm1Available())
    return;
  static uint32_t last = 0;
  if (millis() - last < 1000)
    return;
  last = millis();
  if (pm1Lock()) {
    M5.Power.M5pm1.writeRegister8(PM1_REG_WDT_KEY, PM1_WDT_FEED_KEY);
    pm1Unlock();
  }
}

// 電源ボタンのダブルクリックを監視する常駐タスク。
//
// SINGLE_RST_DISとDOUBLE_OFF_DISを設定すると、PM1はクリックの判定自体を
// 行わなくなり、割り込みフラグのIRQ_STATUS3にもCLICKとDOUBLEが記録されなくなる。
// 実機では押下してもWAKEの0x02しか記録されない。そのためPM1のダブルクリック判定は
// 使用できず、BTN_STATUSの押下状態を直接ポーリングし、押下の間隔から判定する。
//
// この処理をloopで行うと、MQTTのTLS接続などでloopが数秒ブロックしたときに
// 押下を検出できない。20ms周期の専用タスクに分離し、loopの停止の影響を
// 受けないようにしている。
//
// なお、M5.update()がIRQ_STATUS3を読み出してクリアしないよう、setup()で
// cfg.pmic_button = falseにしている。そのためM5.BtnPWRは使用できない。
static void powerButtonTask(void *) {
  bool lastPressed = false;
  uint32_t lastClickMs = 0;
  uint32_t btnBSince = 0;
  bool btnBHoldFired = false;
  bool lastBtnA = false;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(20));

    // BtnAの押下エッジ。確認ダイアログの承認に使用する
    bool btnA = digitalRead(BTN_A_GPIO) == LOW;
    if (btnA && !lastBtnA)
      g_btnAEdge = true;
    lastBtnA = btnA;

    // BtnBの長押しは設定モードの要求。短押しには何も割り当てていない
    if (digitalRead(BTN_B_GPIO) == LOW) {
      uint32_t now = millis();
      if (btnBSince == 0) {
        btnBSince = now;
      } else if (!btnBHoldFired && now - btnBSince >= SETUP_HOLD_MS) {
        // 押し続けても1回だけ要求する
        btnBHoldFired = true;
        g_setupRequested = true;
        Serial.println("[setup] BtnB 長押しを検出");
      }
    } else {
      btnBSince = 0;
      btnBHoldFired = false;
    }

    if (!pm1Available() || !pm1Lock())
      continue;
    // 前回の読み出し以降の押下を記録するBTN_FLAGは、BTN_STATEより先に設定されるとみられる。
    // 両方を使用すると、1回の押下がFLAGのエッジとSTATEの立ち上がりで二重に計数される。
    // 実機では192ms差の2回のクリックとして計数された。そのためSTATEだけを判定に使用する。
    uint8_t st = M5.Power.M5pm1.readRegister8(PM1_REG_BTN_STATUS);
    pm1Unlock();

    bool pressed = (st & PM1_BTN_STATE) != 0;
    bool edge = pressed && !lastPressed;
    lastPressed = pressed;
    if (!edge)
      continue;

    uint32_t now = millis();
    uint32_t gap = now - lastClickMs;
    if (lastClickMs != 0 && gap < PM1_DEBOUNCE_MS)
      // チャタリング。クリックとして計数しない
      continue;

    if (lastClickMs != 0 && gap <= PM1_DOUBLE_WINDOW_MS) {
      // ダブルクリックが成立したら起点を破棄し、3回目の押下を2回目として扱わない
      lastClickMs = 0;
      g_powerOffRequested = true;
      Serial.printf("[power] 電源ボタン ダブルクリック (gap=%lums)\n",
                    (unsigned long)gap);
    } else {
      lastClickMs = now;
    }
  }
}

// 確認済みの電源OFF。この関数からは戻らない
static void powerOffConfirmed() {
  Serial.println("[power] 確認済み。電源を切ります");
  // 鳴動中のアラームも含めて保存してから電源を切る
  persistState();
  M5.Speaker.stop();
  M5.Display.fillScreen(TFT_BLACK);
  if (pm1Lock()) {
    M5.Power.powerOff();
    pm1Unlock();
  }
  delay(3000);
  // powerOffが機能しなかった場合の予防措置
  ESP.restart();
}

// ---------- LVGL。画面の描画処理はsrc/ui/ui.cにあり、sim/のシミュレーターと共通 ----------
static const uint32_t LV_BUF_LINES = 30;
static uint16_t g_lvBuf[UI_WIDTH * LV_BUF_LINES];

static uint32_t lvTickMs() { return millis(); }

static void lvFlush(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
  // LVGLのRGB565はリトルエンディアンのため、rgb565_tとして渡す
  M5.Display.pushImage(a->x1, a->y1, lv_area_get_width(a),
                       lv_area_get_height(a), (const lgfx::rgb565_t *)px);
  lv_display_flush_ready(disp);
}

// M5.beginとsetRotationのあとに1回だけ呼び出す
static void uiBegin() {
  lv_init();
  lv_tick_set_cb(lvTickMs);
  lv_display_t *disp =
      lv_display_create(M5.Display.width(), M5.Display.height());
  lv_display_set_flush_cb(disp, lvFlush);
  lv_display_set_buffers(disp, g_lvBuf, nullptr, sizeof(g_lvBuf),
                         LV_DISPLAY_RENDER_MODE_PARTIAL);
  ui_init();
}

// LVGLの描画処理を実行する。loopと設定ポータルの両方から毎周回呼び出す
static void uiPump() { lv_timer_handler(); }

// 電源OFFまたは設定モードの確認ダイアログ。BtnAで承認、BtnBまたは操作なしでキャンセルする。
// 設定ポータル中でも表示できる。loopがTLS接続などで停止しても表示が遅れないよう、
// この関数の中で描画まで完了させる。引数fullは互換性のために残しており、使用しない。
static void drawConfirmPrompt(bool full) {
  (void)full;
  int32_t remain = (int32_t)(g_confirmUntil - millis());
  if (remain < 0)
    remain = 0;
  ui_show_confirm(g_confirm == CONFIRM_POWEROFF ? UI_CONFIRM_POWEROFF
                                                : UI_CONFIRM_SETUP,
                  (remain + 999) / 1000);
  lv_refr_now(nullptr);
}

// 承認後に呼び出す。この関数からは戻らない
static void runConfigPortal();

// 確認ダイアログの状態を更新する。表示中はtrueを返す。
// trueからfalseに変わった直後は、呼び出し側が自身の画面を描画し直すこと。
// 通常運転中のloopと設定ポータルの両方から呼び出す。allowSetupがfalseなら
// 設定モードのダイアログは表示しない。設定ポータル中に重ねて表示しないため。
static bool confirmTick(bool allowSetup) {
  static int32_t lastShownSec = -1;

  if (g_confirm == CONFIRM_NONE) {
    confirm_t open = CONFIRM_NONE;
    if (g_powerOffRequested) {
      // 鳴動中は電源ボタンの操作を受け付けない
      if (anyRinging()) {
        Serial.println("[power] 鳴動中は電源を切れません");
      } else {
        open = CONFIRM_POWEROFF;
      }
    } else if (allowSetup && g_setupRequested) {
      // 鳴動中に設定モードへ移行すると停止できなくなるため、受け付けない
      if (anyRinging()) {
        Serial.println("[setup] 鳴動中は設定モードに入れません");
      } else {
        open = CONFIRM_SETUP;
      }
    }
    g_powerOffRequested = false;
    g_setupRequested = false;
    if (open == CONFIRM_NONE)
      return false;

    g_confirm = open;
    g_confirmUntil = millis() + CONFIRM_TIMEOUT_MS;
    // 表示前の押下を承認として扱わない
    g_btnAEdge = false;
    lastShownSec = -1;
    drawConfirmPrompt(true);
    Serial.printf("[ui] 確認ダイアログ: %s\n",
                  open == CONFIRM_POWEROFF ? "POWER OFF" : "SETUP MODE");
    return true;
  }

  // 表示中に受け付けた要求は破棄する
  g_powerOffRequested = false;
  g_setupRequested = false;

  // 表示中にアラームの鳴動が始まったら、電源OFFの確認を取り消す
  if (g_confirm == CONFIRM_POWEROFF && anyRinging()) {
    g_confirm = CONFIRM_NONE;
    Serial.println("[power] 鳴動が始まったので電源OFFの確認を取り消しました");
    return false;
  }

  if (M5.BtnA.wasPressed() || g_btnAEdge) {
    g_btnAEdge = false;
    confirm_t kind = g_confirm;
    g_confirm = CONFIRM_NONE;
    Serial.printf("[ui] 承認: %s\n",
                  kind == CONFIRM_POWEROFF ? "POWER OFF" : "SETUP MODE");
    if (kind == CONFIRM_POWEROFF)
      // この関数からは戻らない
      powerOffConfirmed();
    else
      // この関数からは戻らない
      runConfigPortal();
  }
  if (M5.BtnB.wasPressed() || (int32_t)(millis() - g_confirmUntil) >= 0) {
    g_confirm = CONFIRM_NONE;
    return false;
  }

  int32_t sec = ((int32_t)(g_confirmUntil - millis()) + 999) / 1000;
  if (sec != lastShownSec) {
    lastShownSec = sec;
    // カウントダウンの表示を更新する
    drawConfirmPrompt(false);
  }
  return true;
}

static void drawUi() {
  static uint32_t last = 0;
  static bool lastPrompt = false;
  // ダイアログの表示と非表示の切り替えだけは、500msの間引きをせずに即座に描画する
  bool prompt = g_confirm != CONFIRM_NONE;
  if (millis() - last < 500 && prompt == lastPrompt)
    return;
  last = millis();
  lastPrompt = prompt;

  if (prompt)
    // ダイアログはconfirmTick()で描画する
    return;

  // 表示に必要な値だけを集めてui.cに渡す。見た目の調整はui.c側で行う
  ui_status_t s = {};
  if (timeIsSynced()) {
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    s.time_synced = true;
    s.hour = t.tm_hour;
    s.min = t.tm_min;
    s.sec = t.tm_sec;
  }
  s.wifi_ok = WiFi.status() == WL_CONNECTED;
  s.mqtt_ok = g_mqtt.connected();
  s.alarm_count = (unsigned)g_alarms.size();

  // 直近の予定
  time_t soonest = 0;
  for (const auto &a : g_alarms) {
    if (a.nextWakeup && (soonest == 0 || a.nextWakeup < soonest))
      soonest = a.nextWakeup;
  }
  char next[16];
  if (soonest) {
    struct tm t;
    localtime_r(&soonest, &t);
    snprintf(next, sizeof(next), "%s %02d:%02d", WD_NAMES[t.tm_wday],
             t.tm_hour, t.tm_min);
    s.next_alarm = next;
  }

  s.ringing = anyRinging();
  s.muted = isMuted();
  s.nfc_required = s.ringing && nfcGateBlocking();

  ui_show_status(&s);
}

// ---------- 設定。NVSとSoftAPの設定ポータル ----------
static bool loadConfig() {
  Preferences p;
  p.begin("config", false);
  g_cfg.mqttHost = p.getString("mqtt_host", "");
  g_cfg.mqttPort = p.getUShort("mqtt_port", 8883);
  g_cfg.mqttUser = p.getString("mqtt_user", "");
  g_cfg.mqttPass = p.getString("mqtt_pass", "");
  g_cfg.deviceId = p.getString("device_id", "sticks3");
  p.end();
  // ホストが未設定なら初期設定が必要
  return g_cfg.mqttHost.length() > 0;
}

static void saveConfig() {
  Preferences p;
  p.begin("config", false);
  p.putString("mqtt_host", g_cfg.mqttHost);
  p.putUShort("mqtt_port", g_cfg.mqttPort);
  p.putString("mqtt_user", g_cfg.mqttUser);
  p.putString("mqtt_pass", g_cfg.mqttPass);
  p.putString("device_id", g_cfg.deviceId);
  p.end();
}

// M5.beginの直後に呼び出す。Aボタンが約2秒押され続けていたらtrueを返す
static bool setupButtonHeld() {
  uint32_t held = 0;
  M5.update();
  while (M5.BtnA.isPressed()) {
    delay(50);
    held += 50;
    M5.update();
    if (held >= 2000)
      return true;
  }
  return false;
}

static void drawSetupScreen() {
  ui_show_setup(SETUP_AP_SSID, SETUP_AP_PASS);
  lv_refr_now(nullptr);
}

// 設定ポータルを開き、保存後に再起動する。この関数からは戻らない。
// setup()のほか、通常運転中のBtnBの長押しからも呼び出される。
static void runConfigPortal() {
  // 鳴動中に呼び出された場合に備える
  M5.Speaker.stop();
  // APモードに移行する前に切断する
  g_mqtt.disconnect();
  drawSetupScreen();

  WiFiManager wm;
  char portBuf[6];
  snprintf(portBuf, sizeof(portBuf), "%u", g_cfg.mqttPort);
  WiFiManagerParameter pHost("mqtt_host", "MQTT Host", g_cfg.mqttHost.c_str(),
                             128);
  WiFiManagerParameter pPort("mqtt_port", "MQTT Port (TLS)", portBuf, 5);
  WiFiManagerParameter pUser("mqtt_user", "MQTT User", g_cfg.mqttUser.c_str(),
                             64);
  // パスワードは設定ページに現在の値を表示しない。空欄なら現在の値を維持する
  WiFiManagerParameter pPass("mqtt_pass",
                             "MQTT Password (blank = keep current)", "", 64);
  WiFiManagerParameter pDev("device_id", "Device ID", g_cfg.deviceId.c_str(),
                            32);
  wm.addParameter(&pHost);
  wm.addParameter(&pPort);
  wm.addParameter(&pUser);
  wm.addParameter(&pPass);
  wm.addParameter(&pDev);

  wm.setSaveParamsCallback([&]() {
    g_cfg.mqttHost = pHost.getValue();
    uint16_t port = (uint16_t)atoi(pPort.getValue());
    if (port > 0)
      g_cfg.mqttPort = port;
    g_cfg.mqttUser = pUser.getValue();
    if (strlen(pPass.getValue()) > 0)
      g_cfg.mqttPass = pPass.getValue();
    g_cfg.deviceId = pDev.getValue();
    if (g_cfg.deviceId.length() == 0)
      g_cfg.deviceId = "sticks3";
    saveConfig();
  });

  // Wi-Fiへの接続に成功するまでポータルを開き続ける。タイムアウトはない。
  // ブロッキングで実行するとloop()が実行されず、電源ボタンをロックしているため
  // 設定モード中に電源を切る手段がなくなる。非ブロッキングで独自にループを実行し、
  // ここでも電源OFFの確認ダイアログを受け付ける。
  wm.setConfigPortalBlocking(false);
  wm.startConfigPortal(SETUP_AP_SSID, SETUP_AP_PASS);

  bool prompting = false;
  while (!wm.process()) {
    M5.update();
    // 設定中に設定モードのダイアログを重ねて表示しない
    bool now = confirmTick(false);
    if (prompting && !now)
      // ダイアログを閉じたら設定画面に戻す
      drawSetupScreen();
    prompting = now;
    uiPump();
    delay(10);
  }
  ESP.restart();
}

// ---------- setup / loop ----------
void setup() {
  auto cfg = M5.config();
  // 電源ボタンの割り込みフラグであるPM1のIRQ_STATUS3は、ファームウェアで読み出してクリアする。
  // M5Unifiedに先に読み出されないよう、M5.BtnPWRを無効にする
  cfg.pmic_button = false;
  M5.begin(cfg);
  M5.Display.setRotation(1);
  // 設定ポータルより先に画面を使用できるようにする
  uiBegin();
  M5.Speaker.begin();
  M5.Speaker.setVolume(SPK_VOLUME);
  Serial.begin(115200);

  // 電源ボタンを押すだけでは電源が切れない状態にする。設定は揮発性のため起動ごとに行う
  g_pm1Mutex = xSemaphoreCreateMutex();
  lockPowerButton();
  // ボタンの監視はloopから分離する。MQTTのTLS接続などでloopが数秒
  // ブロックすると、ポーリングではダブルクリックを検出できないため
  xTaskCreatePinnedToCore(powerButtonTask, "pwrbtn", 3072, nullptr, 2, nullptr,
                          0);

  // MQTTのホストが未設定か、Aボタンを長押しして起動された場合は
  // SoftAPの設定ポータルを開く。保存後に再起動するため、この呼び出しからは戻らない
  bool configured = loadConfig();
  if (!configured || setupButtonHeld()) {
    runConfigPortal();
  }

  T_COMMAND = String("eager-alarm/") + g_cfg.deviceId + "/command";
  T_ALARMS = String("eager-alarm/") + g_cfg.deviceId + "/alarms";
  T_STATUS = String("eager-alarm/") + g_cfg.deviceId + "/status";
  T_RINGING = String("eager-alarm/") + g_cfg.deviceId + "/ringing_status";

  g_prefs.begin("eager-alarm", false);
  loadState();

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  // WiFiManagerが保存したSSIDとパスワードで接続する
  WiFi.begin();

  configTzTime(TZ_INFO, NTP1, NTP2);

#if USE_CERT_BUNDLE
  g_net.setCACertBundle(rootca_crt_bundle_start,
                        rootca_crt_bundle_end - rootca_crt_bundle_start);
#else
  g_net.setInsecure();
#endif

  // 既定値のままでは接続失敗時に数十秒ブロックし、その間loopが停止する
  // TLSハンドシェイクのタイムアウト。単位は秒
  g_net.setHandshakeTimeout(5);
  // MQTTの応答待ちのタイムアウト。単位は秒
  g_mqtt.setSocketTimeout(5);

  g_mqtt.setServer(g_cfg.mqttHost.c_str(), g_cfg.mqttPort);
  g_mqtt.setCallback(mqttCallback);
  // listの応答が256バイトを超えるため必須
  g_mqtt.setBufferSize(4096);
  g_mqtt.setKeepAlive(15);

  // ここではスケジュールを計算しない。起動直後の時刻は1970年で意味がないため、
  // 時刻が確定してからloop()で一度だけ計算する
}

void loop() {
  M5.update();

  // loopが長時間停止すると、ボタン操作もダイアログの更新も遅れる。原因の調査用
  static uint32_t lastLoopMs = 0;
  uint32_t nowMs = millis();
  if (lastLoopMs && nowMs - lastLoopMs > 500)
    Serial.printf("[loop] %lums 停止していました\n",
                  (unsigned long)(nowMs - lastLoopMs));
  lastLoopMs = nowMs;

  // 時刻が確定した時点で一度だけスケジュールを計算し、
  // 再起動前の鳴動状態もここで判定する。どちらも正しい現在時刻が必要
  if (!g_scheduleReady && timeIsSynced()) {
    rescheduleAll(time(nullptr));
    restoreRinging();
    g_scheduleReady = true;
  }

  // 監視タスクで検出した電源ボタンのダブルクリックと、BtnBの長押しは、どちらも
  // 確認ダイアログを経由する。
  // 本体のボタンでは鳴動を停止できない。stopとpauseはMQTTでのみ受け付ける。
  // BtnAは確認ダイアログの承認に、BtnBは長押しによる設定モードの要求にだけ使用する
  confirmTick(true);

  ensureWifi();
  ensureMqtt();
  g_mqtt.loop();

  while (!g_pending.empty()) {
    String cmd = g_pending.front();
    g_pending.erase(g_pending.begin());
    handleCommand(cmd);
  }

  checkSchedule();
  ringTick();

  // 鳴動中は電源ボタンを完全に無効化する。鳴動が長引いた場合は予防措置として解除する
  static uint32_t hardLockSince = 0;
  if (!anyRinging()) {
    hardLockSince = 0;
    setPowerButtonHardLock(false);
  } else if (hardLockSince == 0) {
    hardLockSince = millis();
    setPowerButtonHardLock(true);
  } else if (g_hardLocked && millis() - hardLockSince >= RING_LOCK_MAX_MS) {
    Serial.println("[power] 鳴動が長引いたので鳴動中ロックを解除します");
    setPowerButtonHardLock(false);
  }
  feedPowerWatchdog();

  drawUi();
  uiPump();
}
