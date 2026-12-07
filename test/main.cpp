#include <stdlib.h>
#include <time.h>

#include "check.h"

int main() {
  // 実機のconfigTzTimeと同じタイムゾーンで計算する
  setenv("TZ", "JST-9", 1);
  tzset();
  return check::runAll();
}
