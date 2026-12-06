#!/usr/bin/env bash
# selftest.sh —— 电子琴实物自检脚本（bring-up 各阶段的快速回归）
# 用法：bash selftest.sh [阶段号 0-6]，不带参数则全部检查
set -u

ok()   { echo "[PASS] $1"; }
fail() { echo "[FAIL] $1"; }

stage=${1:-all}

check_basic() {
  [ "$(uname -m)" = "aarch64" ] && ok "64位系统" || fail "64位系统"
  df -h / | awk 'NR==2 && $4+0 > 2000000 {print "[PASS] 剩余空间>2G"; exit}
                 NR==2 {print "[FAIL] 剩余空间不足"; exit}'
}

check_audio() {
  if aplay -l 2>/dev/null | grep -q sndrpihifiberry; then
    ok "I2S 声卡 sndrpihifiberry 已注册"
  else
    fail "I2S 声卡未注册（检查 dtoverlay=hifiberry-dac 与 dtparam=audio=off）"
  fi
}

check_i2c() {
  if i2cdetect -y 1 2>/dev/null | grep -q "3c"; then
    ok "I2C 总线上发现 OLED (0x3C)"
  else
    fail "未发现 OLED（检查接线与 dtparam=i2c_arm=on）"
  fi
}

check_gpio() {
  if ls /dev/gpiochip0 >/dev/null 2>&1; then
    ok "gpiochip0 可用（libgpiod 就绪）"
  else
    fail "gpiochip0 不存在"
  fi
}

check_rt() {
  # 检查当前用户 realtime 限制（systemd LimitRTPRIO）
  soft=$(ulimit -Sr); hard=$(ulimit -Hr)
  if [ "${hard:-0}" -gt 0 ] 2>/dev/null; then
    ok "实时优先级上限 = $hard（SCHED_FIFO 可用）"
  else
    fail "实时优先级上限为 0（配置 user@1000.service LimitRTPRIO）"
  fi
  softl=$(ulimit -Sl); hardl=$(ulimit -Hl)
  if [ "${hardl:-0}" = "unlimited" ]; then
    ok "内存锁定 unlimited（mlockall 可用）"
  else
    fail "内存锁定受限（配置 LimitMEMLOCK=infinity）"
  fi
}

check_perf() {
  # 渲染块耗时冒烟测试（若 synth_test 存在）
  if [ -x ./synth_test ]; then
    echo "---- 运行 10s 合成路径测试（观察 max render-block）----"
    timeout 10 ./synth_test --null || true
  else
    echo "[SKIP] synth_test 未编译，跳过性能冒烟"
  fi
}

case "$stage" in
  0) check_basic ;;
  2) check_i2c ;;
  3) check_audio ;;
  4) check_gpio ;;
  6) check_rt; check_perf ;;
  all|*)
    check_basic; check_i2c; check_audio; check_gpio; check_rt; check_perf ;;
esac
