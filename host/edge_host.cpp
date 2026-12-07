// PC上で動く疑似ファームウェア。testing.mdの層3。
// alarm_core.cppを実機と同じまま使い、main.inoのloop()のうちアラームと通信に関わる部分を
// PC用に置き換える。onealarm-appのe2eテストが、アプリのEdgeClientとmqtt-transportを
// mosquitto経由でこれにつなぐ。
//
//   ./host/build/edge_host --port 1883 --device-id onealarm-e2e --state /tmp/state.json
//
// 時計は標準入力の行で動かす。実時間では進まない。各行の処理が終わると標準出力に"ok"を返す。
//   time <epoch>   壁時計をこの時刻にする。最初に受けた時点で時刻同期が済んだとみなす
//   advance <秒>   1秒ずつ時計を進め、そのたびにloop()と同じ処理を行う
//   quit           終了する
// 再起動は、プロセスを終了して同じ--stateで起動し直すことで再現する。
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// mosquitto 2.1のmosquitto.hはブローカー用のヘッダーまで読み込み、cJSONを要求する。
// クライアントの部分だけを読む。2.0にはこのヘッダーがないため、mosquitto.hを使う
#if __has_include(<mosquitto/libmosquitto.h>)
#include <mosquitto/libmosquitto.h>
#else
#include <mosquitto.h>
#endif

#include <atomic>
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "alarm_core.h"

namespace {

struct Options {
  std::string host = "127.0.0.1";
  int port = 1883;
  std::string deviceId = "onealarm-e2e";
  std::string statePath;
  std::string user;
  std::string pass;
};

// 疑似の時計。millis()に当たる値も同じ時計から作り、pauseの期限も早送りに従わせる
time_t g_now = 0;
uint32_t g_nowMs = 0;
bool g_timeSet = false;

std::string g_topicCommand, g_topicAlarms, g_topicStatus, g_topicRinging;
mosquitto *g_mosq = nullptr;
// 通信はlibmosquittoのスレッドが行い、コールバックもそのスレッドで呼ばれる
std::atomic<bool> g_connected{false};
std::mutex g_emitMu;

// 受信はmosquittoのコールバックで受け、loop()に当たる処理で順に渡す。main.inoのg_pendingと同じ
std::mutex g_pendingMu;
std::vector<std::string> g_pending;

void emit(const char *line) {
  std::lock_guard<std::mutex> lock(g_emitMu);
  printf("%s\n", line);
  fflush(stdout);
}

class HostPort : public core::AlarmCorePort {
public:
  explicit HostPort(std::string statePath) : statePath_(std::move(statePath)) {}

  void publish(core::Topic topic, const std::string &payload) override {
    const std::string &t = topic == core::Topic::Alarms   ? g_topicAlarms
                           : topic == core::Topic::Status ? g_topicStatus
                                                          : g_topicRinging;
    // 実機のPubSubClientと同じく、QoS 0、retainなしで送る
    mosquitto_publish(g_mosq, nullptr, t.c_str(), (int)payload.size(), payload.data(), 0, false);
  }

  void persist(const std::string &state) override {
    // 途中で強制終了されても壊れたファイルが残らないよう、別名に書いてから置き換える
    std::string tmp = statePath_ + ".tmp";
    {
      std::ofstream f(tmp, std::ios::trunc);
      f << state;
    }
    rename(tmp.c_str(), statePath_.c_str());
  }

  std::string newId() override {
    static std::mt19937_64 rng{std::random_device{}()};
    uint8_t b[16];
    for (auto &x : b)
      x = (uint8_t)rng();
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    char buf[37];
    snprintf(buf, sizeof(buf),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0],
             b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13],
             b[14], b[15]);
    return buf;
  }

  void log(const std::string &line) override {
    fprintf(stderr, "%s\n", line.c_str());
  }

private:
  std::string statePath_;
};

std::string readFile(const std::string &path) {
  std::ifstream f(path);
  if (!f)
    return "";
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

void onConnect(mosquitto *m, void *, int rc) {
  if (rc != 0) {
    fprintf(stderr, "[mqtt] connect failed rc=%d\n", rc);
    return;
  }
  g_connected = true;
  // 実機と同じくQoS 1で購読する。PubSubClientはQoS 2に対応しない
  mosquitto_subscribe(m, nullptr, g_topicCommand.c_str(), 1);
  fprintf(stderr, "[mqtt] connected\n");
  emit("event connected");
}

void onDisconnect(mosquitto *, void *, int) {
  if (g_connected.exchange(false))
    emit("event disconnected");
}

void onMessage(mosquitto *, void *, const mosquitto_message *msg) {
  std::lock_guard<std::mutex> lock(g_pendingMu);
  // main.inoのmqttCallbackと同じく、溜められるのは8件まで
  if (g_pending.size() < 8)
    g_pending.emplace_back((const char *)msg->payload, (size_t)msg->payloadlen);
}

// main.inoのloop()のうち、時刻同期、受信したコマンド、発火の判定を行う部分
void loopOnce(core::AlarmCore &alarmCore) {
  if (!alarmCore.scheduleReady() && g_timeSet)
    alarmCore.onTimeSynced(g_now);

  std::vector<std::string> cmds;
  {
    std::lock_guard<std::mutex> lock(g_pendingMu);
    cmds.swap(g_pending);
  }
  for (const auto &c : cmds)
    alarmCore.handleCommand(c, g_now, g_nowMs);

  if (g_timeSet)
    alarmCore.checkSchedule(g_now);
}

// main.inoのringTickに当たる。1秒ごとに呼び、鳴動中なら鳴動状態を送る
void ringTick(core::AlarmCore &alarmCore) {
  uint32_t beepMs = alarmCore.ringBeepMs(g_nowMs);
  if (beepMs > 0)
    fprintf(stderr, "[beep] %ums\n", beepMs);
}

void advance(core::AlarmCore &alarmCore, long seconds) {
  for (long i = 0; i < seconds; i++) {
    g_now += 1;
    g_nowMs += 1000;
    loopOnce(alarmCore);
    ringTick(alarmCore);
  }
}

// 標準入力の1行を処理する。終了するならfalse
bool handleLine(core::AlarmCore &alarmCore, const std::string &line) {
  std::istringstream in(line);
  std::string cmd;
  in >> cmd;
  if (cmd == "time") {
    long long t = 0;
    in >> t;
    g_now = (time_t)t;
    g_timeSet = true;
    loopOnce(alarmCore);
  } else if (cmd == "advance") {
    long s = 0;
    in >> s;
    advance(alarmCore, s);
  } else if (cmd == "quit") {
    return false;
  } else if (!cmd.empty()) {
    fprintf(stderr, "unknown command: %s\n", line.c_str());
  }
  emit("ok");
  return true;
}

Options parseArgs(int argc, char **argv) {
  Options o;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string k = argv[i], v = argv[i + 1];
    if (k == "--host")
      o.host = v;
    else if (k == "--port")
      o.port = atoi(v.c_str());
    else if (k == "--device-id")
      o.deviceId = v;
    else if (k == "--state")
      o.statePath = v;
    else if (k == "--user")
      o.user = v;
    else if (k == "--pass")
      o.pass = v;
  }
  return o;
}

} // namespace

int main(int argc, char **argv) {
  // 実機のmain.inoのTZ_INFOと同じ
  setenv("TZ", "JST-9", 1);
  tzset();
  signal(SIGPIPE, SIG_IGN);

  Options opt = parseArgs(argc, argv);
  if (opt.statePath.empty()) {
    fprintf(stderr, "--state <file> is required\n");
    return 2;
  }
  std::string prefix = "eager-alarm/" + opt.deviceId;
  g_topicCommand = prefix + "/command";
  g_topicAlarms = prefix + "/alarms";
  g_topicStatus = prefix + "/status";
  g_topicRinging = prefix + "/ringing_status";

  HostPort port(opt.statePath);
  core::AlarmCore alarmCore(port);
  alarmCore.loadState(readFile(opt.statePath));

  mosquitto_lib_init();
  g_mosq = mosquitto_new(opt.deviceId.c_str(), true, nullptr);
  if (!opt.user.empty())
    mosquitto_username_pw_set(g_mosq, opt.user.c_str(), opt.pass.c_str());
  mosquitto_connect_callback_set(g_mosq, onConnect);
  mosquitto_disconnect_callback_set(g_mosq, onDisconnect);
  mosquitto_message_callback_set(g_mosq, onMessage);
  // 切れたら3秒おきに再接続する。実機のensureMqttは失敗が続くと間隔を延ばすが、
  // テストを待たせないよう最短の3秒で固定する
  mosquitto_reconnect_delay_set(g_mosq, 3, 3, false);
  // 最初の接続に失敗しても終了せず、通信スレッドが再試行する。
  // 非同期の接続はmacOSでENOTCONNで失敗することがあり、再試行まで3秒待たされるため、
  // 最初の1回は接続を待つ
  int rc = mosquitto_connect(g_mosq, opt.host.c_str(), opt.port, 15);
  if (rc != MOSQ_ERR_SUCCESS)
    fprintf(stderr, "[mqtt] connect failed rc=%d errno=%s\n", rc, strerror(errno));
  mosquitto_loop_start(g_mosq);

  emit("event started");

  std::string buf;
  bool running = true;
  while (running) {
    loopOnce(alarmCore);

    pollfd p{STDIN_FILENO, POLLIN, 0};
    if (poll(&p, 1, 10) > 0) {
      char chunk[256];
      ssize_t n = read(STDIN_FILENO, chunk, sizeof(chunk));
      // 標準入力が閉じたら、テストのプロセスが終わったとみなして終了する
      if (n <= 0)
        break;
      buf.append(chunk, (size_t)n);
      size_t nl;
      while (running && (nl = buf.find('\n')) != std::string::npos) {
        std::string line = buf.substr(0, nl);
        buf.erase(0, nl + 1);
        running = handleLine(alarmCore, line);
      }
    }
  }

  mosquitto_disconnect(g_mosq);
  mosquitto_loop_stop(g_mosq, false);
  mosquitto_destroy(g_mosq);
  mosquitto_lib_cleanup();
  return 0;
}
