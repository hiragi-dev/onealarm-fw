/*
 * アラームのロジック。ハードウェアに依存しない処理だけを置く。
 * 実機ではmain.inoから使用し、Macではtest/のテストから使用する。
 *
 * 現在時刻、保存、送信、IDの生成はAlarmCorePortから受け取る。
 * このファイルからはArduinoのAPIを呼び出さない。
 */
#pragma once

#include <stdint.h>
#include <time.h>

#include <string>
#include <vector>

namespace core {

// 再起動時に鳴動状態を復元する猶予の秒数。
// 電源が切れる直前に鳴動していたアラームは、鳴動開始からこの秒数以内であれば復帰後も鳴動を続ける。
// 瞬間的な停電で目覚ましが停止するのを防ぐため。この秒数を超えたものは時刻を過ぎたアラームとみなし、
// 復元せずに次回の予定に回す。
// 0にすると鳴動状態を一切復元しない。Rust版は無条件に復元する。
// 300秒は5分
static const time_t RINGING_RESUME_GRACE_SEC = 300;

struct Alarm {
  // UUID v4
  std::string id;
  uint8_t hour = 0;
  uint8_t minute = 0;
  // ビットnがtm_wdayのnに対応する。bit0が日曜、bit6が土曜
  uint8_t days = 0;
  bool enabled = true;
  bool hasStopMethod = false;
  // hasStopMethodがfalseの場合はnullとして扱う
  std::string stopMethodId;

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

// 送信先のトピックの種類
enum class Topic : uint8_t {
  Alarms,
  Status,
  Ringing,
};

// ロジックから外部への出口。実機ではMQTTとNVSとSerialにつなぎ、テストでは記録用の実装に差し替える
class AlarmCorePort {
public:
  virtual ~AlarmCorePort() = default;
  virtual void publish(Topic topic, const std::string &payload) = 0;
  // 保存するJSON文字列を受け取る。NVSの文字列の上限は約4000バイト
  virtual void persist(const std::string &state) = 0;
  virtual std::string newId() = 0;
  virtual void log(const std::string &line) = 0;
};

// 曜日名から0が日曜のtm_wdayを返す。不明な名前は-1
int wdayFromName(const char *s);
extern const char *const WD_NAMES[7];

/*
 * 次の発火時刻を求める。Rust版のAlarm::next_wakeup_fromと同じ動作:
 *   - 無効、または曜日が空なら発火しない
 *   - 1秒の猶予を設け、わずかに過去の時刻は直ちに発火する時刻とみなす
 *   - その場合の発火時刻は、fromに渡された現在時刻に丸める
 */
time_t computeNextWakeup(const Alarm &a, time_t from);

class AlarmCore {
public:
  explicit AlarmCore(AlarmCorePort &port) : port_(port) {}

  // 起動時にNVSの保存値を読み込む。鳴動状態は時刻が確定するまで保留する
  void loadState(const std::string &raw);
  // 時刻が確定した時点で一度だけ呼び出す。スケジュールを計算し、再起動前の鳴動状態を判定する
  void onTimeSynced(time_t now);
  bool scheduleReady() const { return scheduleReady_; }

  // MQTTで受信したコマンドを処理する。nowMsはmillis()の値
  void handleCommand(const std::string &payload, time_t now, uint32_t nowMs);
  // 予定時刻を過ぎたアラームを鳴動状態にする
  void checkSchedule(time_t now);
  // 鳴動中で一時停止していなければ、鳴動状態を送信し、ビープ音の長さをミリ秒で返す。
  // 鳴らさない場合は0を返す。main.inoから1秒ごとに呼び出す
  uint32_t ringBeepMs(uint32_t nowMs);

  // 現在の状態を保存する
  void persist();
  std::string serializeState() const;

  bool anyRinging() const;
  bool isMuted(uint32_t nowMs);
  // 鳴動中のアラームに、NFCが必須で未認証のものが1つでも含まれているかを判定する
  bool nfcGateBlocking() const;
  // 最も近い発火時刻。予定がなければ0
  time_t soonestWakeup() const;
  const std::vector<Alarm> &alarms() const { return alarms_; }

private:
  struct RingRestore {
    std::string id;
    time_t since;
  };

  Alarm *findAlarm(const std::string &id);
  void rescheduleAll(time_t from);
  void restoreRinging(time_t now);
  void stopAllRinging(time_t now);
  void publishAlarms();
  void publishRingingStatus();
  void publishStatus();
  void logf(const char *fmt, ...);

  AlarmCorePort &port_;
  std::vector<Alarm> alarms_;
  // NVSから読み込んだ、復元待ちの鳴動状態。時刻が確定してからrestoreRinging()で判定する
  std::vector<RingRestore> ringRestore_;
  // NTP同期後にスケジュールを再計算したかどうか。再計算が完了するまでアラームを発火しない
  bool scheduleReady_ = false;
  // pauseによるミュート期間。Rust版のMuteStatusに相当する
  bool muteActive_ = false;
  uint32_t muteUntilMs_ = 0;
};

} // namespace core
