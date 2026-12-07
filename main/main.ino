/*
 * eager-alarm-edge for M5StickS3
 * -------------------------------------------------------------------------
 * hiragi-dev/eager-alarm-edge (Rust / Raspberry Pi) の MQTT API v2 を
 * M5StickS3 (ESP32-S3) 上に移植したもの。
 *
 *   - MQTT over TLS で eager-alarm/<device_id>/command を購読
 *   - add / edit / delete / list / pause / stop / status / ringing_status
 *   - 曜日繰り返しアラーム (time + days_of_week + is_enabled + stop_method_id)
 *   - 鳴動は内蔵スピーカー (ES8311 + AW8737) で1秒ごとにビープ
 *   - アラーム設定と鳴動状態は NVS に保存し、再起動後に復元 (alarms.json 相当)
 *
 * 必要なもの:
 *   ボードマネージャ  M5Stack >= 3.2.5 / ボード = M5StickS3
 *   ライブラリ        M5Unified >= 0.2.12, M5GFX >= 0.2.18,
 *                     PubSubClient (knolleary), ArduinoJson >= 7.0,
 *                     WiFiManager (tzapu) >= 2.0.17
 *
 * 初期設定:
 *   シークレットはビルドに含まれない。未設定で起動すると本体が
 *   SoftAP (SSID: OneAlarm-Setup / パスワード: onealarm) を立てるので、
 *   スマホ等で接続し http://192.168.4.1 の設定ページから
 *   WiFi / MQTT ホスト / ユーザー / パスワード / Device ID を入力する。
 *   値は NVS に保存され、以降は通常起動する。
 *   Aボタンを押しながら電源投入 (約2秒保持) で設定ページを再度開ける。
 *   通常画面からは Bボタンを3秒長押し → 確認ダイアログ → Aボタンで承認、でも入れる
 *   (アラーム鳴動中は誤操作防止のため受け付けない)。
 *
 * 電源:
 *   電源ボタン単独では電源が切れない (PM1 のレジスタでシングルクリック=リセット、
 *   ダブルクリック=電源OFF を無効化している)。電源を切るには電源ボタンを
 *   ダブルクリックして確認ダイアログを出し、Aボタンで承認する。
 *   Bボタンまたは10秒放置でキャンセル。
 *   書き換え不能にならないよう、電源ボタン長押しのダウンロードモードは残してある。
 *   ただしアラーム鳴動中だけは電源ボタンを完全に殺す (ダウンロードモードも封鎖し、
 *   ダブルクリックの確認ダイアログも出さない)。塞いだままフリーズすると
 *   復旧できなくなるので、PM1 のウォッチドッグを併用して loop が 60 秒止まったら
 *   PM1 側からリセットさせる。鳴動が 30 分続いた場合も保険でロックを解除する。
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
#include "src/ui/ui.h" // 画面の中身。sim/ のシミュレーターと共通

// ===================== ユーザー設定 =====================
// WiFi / MQTT の資格情報はビルドに焼き込まず、SoftAP の設定ページから
// NVS (namespace "config") に保存する。WiFi の SSID/パスワードは
// WiFiManager が ESP32 の WiFi 設定領域に永続化する。
static const char *SETUP_AP_SSID = "OneAlarm-Setup";
static const char *SETUP_AP_PASS = "onealarm"; // 設定ページの覗き見防止 (8文字以上必須)

struct AppConfig {
  String mqttHost;          // 例: xxxx.s1.eu.hivemq.cloud
  uint16_t mqttPort = 8883; // MQTT over TLS
  String mqttUser;
  String mqttPass;
  String deviceId = "sticks3"; // トピックの {device_id}。Pi と同時に動かすなら別の値に
};
static AppConfig g_cfg;

// タイムゾーン (POSIX TZ 形式)。JST は "JST-9"
static const char *TZ_INFO = "JST-9";
static const char *NTP1 = "ntp.nict.jp";
static const char *NTP2 = "pool.ntp.org";

// スピーカー音量。バッテリー駆動時は 75% 未満推奨 (=190 以下)
static const uint8_t SPK_VOLUME = 150;

// 再起動時に鳴動状態を復元する猶予 (秒)。
// 電源断の直前に鳴っていたアラームは、鳴り始めからこの秒数以内なら復帰後も鳴り続ける
// (瞬断で目覚ましが黙ってしまうのを防ぐため)。これを超えたものは「もう時間が過ぎた
// アラーム」とみなして復元せず、次回の予定に回す。
// 0 にすると鳴動状態を一切復元しない (Rust 版は無条件に復元する)。
static const time_t RINGING_RESUME_GRACE_SEC = 300; // 5 分

// 1 = ESP32 内蔵のルート証明書バンドルで検証 (推奨)
// 0 = 証明書検証なし (動作確認用。本番では使わない)
#define USE_CERT_BUNDLE 1
#if USE_CERT_BUNDLE
extern const uint8_t
    rootca_crt_bundle_start[] asm("_binary_x509_crt_bundle_start");
extern const uint8_t rootca_crt_bundle_end[] asm("_binary_x509_crt_bundle_end");
#endif
// =======================================================

// ---------- アラームモデル ----------
struct Alarm {
  String id; // UUID v4
  uint8_t hour = 0;
  uint8_t minute = 0;
  uint8_t days = 0; // bit n = tm_wday n (bit0=Sun ... bit6=Sat)
  bool enabled = true;
  bool hasStopMethod = false;
  String stopMethodId; // hasStopMethod == false なら null 扱い

  time_t nextWakeup = 0; // 0 = スケジュールなし
  bool ringing = false;
  time_t ringingSince = 0; // 鳴り始めた予定時刻 (ringing == false なら 0)
 
  bool isNfcEnabled; // NFCを使った二要素認証のアラームかどうか
  bool isNfcVerified; // NFC認証が成功したかどうか
};

static std::vector<Alarm> g_alarms;

// NVS から読んだ鳴動状態の復元待ち。時刻が確定してから restoreRinging()
// で判定する
struct RingRestore {
  String id;
  time_t since;
};
static std::vector<RingRestore> g_ringRestore;

// NTP 同期後のスケジュール組み直しが済んだか。済むまでアラームは発火させない
static bool g_scheduleReady = false;

// pause によるミュート期間 (Rust の MuteStatus 相当)
static bool g_muteActive = false;
static uint32_t g_muteUntilMs = 0;

// 電源ボタン (M5PM1) の制御。
// M5StickS3 の電源ボタンは ESP32-S3 ではなく PMIC (M5PM1) 側のハードが処理する
// ため、ファームウェア側でボタンを無視しても電源は落ちてしまう。PM1 のレジスタで
// 「シングルクリック=リセット」「ダブルクリック=電源OFF」を無効化し、ダブルクリックは
// 割り込みフラグとしてだけ受け取って、UI の確認ダイアログ経由でのみ電源を切る。
// 長押し→ダウンロードモード (DL_LOCK) はあえて塞がない。塞ぐと書き換え不能になる。
static const uint8_t PM1_REG_IRQ_STATUS3 = 0x42; // [2]ダブル [1]ウェイク [0]シングル。0 書き込みでクリア
static const uint8_t PM1_REG_BTN_STATUS = 0x48; // [7] BTN_FLAG (読むと自動クリア) [0] BTN_STATE
static const uint8_t PM1_REG_BTN_CFG_1 = 0x49;  // [7] DL_LOCK [0] SINGLE_RST_DIS
static const uint8_t PM1_REG_BTN_CFG_2 = 0x4A;  // [0] DOUBLE_OFF_DIS
static const uint8_t PM1_BTN_FLAG = 1 << 7;
static const uint8_t PM1_BTN_STATE = 1 << 0;
static const uint8_t PM1_SINGLE_RST_DIS = 1 << 0;
static const uint8_t PM1_DOUBLE_OFF_DIS = 1 << 0;
static const uint8_t PM1_BTN_CFG1_DL_LOCK = 1 << 7; // 立てるとDLモード封鎖
static const uint8_t PM1_REG_WDT_CNT = 0x0A;   // ウォッチドッグ残り秒数。0 = 無効
static const uint8_t PM1_REG_WDT_KEY = 0x0B;   // 0xA5 を書いて餌やり
static const uint8_t PM1_WDT_FEED_KEY = 0xA5;

// 鳴動中は電源ボタンを完全に殺す (ダウンロードモードへの移行も塞ぐ)。
// 塞いだままフリーズすると復旧手段がバッテリー放電待ちしか無くなるので、
// PM1 のウォッチドッグを必ずセットで動かし、loop が止まったら PM1 側から
// リセットさせる。鳴動状態は NVS に残るので、復帰後もアラームは鳴り続ける。
static const uint8_t RING_LOCK_WDT_SEC = 60;
// 鳴りっぱなしでも、この時間を超えたらロックを解除する (最後の保険)
static const uint32_t RING_LOCK_MAX_MS = 30UL * 60UL * 1000UL;

// ダブルクリックの判定は PM1 に任せず自前で行う (理由は powerButtonDoubleClicked のコメント)
static const uint32_t PM1_DOUBLE_WINDOW_MS = 800; // この間隔以内の2回押しをダブルクリックとみなす
static const uint32_t PM1_DEBOUNCE_MS = 120;      // これ未満の間隔はチャタリング扱い

// 確認ダイアログを出しておく時間 (ミリ秒)。無操作ならキャンセル扱い
static const uint32_t CONFIRM_TIMEOUT_MS = 10000;
// BtnB をこの時間押し続けると設定モードの確認ダイアログを出す
static const uint32_t SETUP_HOLD_MS = 3000;

// 確認ダイアログの種類。CONFIRM_NONE = 非表示
enum confirm_t : uint8_t {
  CONFIRM_NONE = 0,
  CONFIRM_POWEROFF,
  CONFIRM_SETUP,
};
static confirm_t g_confirm = CONFIRM_NONE;
static uint32_t g_confirmUntil = 0; // ダイアログの期限 (millis)

// 監視タスクから loop への受け渡し
static volatile bool g_powerOffRequested = false;
static volatile bool g_setupRequested = false;
// ダイアログの承認用。loop が詰まっていても押下を取りこぼさないよう
// タスク側でもエッジを拾う
static volatile bool g_btnAEdge = false;

// M5StickS3 の本体ボタン。押下で Low。M5.update() は loop が詰まると呼ばれず
// 長押しを取りこぼすので、監視タスクでは GPIO を直接読む
static const uint8_t BTN_A_GPIO = 11;
static const uint8_t BTN_B_GPIO = 12;
// PM1 の I2C アクセスを監視タスクと loop で排他する
static SemaphoreHandle_t g_pm1Mutex = nullptr;

static WiFiClientSecure g_net;
static PubSubClient g_mqtt(g_net);
static Preferences g_prefs;

static String T_COMMAND, T_ALARMS, T_STATUS, T_RINGING;

// callback 内では publish せず、ここに積んで loop() で処理する
static std::vector<String> g_pending;

// ---------- ユーティリティ ----------
static const char *WD_NAMES[7] = {"Sun", "Mon", "Tue", "Wed",
                                  "Thu", "Fri", "Sat"};
static const int WD_ORDER[7] = {1, 2, 3, 4, 5, 6, 0}; // 出力は Mon..Sun 順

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
  return time(nullptr) > 1700000000; // 2023-11 以降なら同期済みとみなす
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
 * 次の発火時刻を求める。Rust 版 Alarm::next_wakeup_from と同じ挙動:
 *   - 無効 or 曜日が空なら発火しない
 *   - 1秒の猶予を持たせ、わずかに過去の時刻は "今すぐ発火" とみなす
 *   - その場合の発火時刻は from (=now) 側に丸める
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

    time_t c = mktime(&cand); // ここで日付が正規化される
    if (c == (time_t)-1)
      continue;

    struct tm norm;
    localtime_r(&c, &norm);
    if ((a.days & (1 << norm.tm_wday)) == 0)
      continue;

    if (c + 1 > from) { // candidate + tolerance > now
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

// ---------- 永続化 (Rust の alarms.json 相当 / NVS に保存) ----------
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
  // 鳴動中のアラームは「いつ鳴り始めたか」も残す (再起動時の復元判定に使う)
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
  g_prefs.putString("state", out); // NVS の文字列上限に注意 (~4000 バイト)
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

  // 終了時に鳴動中だったアラーム。ここでは ringing を立てない:
  // NTP 同期前は「もう時間が過ぎたアラームか」を判定できないため、
  // 時刻が確定してから restoreRinging() で判断する
  for (JsonObjectConst o : doc["ringing"].as<JsonArrayConst>()) {
    const char *id = o["id"];
    if (!id)
      continue;
    g_ringRestore.push_back({String(id), (time_t)(o["since"] | (int64_t)0)});
  }
}

/*
 * 再起動前に鳴っていたアラームの鳴動を復元する。時計が確定してから一度だけ呼ぶこと。
 * Rust 版 (with_ringer_and_store) は ringing_ids を無条件に start_ringing
 * するが、 こちらは鳴り始めから RINGING_RESUME_GRACE_SEC
 * 以内のものだけを復元する。
 * 電源が落ちている間に時刻が過ぎてしまったアラームは起動直後に鳴り出さず、
 * 次回の予定 (computeNextWakeup) に回る。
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
      a.isNfcVerified = false; // 停止時に NFC 認証をリセットする
      a.ringingSince = 0;
      stopped.push_back(a.id);
    }
  }

  // 今止めたアラームだけ +2 秒を起点にして、猶予1秒以内での即再発火を防ぐ。
  // 待機中だったアラームは now を起点に通常どおり組み直す。
  time_t now = time(nullptr);
  for (auto &a : g_alarms) {
    bool wasRinging =
        std::find(stopped.begin(), stopped.end(), a.id) != stopped.end();
    a.nextWakeup = computeNextWakeup(a, wasRinging ? now + 2 : now);
  }
  persistState();
}

// アラーム1件を JSON から組み立てる (add / edit 共通)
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

// 鳴動中のアラームに、NFC 必須なのに未認証のものが 1 つでも混ざっていないか。
// 「最初に見つかった鳴動中のアラーム」だけを見ると、NFC なしのアラームが先に
// ヒットしたときに NFC 必須のアラームを素通りで黙らせられてしまう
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
      *old = a; // 全置換 (フィールドのマージはしない)
    } else {
      g_alarms.push_back(a); // Rust 版と同じく未知の id なら新規作成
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

    // 鳴っているアラームのどれか 1 つでも NFC 未認証なら pause させない
    if (nfcGateBlocking()) {
      Serial.printf("[cmd] pause failed: NFC認証が必要なアラームです\n");
      return;
    }

    uint32_t ms = doc["duration_ms"] | 0;
    g_muteUntilMs = millis() + ms; // 上書き。積み上げない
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

    // pause と同じく、鳴っているアラームを全部見て判定する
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
  WiFi.begin(); // 永続化済みの資格情報で再接続
}

// 接続失敗時のリトライ間隔。connect() は TLS ハンドシェイクで数秒ブロックし、
// その間 loop が止まってボタン操作を受け付けられなくなる。失敗が続く間は
// 間隔を倍々に伸ばして、詰まる時間の割合を下げる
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
    // PubSubClient は QoS 0/1 のみ。Rust 版の QoS2 購読とはここが異なる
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
  // NTP 同期前に組んだ nextWakeup は 1970 年基準ででたらめなので、
  // 同期後の組み直しが済むまでは絶対に発火させない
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
    // 発火後は +2 秒を起点に次回を計算する (同日再発火の防止)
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

// ---------- 電源ボタン (M5PM1) ----------
static bool pm1Available() {
  return M5.Power.getType() == m5::Power_Class::pmic_t::pmic_m5pm1;
}

// PM1 は監視タスクと loop の両方から触るので I2C を排他する
static bool pm1Lock() {
  return g_pm1Mutex && xSemaphoreTake(g_pm1Mutex, pdMS_TO_TICKS(1000)) == pdTRUE;
}
static void pm1Unlock() {
  if (g_pm1Mutex)
    xSemaphoreGive(g_pm1Mutex);
}

// PM1 のボタン設定を書き換えて、ボタン単独では電源が切れないようにする。
// この設定は揮発性で、PM1 のリセット/シャットダウンで既定値に戻るため毎回 setup() で呼ぶ。
static bool lockPowerButton() {
  if (!pm1Available()) {
    Serial.println("[power] M5PM1 が見つからない。電源ボタンをロックできません");
    return false;
  }
  if (!pm1Lock())
    return false;
  auto &pm1 = M5.Power.M5pm1;

  uint8_t cfg1 = pm1.readRegister8(PM1_REG_BTN_CFG_1);
  cfg1 |= PM1_SINGLE_RST_DIS;    // シングルクリックリセット無効
  cfg1 &= ~PM1_BTN_CFG1_DL_LOCK; // 長押し→ダウンロードモードは残す (唯一の復旧経路)
  bool ok = pm1.writeRegister8(PM1_REG_BTN_CFG_1, cfg1);
  ok &= pm1.bitOn(PM1_REG_BTN_CFG_2, PM1_DOUBLE_OFF_DIS); // ダブルクリック電源OFF無効

  pm1.writeRegister8(PM1_REG_WDT_CNT, 0);       // 前回の鳴動中ロックを引きずらない
  pm1.writeRegister8(PM1_REG_IRQ_STATUS3, 0x00); // 起動前に溜まったフラグは捨てる
  Serial.printf("[power] 電源ボタンロック: %s (cfg1=0x%02X cfg2=0x%02X)\n",
                ok ? "OK" : "FAILED", pm1.readRegister8(PM1_REG_BTN_CFG_1),
                pm1.readRegister8(PM1_REG_BTN_CFG_2));
  pm1Unlock();
  return ok;
}

// 鳴動中の強化ロック。DL_LOCK を立ててダウンロードモードも塞ぐ。
// 単体で使ってはいけない。必ずウォッチドッグとセットで on/off する。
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
    // DL_LOCK より後に仕掛ける。餌やりが止まれば PM1 がリセットしてくれる
    pm1.writeRegister8(PM1_REG_WDT_CNT, RING_LOCK_WDT_SEC);
  } else {
    pm1.writeRegister8(PM1_REG_WDT_CNT, 0); // 先に犬を黙らせてから
    cfg1 &= ~PM1_BTN_CFG1_DL_LOCK;
    pm1.writeRegister8(PM1_REG_BTN_CFG_1, cfg1);
  }
  pm1Unlock();
  g_hardLocked = lock;
  Serial.printf("[power] 鳴動中ロック: %s\n",
                lock ? "ON (DLモード封鎖 + WDT)" : "OFF");
}

// ウォッチドッグの餌やり。ロック中だけ、1 秒に 1 回で足りる。
// これを止めると RING_LOCK_WDT_SEC 後に PM1 がリセットをかける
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
// SINGLE_RST_DIS / DOUBLE_OFF_DIS を立てると、PM1 はクリック判定そのものを
// やめてしまい、割り込みフラグ (IRQ_STATUS3) にも CLICK / DOUBLE は立たなくなる
// (実機では押しても WAKE の 0x02 しか出ない)。そのため PM1 のダブルクリック判定は
// 使えず、BTN_STATUS の押下状態を直接ポーリングして間隔から自前で判定する。
//
// これを loop でやると、MQTT の TLS 接続などで loop が数秒ブロックしたときに
// 押下を丸ごと取りこぼす。20ms 周期の専用タスクに切り出して、loop の詰まりから
// 独立させている。
//
// なお M5.update() が IRQ_STATUS3 を読んで消してしまわないよう、setup() で
// cfg.pmic_button = false にしてある (M5.BtnPWR は使えなくなる)。
static void powerButtonTask(void *) {
  bool lastPressed = false;
  uint32_t lastClickMs = 0;
  uint32_t btnBSince = 0;
  bool btnBHoldFired = false;
  bool lastBtnA = false;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(20));

    // BtnA の押下エッジ。確認ダイアログの承認に使う
    bool btnA = digitalRead(BTN_A_GPIO) == LOW;
    if (btnA && !lastBtnA)
      g_btnAEdge = true;
    lastBtnA = btnA;

    // BtnB の長押し = 設定モード要求。短押しには何も割り当てていない
    if (digitalRead(BTN_B_GPIO) == LOW) {
      uint32_t now = millis();
      if (btnBSince == 0) {
        btnBSince = now;
      } else if (!btnBHoldFired && now - btnBSince >= SETUP_HOLD_MS) {
        btnBHoldFired = true; // 押しっぱなしでも 1 回だけ
        g_setupRequested = true;
        Serial.println("[setup] BtnB 長押しを検出");
      }
    } else {
      btnBSince = 0;
      btnBHoldFired = false;
    }

    if (!pm1Available() || !pm1Lock())
      continue;
    // BTN_FLAG (前回読んでから押された記録) は BTN_STATE より先に立つらしく、
    // 併用すると 1 回の押下が「FLAG のエッジ」と「STATE の立ち上がり」で
    // 二重に数えられる (実機で 192ms 差の 2 クリックになった)。STATE だけを見る。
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
      continue; // チャタリング。クリックとして数えない

    if (lastClickMs != 0 && gap <= PM1_DOUBLE_WINDOW_MS) {
      lastClickMs = 0; // 成立したら起点を捨てて 3 回目を 2 回目扱いしない
      g_powerOffRequested = true;
      Serial.printf("[power] 電源ボタン ダブルクリック (gap=%lums)\n",
                    (unsigned long)gap);
    } else {
      lastClickMs = now;
    }
  }
}

// 確認済みの電源OFF。ここからは戻らない
static void powerOffConfirmed() {
  Serial.println("[power] 確認済み。電源を切ります");
  persistState(); // 鳴動中のアラームも含めて保存してから落とす
  M5.Speaker.stop();
  M5.Display.fillScreen(TFT_BLACK);
  if (pm1Lock()) {
    M5.Power.powerOff();
    pm1Unlock();
  }
  delay(3000);
  ESP.restart(); // powerOff が効かなかった場合の保険
}

// ---------- LVGL (画面の中身は src/ui/ui.c。sim/ のシミュレーターと共通) ----------
static const uint32_t LV_BUF_LINES = 30;
static uint16_t g_lvBuf[UI_WIDTH * LV_BUF_LINES];

static uint32_t lvTickMs() { return millis(); }

static void lvFlush(lv_display_t *disp, const lv_area_t *a, uint8_t *px) {
  // LVGL の RGB565 はリトルエンディアンそのままなので rgb565_t として渡す
  M5.Display.pushImage(a->x1, a->y1, lv_area_get_width(a),
                       lv_area_get_height(a), (const lgfx::rgb565_t *)px);
  lv_display_flush_ready(disp);
}

// M5.begin と setRotation のあとに 1 回だけ呼ぶ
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

// LVGL に描画させる。loop と設定ポータルの両方から毎周回呼ぶ
static void uiPump() { lv_timer_handler(); }

// 確認ダイアログ (電源OFF / 設定モード)。BtnA=承認 / BtnB=キャンセル / 放置でキャンセル。
// 設定ポータル中でも出せる。loop が TLS 接続などで止まっても表示が遅れないよう、
// その場で描画まで済ませる。full は互換のため残しているだけで使わない。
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

static void runConfigPortal(); // 承認されたらここに入る (戻らない)

// 確認ダイアログの状態を進める。表示中は true を返す。
// true から false に変わった直後は、呼び出し側が自分の画面を描き直すこと。
// 通常運転 (loop) と設定ポータルの両方から呼ぶ。allowSetup=false なら
// 設定モードのダイアログは開かない (設定ポータル中に重ねて開かないため)。
static bool confirmTick(bool allowSetup) {
  static int32_t lastShownSec = -1;

  if (g_confirm == CONFIRM_NONE) {
    confirm_t open = CONFIRM_NONE;
    if (g_powerOffRequested) {
      // 鳴動中は電源ボタンからは何もさせない
      if (anyRinging()) {
        Serial.println("[power] 鳴動中は電源を切れません");
      } else {
        open = CONFIRM_POWEROFF;
      }
    } else if (allowSetup && g_setupRequested) {
      // 鳴動中に設定モードへ入ると止められなくなるので受け付けない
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
    g_btnAEdge = false; // 開く前の押下を承認と誤解しない
    lastShownSec = -1;
    drawConfirmPrompt(true);
    Serial.printf("[ui] 確認ダイアログ: %s\n",
                  open == CONFIRM_POWEROFF ? "POWER OFF" : "SETUP MODE");
    return true;
  }

  g_powerOffRequested = false; // 表示中に来た要求は捨てる
  g_setupRequested = false;

  // 表示中にアラームが鳴り出したら電源OFFの確認は取り下げる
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
      powerOffConfirmed(); // 戻らない
    else
      runConfigPortal(); // 戻らない
  }
  if (M5.BtnB.wasPressed() || (int32_t)(millis() - g_confirmUntil) >= 0) {
    g_confirm = CONFIRM_NONE;
    return false;
  }

  int32_t sec = ((int32_t)(g_confirmUntil - millis()) + 999) / 1000;
  if (sec != lastShownSec) {
    lastShownSec = sec;
    drawConfirmPrompt(false); // カウントダウンの行だけ更新
  }
  return true;
}

static void drawUi() {
  static uint32_t last = 0;
  static bool lastPrompt = false;
  // ダイアログの開閉だけは 500ms の間引きを飛ばして即座に描く
  bool prompt = g_confirm != CONFIRM_NONE;
  if (millis() - last < 500 && prompt == lastPrompt)
    return;
  last = millis();
  lastPrompt = prompt;

  if (prompt)
    return; // ダイアログは confirmTick() が描く

  // 表示に要る値だけ集めて ui.c に渡す。見た目の調整は ui.c 側でやる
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

// ---------- 設定 (NVS / SoftAP 設定ポータル) ----------
static bool loadConfig() {
  Preferences p;
  p.begin("config", false);
  g_cfg.mqttHost = p.getString("mqtt_host", "");
  g_cfg.mqttPort = p.getUShort("mqtt_port", 8883);
  g_cfg.mqttUser = p.getString("mqtt_user", "");
  g_cfg.mqttPass = p.getString("mqtt_pass", "");
  g_cfg.deviceId = p.getString("device_id", "sticks3");
  p.end();
  return g_cfg.mqttHost.length() > 0; // ホスト未設定なら初期設定が必要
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

// M5.begin 直後に呼ぶ。Aボタンが約2秒押され続けていたら true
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

// 設定ポータルを開き、保存後に再起動する (この関数からは戻らない)。
// setup() からだけでなく、通常運転中に BtnB 長押しから呼ばれることもある。
static void runConfigPortal() {
  M5.Speaker.stop();     // 鳴動中に呼ばれた場合に備える
  g_mqtt.disconnect();   // AP モードに移る前に切っておく
  drawSetupScreen();

  WiFiManager wm;
  char portBuf[6];
  snprintf(portBuf, sizeof(portBuf), "%u", g_cfg.mqttPort);
  WiFiManagerParameter pHost("mqtt_host", "MQTT Host", g_cfg.mqttHost.c_str(),
                             128);
  WiFiManagerParameter pPort("mqtt_port", "MQTT Port (TLS)", portBuf, 5);
  WiFiManagerParameter pUser("mqtt_user", "MQTT User", g_cfg.mqttUser.c_str(),
                             64);
  // パスワードは設定ページに現在値を出さない。空欄なら現在値を維持する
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

  // WiFi 接続に成功するまでポータルを開き続ける (タイムアウトなし)。
  // ブロッキングで回すと loop() が動かず、電源ボタンをロックしてあるせいで
  // 設定モード中に電源を切る手段が無くなる。非ブロッキングで自前で回し、
  // ここでも電源OFF確認ダイアログを受け付ける。
  wm.setConfigPortalBlocking(false);
  wm.startConfigPortal(SETUP_AP_SSID, SETUP_AP_PASS);

  bool prompting = false;
  while (!wm.process()) {
    M5.update();
    bool now = confirmTick(false); // 設定中に設定モードを重ねて開かない
    if (prompting && !now)
      drawSetupScreen(); // ダイアログを閉じたら設定画面に戻す
    prompting = now;
    uiPump();
    delay(10);
  }
  ESP.restart();
}

// ---------- setup / loop ----------
void setup() {
  auto cfg = M5.config();
  // 電源ボタンの割り込みフラグ (PM1 の IRQ_STATUS3) は自前で読んで消すので、
  // M5Unified 側に先に読み取られないよう M5.BtnPWR は無効にする
  cfg.pmic_button = false;
  M5.begin(cfg);
  M5.Display.setRotation(1);
  uiBegin(); // 設定ポータルより先に画面を使えるようにしておく
  M5.Speaker.begin();
  M5.Speaker.setVolume(SPK_VOLUME);
  Serial.begin(115200);

  // 電源ボタン単独では電源が切れない状態にする (揮発性なので起動ごとに設定)
  g_pm1Mutex = xSemaphoreCreateMutex();
  lockPowerButton();
  // ボタン監視は loop から切り離す。MQTT の TLS 接続などで loop が数秒
  // ブロックすると、ポーリングではダブルクリックを取りこぼすため
  xTaskCreatePinnedToCore(powerButtonTask, "pwrbtn", 3072, nullptr, 2, nullptr,
                          0);

  // 未設定 (MQTT ホストが空) か、Aボタン長押しで起動された場合は
  // SoftAP の設定ポータルを開く (保存後に再起動するため戻らない)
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
  WiFi.begin(); // WiFiManager が永続化した SSID/パスワードで接続

  configTzTime(TZ_INFO, NTP1, NTP2);

#if USE_CERT_BUNDLE
  g_net.setCACertBundle(rootca_crt_bundle_start,
                        rootca_crt_bundle_end - rootca_crt_bundle_start);
#else
  g_net.setInsecure();
#endif

  // 既定のままだと接続失敗時に数十秒ブロックし、その間 loop が止まる
  g_net.setHandshakeTimeout(5); // TLS ハンドシェイク (秒)
  g_mqtt.setSocketTimeout(5);   // MQTT の応答待ち (秒)

  g_mqtt.setServer(g_cfg.mqttHost.c_str(), g_cfg.mqttPort);
  g_mqtt.setCallback(mqttCallback);
  g_mqtt.setBufferSize(4096); // list の応答が 256 バイトを超えるため必須
  g_mqtt.setKeepAlive(15);

  // ここではスケジュールを組まない。起動直後の時刻は 1970 年で意味がないため、
  // 時計が確定してから loop() で一度だけ組む
}

void loop() {
  M5.update();

  // loop が長く止まるとボタン操作もダイアログの更新も遅れる。原因追跡用
  static uint32_t lastLoopMs = 0;
  uint32_t nowMs = millis();
  if (lastLoopMs && nowMs - lastLoopMs > 500)
    Serial.printf("[loop] %lums 停止していました\n",
                  (unsigned long)(nowMs - lastLoopMs));
  lastLoopMs = nowMs;

  // 時計が確定したタイミングで一度だけスケジュールを組み、
  // 再起動前の鳴動状態もここで判定する (どちらも正しい現在時刻が要る)
  if (!g_scheduleReady && timeIsSynced()) {
    rescheduleAll(time(nullptr));
    restoreRinging();
    g_scheduleReady = true;
  }

  // 電源ボタンのダブルクリック (監視タスクが検出) と BtnB 長押しは、どちらも
  // 確認ダイアログを経由する
  // 本体ボタンからは鳴動を止められない。stop / pause は MQTT だけで受け付ける。
  // BtnA は確認ダイアログの承認、BtnB は長押しで設定モードにだけ使う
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

  // 鳴動中は電源ボタンを完全に殺す。長引いた場合は保険として解除する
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
