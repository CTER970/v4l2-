#!/usr/bin/env bash
# tools/deploy.sh — video2lcd 的 SSH 一键流水线（薄脚本）。在 Windows 的 Git Bash 里运行。
#
#   check        自检：Windows 侧工具与密钥、VM 连通、交叉工具链能否链接 -ljpeg -lcurl。不碰板。
#   build        同步源码 → VM 全量编译 → 取回可执行文件并核对。不碰板。
#   deploy       build + 推到板子并核对。只覆盖板上一个文件：<部署目录>/video2lcd。
#   run <秒>     板上杀旧进程、运行 N 秒、收回输出（STAT 行）。LCD 画面只能人眼确认。
#   record <秒> <轮名>
#                  给离线调参 / 离线评测录数据集：板上停掉 video2lcd，用 v4l2-ctl 把摄像头原始帧录满 N 秒
#                  （不改源码，不经过显示 / 上传线程），取回到 tools/build/seqs/<时间>_<轮名>/，两边 md5 一致后删板上副本。
#                  录像里有人就不能进公开仓库（tools/build/ 已被 .gitignore 忽略）。
#                  录制全程往 LCD 写提示：开录前倒数 3-2-1，录制中常显「录制中」，录完显示「录制结束」。
#                  提示是往 framebuffer 写一张静态图，不碰摄像头、不解码，CPU 开销约等于 0，不影响录制帧率。
#                  板上看不到摄像头画面（摄像头同一时刻只能有一个使用者，录制期间无法另开预览）。
#   log [行数]   读板上最近一次运行的输出，默认 40 行。只读，不改板子。
#
# 约定：输出简洁；每一步检查结果，失败即停并指明第几步；成功结论必须来自命令实测。
# 主机别名在 ~/.ssh/config 里配置（BatchMode、超时、密钥都在那边，这里不重复）。
#
# run 的可选测量开关（2026-12-10 为基线实测加入；一个都不设时，run 的行为与加入前逐字相同）：
#   V2L_SET_PARM=25    启动前执行 v4l2-ctl --set-parm=25；并把驱动回填的实际格式、帧率写进日志头
#   V2L_SAMPLE=1       运行中每秒读一次 /proc 采 CPU 与内存（结束后取回 tools/build/sample.log），并给每行日志盖上板端毫秒时间戳
#   V2L_KEEP=<轮名>    结束后把 run.log（及 sample.log）归档到 tools/build/runs/<时间>_<轮名>/，附 manifest.txt
#   V2L_WIFI=off       启动前关掉板载 WiFi（nmcli radio wifi off）并回读确认，结果写进日志头；填 on 则打开
#                     （板载 WiFi 没连热点时 wpa_supplicant 每 63 秒扫描一次，每次约 4 秒抢走一半 CPU、显示丢约 45 帧）
#   V2L_CUES="10:进来走动;30:走出画面"
#                     record 用：录到第 N 秒在终端打一行提示，人照着做动作；提示的真实时刻随数据一起取回
#   V2L_SILENT=1       record 用：关掉声音提示。默认开着：开录前三声倒计时，开录 / 每个提示 / 录完都有一声提示音并用中文语音念出来
#   V2L_NOSCREEN=1     record 用：关掉 LCD 屏幕提示（默认开着）。屏幕提示只写 framebuffer，不影响录制；关掉用于对照排查
#   例：V2L_SET_PARM=25 V2L_SAMPLE=1 V2L_KEEP=R04_s1_online bash tools/deploy.sh run 70
#       V2L_WIFI=off V2L_SET_PARM=25 V2L_SAMPLE=1 V2L_KEEP=R04_s1_online bash tools/deploy.sh run 70

set -u

VM_HOST=vmbuild                    # 交叉编译 VM
BOARD_HOST=board                   # 100ask i.MX6ULL 板（root@192.168.250.2）
VM_SRC_PATH=src/video2lcd          # VM 上的源码目录（相对家目录）
BOARD_DEPLOY_DIR=root/video_test/video2lcd   # 板上的部署目录（相对根目录，不带前导斜杠）
# 板上的启动参数：与《板端验证数据记录》的 640×480 MJPG 口径一致；临时换参数用环境变量 V2L_RUN_ARGS
BOARD_RUN_ARGS=${V2L_RUN_ARGS-"--device /dev/video1 --width 640 --height 480 --format MJPG"}
BOARD_LOG=/tmp/video2lcd.log       # run 在板上留下的输出副本（tmpfs，板子重启即清）
BOARD_SAMPLE_LOG=/tmp/video2lcd_sample.log   # V2L_SAMPLE 的旁路采样输出（tmpfs）
BOARD_REC_FILE=/tmp/video2lcd_rec.mjpg   # record 的录像（tmpfs），逐帧日志与报时记录是它加 .log / .cues
BOARD_FB_DEV=/dev/fb0             # record 的屏幕提示写这里（只写静态图，不碰摄像头）
BOARD_SCREEN_FONT=/usr/share/fonts/ttf/msyh.ttc   # 屏幕提示用的中文字体（板上已核实存在）
BOARD_SCREEN_DIR=/tmp/v2l_screen  # record 的屏幕提示裸帧目录（录制前渲染好，录制期间只 cat 进 framebuffer）
# 测量开关都用环境变量传，不设就是空串
V2L_SET_PARM=${V2L_SET_PARM-}
V2L_SAMPLE=${V2L_SAMPLE-}
V2L_KEEP=${V2L_KEEP-}
V2L_WIFI=${V2L_WIFI-}
V2L_CUES=${V2L_CUES-}
V2L_SILENT=${V2L_SILENT-}
V2L_NOSCREEN=${V2L_NOSCREEN-}
CROSS_COMPILE=arm-buildroot-linux-gnueabihf-                 # 与 SDK 的库、板子 rootfs 同源
VM_TOOLCHAIN_BIN='$HOME/100ask_imx6ull-sdk/ToolChain/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin'  # 在 VM 上展开
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/video2lcd"              # Windows 上的源码真身
LOCAL_OUT="$ROOT/tools/build"      # 取回的产物与日志（.gitignore 已忽略 build/）
CUE_AUDIO_DIR="$LOCAL_OUT/cue_audio"   # record 的语音提示缓存（同一段提示文字只合成一次）

say()  { printf '%s\n' "$*"; }
ok()   { printf '[ OK ] %s\n' "$*"; }
vm()   { ssh "$VM_HOST" "$@"; }    # 在 VM 上执行的命令统一走这里
board() { ssh "$BOARD_HOST" "$@"; } # 在板子上执行的命令统一走这里

TOTAL=0
STEP=""
step_begin() { STEP="$1/$TOTAL $2"; printf '[%s/%s] %s: ' "$1" "$TOTAL" "$2"; }
step_done()  { printf '%s\n' "$*"; }
fail()       { printf '\n[失败] 第 %s 步（%s）：%s\n' "${STEP%% *}" "${STEP#* }" "$*" >&2; exit 1; }

host_desc() { ssh -G "$1" 2>/dev/null | awk '$1 == "user" { u = $2 } $1 == "hostname" { h = $2 } END { print u "@" h }'; }
header()    { say "[deploy.sh $1]  vmbuild = $(host_desc "$VM_HOST")   board = $(host_desc "$BOARD_HOST")"; }

# 在远端执行的脚本统一用 -s 喂进去，参数走位置参数，避免多层引号
vm_script() { vm "bash -s -- $*"; }   # VM 侧参数都不含空格；VM_TOOLCHAIN_BIN 里的 $HOME 靠 VM 的登录 shell 展开，不能加引号
# 板端参数里有带空格的启动参数：远端登录 shell 会把整条命令重新分词，所以每个参数单独加引号，否则会错位
board_script() {
  local a cmd="bash -s --"
  for a in "$@"; do cmd+=" $(printf '%q' "$a")"; done
  board "$cmd"
}

board_video_dev() {   # 启动参数里出现的 /dev/videoN；没写就按 /dev/video1（/dev/video0 是 PXP，不是摄像头）
  local a
  for a in $BOARD_RUN_ARGS; do
    case "$a" in /dev/video*) printf '%s' "$a"; return ;; esac
  done
  printf '%s' /dev/video1
}

board_fmt() {   # record 用的采集格式：取启动参数里的 --width / --height / --format，拼成 v4l2-ctl 的 --set-fmt-video 参数
  local w=640 h=480 f=MJPG
  set -- $BOARD_RUN_ARGS
  while [ $# -gt 1 ]; do
    case "$1" in --width) w="$2" ;; --height) h="$2" ;; --format) f="$2" ;; esac
    shift
  done
  printf 'width=%s,height=%s,pixelformat=%s' "$w" "$h" "$f"
}

cmd_check() {
  header check; TOTAL=4
  step_begin 1 "Windows 侧工具与密钥"
  local t
  for t in ssh scp tar find md5sum; do
    command -v "$t" >/dev/null 2>&1 || fail "缺少 $t（请用 Git Bash 运行）"
  done
  [ -f "$HOME/.ssh/id_ed25519" ] || fail "缺少私钥 ~/.ssh/id_ed25519"
  ssh -G "$VM_HOST" >/dev/null 2>&1 || fail "ssh 别名 $VM_HOST 无法解析，检查 ~/.ssh/config"
  step_done "ssh/scp/tar/md5sum、ed25519 密钥、别名 $VM_HOST 就绪"

  step_begin 2 "连接 VM"
  local info
  info=$(vm 'echo "$(whoami)@$(hostname) $(hostname -I | cut -d" " -f1)"') || fail "ssh $VM_HOST 连不上：VM 开机了吗？"
  step_done "$info"

  step_begin 3 "VM 上的交叉工具链"
  local ver out
  ver=$(vm "PATH=$VM_TOOLCHAIN_BIN:\$PATH; ${CROSS_COMPILE}gcc --version | head -1") || fail "VM 上找不到 ${CROSS_COMPILE}gcc"
  out=$(vm_script "$CROSS_COMPILE" "$VM_TOOLCHAIN_BIN" <<'EOF'
export PATH="$2:$PATH"
printf '#include <stdio.h>\n#include <stddef.h>\n#include <jpeglib.h>\n#include <curl/curl.h>\nint main(void){return 0;}\n' \
  | "$1"gcc -x c - -o /tmp/v2l_linktest -lm -ljpeg -lcurl -pthread 2>&1
rc=$?; rm -f /tmp/v2l_linktest; exit $rc
EOF
  ) || fail "-ljpeg -lcurl 链接测试没通过：${out:-无输出}"
  step_done "$ver；-ljpeg -lcurl 链接测试通过"

  step_begin 4 "VM 上的源码目录"
  vm "[ -d \"\$HOME/$VM_SRC_PATH\" ]" || fail "VM 上没有 ~/$VM_SRC_PATH：先双击 tools/vm_bootstrap.cmd 完成引导"
  step_done "~/$VM_SRC_PATH 存在"

  say "板子：check 不碰板，board 留到 deploy/run 时再连"
  ok "check 通过"
}

build_steps() {
  step_begin 1 "同步源码"
  local list n sum_local sum_vm
  list=$(cd "$SRC" && find . -type f \( -name '*.c' -o -name '*.h' -o -name 'Makefile' -o -name 'Makefile.build' \) -not -path './build/*' | LC_ALL=C sort) || fail "枚举源码失败：$SRC"
  n=$(printf '%s\n' "$list" | wc -l)
  [ "$n" -gt 0 ] || fail "在 $SRC 下没找到源码文件"
  printf '%s\n' "$list" | (cd "$SRC" && tar -cf - -T -) | vm "tar -xf - -C \"\$HOME/$VM_SRC_PATH\"" || fail "推送到 VM 失败"
  # 删掉 VM 上有、本地已没有的源码文件，让 VM 那份始终是镜像（只动这四类名字）
  local stale
  stale=$(printf '%s\n' "$list" | vm_script <<'EOF'
cd "$HOME/src/video2lcd" || exit 3
want=$(cat)
have=$(find . -type f \( -name '*.c' -o -name '*.h' -o -name 'Makefile' -o -name 'Makefile.build' \) -not -path './build/*' | LC_ALL=C sort)
stale=$(comm -23 <(printf '%s\n' "$have") <(printf '%s\n' "$want"))
[ -z "$stale" ] || printf '%s\n' "$stale" | xargs -r rm -f --
printf '%s' "$stale" | command grep -c .
EOF
  ) || fail "清理 VM 上的陈旧文件失败"
  # 两边 md5sum 的输出格式不同（Windows 版是「哈希 空格 星号 路径」，Linux 版是「哈希 两个空格 路径」），
  # 统一成「哈希 一个空格 路径」后再算总指纹
  sum_local=$(printf '%s\n' "$list" | (cd "$SRC" && xargs -d '\n' md5sum) | sed -E 's/^([^ ]+)[ *]+/\1 /' | LC_ALL=C sort | md5sum | cut -d' ' -f1)
  sum_vm=$(vm_script <<'EOF'
cd "$HOME/src/video2lcd" || exit 3
find . -type f \( -name '*.c' -o -name '*.h' -o -name 'Makefile' -o -name 'Makefile.build' \) -not -path './build/*' \
  | LC_ALL=C sort | xargs -d '\n' md5sum | sed -E 's/^([^ ]+)[ *]+/\1 /' | LC_ALL=C sort | md5sum | cut -d' ' -f1
EOF
  )
  [ "$sum_local" = "$sum_vm" ] || fail "同步后校验不一致（本地 ${sum_local:0:12} / VM ${sum_vm:0:12}）"
  step_done "$n 个文件，校验一致$([ "${stale:-0}" -gt 0 ] && printf '，清理陈旧文件 %s 个' "$stale")"

  step_begin 2 "VM 全量编译"
  local bout rc
  bout=$(vm_script "$CROSS_COMPILE" "$VM_TOOLCHAIN_BIN" "$VM_SRC_PATH" <<'EOF'
export PATH="$2:$PATH"
cd "$HOME/$3" || { echo "进不了源码目录"; exit 3; }
find . \( -name '*.o' -o -name '.*.d' \) -delete 2>/dev/null; rm -f ./video2lcd ./upload_test
start=$(date +%s)
make "CROSS_COMPILE=$1" > /tmp/v2l_make.log 2>&1; rc=$?
echo "RC=$rc SECS=$(( $(date +%s) - start )) WARN=$(command grep -c 'warning:' /tmp/v2l_make.log)"
if [ "$rc" -ne 0 ]; then
  echo "--- make 日志末尾 ---"
  command grep -v -E 'make(\[[0-9]+\])?: (Entering|Leaving)|gnueabihf-gcc .* -c ' /tmp/v2l_make.log | tail -25
fi
exit "$rc"
EOF
  ); rc=$?
  [ "$rc" -eq 0 ] || fail "make 退出码 $rc"$'\n'"$bout"
  step_done "${CROSS_COMPILE}gcc，全量重编 $(printf '%s' "$bout" | sed -n 's/.*SECS=\([0-9]*\).*/\1/p') 秒，$(printf '%s' "$bout" | sed -n 's/.*WARN=\([0-9]*\).*/\1/p') 条警告（见 tools/build/build.log）"

  step_begin 3 "取回产物"
  mkdir -p "$LOCAL_OUT" || fail "建不了 $LOCAL_OUT"
  scp -q "$VM_HOST:$VM_SRC_PATH/video2lcd" "$LOCAL_OUT/video2lcd" || fail "取回 video2lcd 失败"
  scp -q "$VM_HOST:/tmp/v2l_make.log" "$LOCAL_OUT/build.log" || fail "取回编译日志失败"
  [ -s "$LOCAL_OUT/video2lcd" ] || fail "取回的文件是空的"
  step_done "tools/build/video2lcd、tools/build/build.log"

  step_begin 4 "核对产物"
  local md5_local md5_vm info
  md5_local=$(md5sum "$LOCAL_OUT/video2lcd" | cut -d' ' -f1)
  md5_vm=$(vm "md5sum \"\$HOME/$VM_SRC_PATH/video2lcd\" | cut -d' ' -f1")
  [ -n "$md5_local" ] && [ "$md5_local" = "$md5_vm" ] || fail "取回的文件与 VM 上的不一致（本地 ${md5_local:0:12} / VM ${md5_vm:0:12}）"
  info=$(vm_script "$VM_TOOLCHAIN_BIN" <<'EOF'
export PATH="$1:$PATH"
f="$HOME/src/video2lcd/video2lcd"
mach=$(arm-buildroot-linux-gnueabihf-readelf -h "$f" | sed -n 's/.*Machine: *//p')
vfp=$(arm-buildroot-linux-gnueabihf-readelf -A "$f" | sed -n 's/.*Tag_ABI_VFP_args: *//p')
deps=$(arm-buildroot-linux-gnueabihf-readelf -d "$f" | sed -n 's/.*Shared library: \[\(.*\)\].*/\1/p' | tr '\n' ' ')
echo "$mach|VFP args: $vfp|$deps|$(stat -c %s "$f")"
EOF
  ) || fail "读取产物信息失败"
  IFS='|' read -r mach vfp deps size <<<"$info"
  case "$vfp" in *VFP*) ;; *) fail "产物不是硬浮点 ABI（$vfp）" ;; esac
  step_done "$size 字节，$mach，硬浮点，依赖：$deps，md5 ${md5_local:0:12} 与 VM 一致"
}

cmd_build() {
  header build; TOTAL=4
  build_steps
  ok "build 完成 → tools/build/video2lcd（未碰板）"
}

cmd_deploy() {
  header deploy; TOTAL=7
  build_steps

  step_begin 5 "连接板子"
  local binfo
  binfo=$(board 'echo "$(whoami)@$(hostname) kernel $(uname -r)"' 2>&1) || fail "ssh $BOARD_HOST 连不上（板子上电、网线插好了吗）：$binfo"
  step_done "$binfo"

  step_begin 6 "板端前提"
  local pre oldpid
  pre=$(board_script "$BOARD_DEPLOY_DIR" <<'EOF' 2>&1
d="/$1"
for f in /usr/lib/libjpeg.so.8 /usr/lib/libcurl.so.4; do [ -e "$f" ] || { echo "板上缺 $f"; exit 3; }; done
[ -d "$d" ] || { echo "板上没有目录 $d"; exit 4; }
old=$(ls -l "$d/video2lcd" 2>/dev/null | awk '{print "旧文件 "$5" 字节 "$6" "$7" "$8}')
p=$(pidof video2lcd)
echo "libjpeg.so.8 / libcurl.so.4 就绪；${old:-无旧文件}；旧进程：${p:-无}"
echo "OLDPID=${p:-}"
EOF
  ) || fail "$pre"
  oldpid=$(printf '%s\n' "$pre" | sed -n 's/^OLDPID=//p')
  step_done "$(printf '%s\n' "$pre" | head -1)"

  step_begin 7 "推送并核对"
  local md5_local md5_board dir="/$BOARD_DEPLOY_DIR" res
  md5_local=$(md5sum "$LOCAL_OUT/video2lcd" | cut -d' ' -f1)
  scp -q "$LOCAL_OUT/video2lcd" "$BOARD_HOST:$dir/.video2lcd.new" || { board "rm -f '$dir/.video2lcd.new'" >/dev/null 2>&1; fail "scp 推送到板子失败"; }
  md5_board=$(board "md5sum '$dir/.video2lcd.new' | cut -d' ' -f1" 2>&1)
  if [ "$md5_local" != "$md5_board" ]; then
    board "rm -f '$dir/.video2lcd.new'" >/dev/null 2>&1
    fail "推上去的文件校验不一致（本地 ${md5_local:0:12} / 板 ${md5_board:0:12}），已删掉半成品，旧文件没动"
  fi
  res=$(board_script "$dir/.video2lcd.new" "$dir/video2lcd" <<'EOF' 2>&1
{ chmod 755 "$1" && mv -f "$1" "$2"; } || { rm -f "$1"; echo "替换 $2 失败"; exit 3; }
echo "$(ls -l "$2" | awk '{print $5}') 字节，md5 $(md5sum "$2" | cut -c1-12)"
EOF
  ) || fail "${res:-替换板上的 video2lcd 失败}"
  step_done "board:$dir/video2lcd $res，与本地一致"
  [ -z "$oldpid" ] || say "注意：板上旧进程（PID $oldpid）跑的仍是旧文件，run 时会换成新文件重启"
  ok "deploy 完成 → board:$dir/video2lcd（没有启动程序，启动用 run）"
}

cmd_run() {
  local secs="${1:-}"
  case "$secs" in ''|*[!0-9]*) say "用法: bash tools/deploy.sh run <秒>（1–600）"; exit 1 ;; esac
  { [ "$secs" -ge 1 ] && [ "$secs" -le 600 ]; } || { say "秒数请填 1–600（当前 $secs）"; exit 1; }
  case "$V2L_KEEP" in *[!A-Za-z0-9_.-]*) say "V2L_KEEP（轮名）只能用字母、数字和 _ . -"; exit 1 ;; esac
  case "$V2L_SET_PARM" in *[!0-9]*) say "V2L_SET_PARM 要填整数帧率，如 V2L_SET_PARM=25"; exit 1 ;; esac
  case "$V2L_WIFI" in ''|off|on) ;; *) say "V2L_WIFI 只能填 off 或 on"; exit 1 ;; esac
  header "run $secs"; TOTAL=4
  mkdir -p "$LOCAL_OUT" || fail "建不了 $LOCAL_OUT"
  local dev pre killed out rc exit_code nstat left k md5_local="" meas=0 sample=0
  dev=$(board_video_dev)
  [ -f "$LOCAL_OUT/video2lcd" ] && md5_local=$(md5sum "$LOCAL_OUT/video2lcd" | cut -c1-12)
  # 任一测量开关打开，就在日志头留一份驱动回填的实际媒体参数；V2L_SAMPLE 另外开旁路采样与逐行时间戳
  [ -n "$V2L_SET_PARM$V2L_SAMPLE$V2L_KEEP" ] && meas=1
  [ -n "$V2L_SAMPLE" ] && sample=1

  step_begin 1 "板端前提"
  # 第 4–6 个参数是三个测量开关的值：板端脚本靠它们决定要不要 set-parm、检查 awk、关 WiFi
  pre=$(board_script "$BOARD_DEPLOY_DIR" "$dev" "$md5_local" "$V2L_SET_PARM" "$V2L_SAMPLE" "$V2L_WIFI" <<'EOF' 2>&1
d="/$1"; dev="$2"; want="$3"; parm="$4"; sample="$5"; wifi="$6"
[ -x "$d/video2lcd" ] || { echo "板上没有可执行文件 $d/video2lcd，先 deploy"; exit 3; }
for f in /usr/lib/libjpeg.so.8 /usr/lib/libcurl.so.4; do [ -e "$f" ] || { echo "板上缺 $f"; exit 3; }; done
note=""
if [ ! -e "$dev" ] && ! lsmod | grep -q uvcvideo; then
  modprobe uvcvideo 2>/dev/null   # 板子启动后 uvcvideo 常不自动加载，见《03_USB摄像头节点调试记录》
  i=0; while [ "$i" -lt 10 ] && [ ! -e "$dev" ]; do sleep 0.5; i=$((i + 1)); done
  note="（$dev 原本不存在，已补载 uvcvideo）"
fi
[ -e "$dev" ] || { echo "板上没有 $dev：摄像头没插或没被识别。$(v4l2-ctl --list-devices 2>/dev/null | tr '\n' ' ')"; exit 4; }
if [ -n "$wifi" ]; then
  # 可选测量开关: 关 / 开板载 WiFi, 做完回读; 没成功就不往下跑 (否则这一轮的条件与预期不符)
  nmcli radio wifi "$wifi" >/dev/null 2>&1
  state=$(nmcli radio wifi 2>/dev/null | tr -d ' \r')
  wantwifi=enabled; [ "$wifi" = off ] && wantwifi=disabled
  [ "$state" = "$wantwifi" ] || { echo "nmcli radio wifi $wifi 没成功（现在读到的是 ${state:-空}）"; exit 5; }
  note="$note（板载 WiFi 已$([ "$wifi" = off ] && echo 关 || echo 开)）"
fi
if [ -n "$parm" ]; then
  # 可选测量开关: 启动前锁定帧率（随后的 --get-parm 会记下驱动回填的值）
  v4l2-ctl -d "$dev" --set-parm="$parm" >/dev/null 2>&1 || { echo "v4l2-ctl --set-parm=$parm 没成功"; exit 5; }
  note="$note（已 set-parm=$parm）"
fi
if [ -n "$sample" ] && ! echo probe | awk '{ getline up < "/proc/uptime"; close("/proc/uptime"); printf "%.0f %s\n", up * 1000, $0 }' 2>/dev/null | grep -qE '^[0-9]+ probe$'; then
  echo "板上的 awk 不能给日志加时间戳，V2L_SAMPLE 用不了"; exit 5
fi
got=$(md5sum "$d/video2lcd" | cut -c1-12)
cmp="本地没有 build 产物可对照"
if [ -n "$want" ]; then
  if [ "$got" = "$want" ]; then cmp="与本地 build 产物一致"; else cmp="与本地 build 产物 $want 不一致，要跑最新代码请先 deploy"; fi
fi
echo "$dev 就绪$note；板上 video2lcd $(ls -l "$d/video2lcd" | awk '{print $5}') 字节 md5 $got（$cmp）"
EOF
  ) || fail "$pre"
  step_done "$pre"

  step_begin 2 "杀旧进程"
  killed=$(board_script <<'EOF' 2>&1
pids=$(pidof video2lcd)
[ -z "$pids" ] && { echo "板上没有旧进程"; exit 0; }
kill $pids 2>/dev/null
i=0; while [ "$i" -lt 20 ] && [ -n "$(pidof video2lcd)" ]; do sleep 0.1; i=$((i + 1)); done
[ -z "$(pidof video2lcd)" ] || kill -9 $(pidof video2lcd) 2>/dev/null
sleep 0.3
[ -z "$(pidof video2lcd)" ] && echo "已停止旧进程 PID $pids" || { echo "旧进程 $pids 停不掉"; exit 3; }
EOF
  ) || fail "$killed"
  step_done "$killed"

  step_begin 3 "板上运行 $secs 秒"
  # 源码里没有 fflush：stdout 不是终端时 glibc 整块缓冲，STAT 行会延迟、进程被杀时还会丢，
  # 所以用 stdbuf -oL 恢复行缓冲（等价于在串口终端上直接看）。跑满 N 秒由 timeout 发 TERM 结束，退出码 124。
  out=$(board_script "$BOARD_DEPLOY_DIR" "$BOARD_RUN_ARGS" "$secs" "$BOARD_LOG" "$dev" "$meas" "$sample" "$BOARD_SAMPLE_LOG" "$V2L_WIFI" <<'EOF'
dir="$1"; args="$2"; secs="$3"; log="$4"; dev="$5"; meas="$6"; sample="$7"; slog="$8"; wifi="$9"
cd "/$dir" || { echo "进不了部署目录"; exit 3; }
if [ -n "$wifi" ]; then
  # 可选测量开关: 把板载 WiFi 的实际状态记进日志头（只读查询）
  echo "== 板载 WiFi（nmcli，启动前）=="
  echo "[nmcli] radio wifi: $(nmcli radio wifi 2>&1)"
  echo "[nmcli] 状态文件: $(grep WirelessEnabled /var/lib/NetworkManager/NetworkManager.state 2>&1)"
fi
sampler=""
if [ "$meas" = 1 ]; then
  # 可选测量开关: 把驱动回填的实际格式与帧率记进日志头（只读查询）
  echo "== 媒体参数（v4l2-ctl，启动前）=="
  v4l2-ctl -d "$dev" --get-fmt-video 2>&1 | sed 's/^/[v4l2-ctl] /'
  v4l2-ctl -d "$dev" --get-parm 2>&1 | sed 's/^/[v4l2-ctl] /'
fi
if [ "$sample" = 1 ]; then
  # 可选测量开关: 每秒读一次 /proc（只用 bash 内建，不起子进程），记系统 CPU、进程与各线程的 CPU 时间、
  # 常驻内存页、系统可用内存。采样进程不持有 stdout，否则命令替换要等它退出才结束
  : > "$slog"
  (
    pid=""
    while :; do
      read -r up _ < /proc/uptime
      read -r c u n s idle iow irq sirq rest < /proc/stat
      line="t=$up cpu=$u $n $s $idle $iow $irq $sirq"
      if [ -z "$pid" ]; then
        for f in /proc/[0-9]*/comm; do
          read -r comm < "$f" 2>/dev/null || continue
          [ "$comm" = video2lcd ] && pid="${f#/proc/}" && pid="${pid%/comm}"
        done
      fi
      if [ -n "$pid" ] && read -r st < "/proc/$pid/stat" 2>/dev/null; then
        set -- $st
        line="$line pid=$pid ut=${14} st=${15} start=${22} thr="
        for f in /proc/"$pid"/task/*/stat; do
          read -r ts < "$f" 2>/dev/null || continue
          set -- $ts
          tid="${f#/proc/$pid/task/}"
          line="$line ${tid%/stat}:${14}+${15}@${22}"
        done
        read -r sz res sh tx lb da dt < "/proc/$pid/statm" 2>/dev/null && line="$line rss_pages=$res"
      fi
      { read -r _; read -r _; read -r k v rest; } < /proc/meminfo
      line="$line ${k%:}=$v"
      echo "$line" >> "$slog"
      sleep 1
    done
  ) < /dev/null > /dev/null 2>&1 &
  sampler=$!
fi
# 不开采样时与原来逐字相同（tee）；开采样时在 tee 前加一段 awk，给每行盖上 /proc/uptime 的毫秒数作时间戳
if [ "$sample" = 1 ]; then
  stdbuf -oL timeout "$secs" ./video2lcd $args 2>&1 \
    | awk '{ getline up < "/proc/uptime"; close("/proc/uptime"); printf "%.0f %s\n", up * 1000, $0 }' \
    | tee "$log"
else
  stdbuf -oL timeout "$secs" ./video2lcd $args 2>&1 | tee "$log"
fi
echo "EXIT=${PIPESTATUS[0]}"
[ -z "$sampler" ] || { kill "$sampler" 2>/dev/null; wait "$sampler" 2>/dev/null; }
exit 0   # wait 会带回采样进程被杀掉的 143，不能让它变成远端脚本的退出码
EOF
  ); rc=$?
  [ "$rc" -eq 0 ] || fail "ssh 会话没正常结束（退出码 $rc）：${out:-无输出}"
  exit_code=$(printf '%s\n' "$out" | sed -n 's/^EXIT=//p' | tail -1)
  printf '%s\n' "$out" | sed '$d' > "$LOCAL_OUT/run.log"
  [ "$exit_code" = "124" ] || { printf '%s\n' "$out" | grep -v 'STAT ' | tail -12; fail "程序没跑满 $secs 秒（退出码 ${exit_code:-未知}；124 才是跑满后被 timeout 结束）。上面是输出末尾，全文在 $LOCAL_OUT/run.log"; }
  step_done "跑满 $secs 秒，输出 $(wc -l < "$LOCAL_OUT/run.log") 行"

  step_begin 4 "收回输出并核对"
  left=$(board 'pidof video2lcd' 2>/dev/null)
  [ -z "$left" ] || fail "运行结束后板上还留着 video2lcd 进程（PID $left）"
  nstat=$(grep -c 'STAT ' "$LOCAL_OUT/run.log")
  [ "$nstat" -gt 0 ] || fail "一行 STAT 都没收到（程序起来了但没出数），看 $LOCAL_OUT/run.log"
  step_done "$nstat 行 STAT，板上无残留进程"
  say "    非 STAT 输出 $(grep -vc 'STAT ' "$LOCAL_OUT/run.log") 行；各线程 STAT："
  for k in capture display upload; do
    say "      $k: $(grep -c "STAT $k:" "$LOCAL_OUT/run.log") 行 | 最后一行: $(grep "STAT $k:" "$LOCAL_OUT/run.log" | tail -1)"
  done
  say "    全文：$LOCAL_OUT/run.log；板上副本：board:$BOARD_LOG"
  if [ "$sample" = 1 ]; then
    # 可选测量开关: 取回旁路采样文件
    scp -q "$BOARD_HOST:$BOARD_SAMPLE_LOG" "$LOCAL_OUT/sample.log" 2>/dev/null \
      || say "注意：采样文件没取回来（板上 $BOARD_SAMPLE_LOG）"
    [ -s "$LOCAL_OUT/sample.log" ] && say "    旁路采样：$(wc -l < "$LOCAL_OUT/sample.log") 行 → $LOCAL_OUT/sample.log"
  fi
  if [ -n "$V2L_KEEP" ]; then
    # 可选测量开关: 归档本轮日志，免得下一次 run 覆盖 run.log
    local ts dest
    ts=$(date +%Y%m%d-%H%M%S)
    dest="$LOCAL_OUT/runs/${ts}_${V2L_KEEP}"
    mkdir -p "$dest" || fail "建不了归档目录 $dest"
    cp "$LOCAL_OUT/run.log" "$dest/run.log" || fail "归档 run.log 失败（$dest）"
    if [ "$sample" = 1 ] && [ -f "$LOCAL_OUT/sample.log" ]; then
      cp "$LOCAL_OUT/sample.log" "$dest/sample.log" || say "注意：sample.log 没归档进去"
    fi
    {
      echo "time=$ts"
      echo "source_head=$(git -C "$ROOT" log -1 --format=%h 2>/dev/null)"
      echo "binary_bytes=$(stat -c %s "$LOCAL_OUT/video2lcd" 2>/dev/null)"
      echo "binary_md5=$md5_local"
      echo "run_args=$BOARD_RUN_ARGS"
      echo "secs=$secs"
      echo "V2L_SET_PARM=${V2L_SET_PARM} V2L_SAMPLE=${V2L_SAMPLE}"
      echo "V2L_WIFI=${V2L_WIFI}"
      echo "stat_lines=$nstat"
    } > "$dest/manifest.txt"
    say "    已归档：$dest（run.log、manifest.txt$([ "$sample" = 1 ] && printf '、sample.log')）"
  fi
  ok "run 完成：跑满 $secs 秒。LCD 画面只能人眼确认"
}

# ---- record 的声音提示（2026-12-11 加入：录制开始前给一个开始信号）----
# 开录前用 Windows 自带的中文语音把提示文字合成成 wav（按文字缓存，同一段提示只合成一次）；
# 录制中本机一看到提示行就放「一声提示音 + 念出提示」。人不用盯屏幕、不用记剧本，听声音做动作。
# 依赖本机的 python（winsound）与 PowerShell 的语音合成；缺哪个就只放提示音或不出声，不影响录制本身
v2l_sound_ok() { [ -z "$V2L_SILENT" ] && command -v python >/dev/null 2>&1; }
v2l_wav() { printf '%s/%s.wav' "$CUE_AUDIO_DIR" "$(printf '%s' "$1" | md5sum | cut -c1-32)"; }   # 提示文字 → 缓存文件名

v2l_beeps() {   # start 开录（三短音）/ cue 提示（一高音）/ end 录完（两低音）/ tick 倒计时（一短音）
  v2l_sound_ok || return 0
  case "$1" in
    start) python -I -c "import winsound; [winsound.Beep(880, 110) for _ in range(3)]" 2>/dev/null ;;
    cue)   python -I -c "import winsound; winsound.Beep(1046, 90)" 2>/dev/null ;;
    end)   python -I -c "import winsound; [winsound.Beep(660, 200) for _ in range(2)]" 2>/dev/null ;;
    tick)  python -I -c "import winsound; winsound.Beep(660, 150)" 2>/dev/null ;;
  esac
}

v2l_say() {   # 后台念一段提示（wav 没合成就什么都不做），不等待放完
  local wav
  v2l_sound_ok || return 0
  wav=$(v2l_wav "$1")
  [ -s "$wav" ] || return 0
  # SND_FILENAME 是同步播放（没有 SND_SYNC 这个名字），放完进程才退出；整个调用放在后台，所以不卡住输出
  python -I -c "import winsound, sys; winsound.PlaySound(sys.argv[1], winsound.SND_FILENAME)" "$(cygpath -w "$wav")" 2>/dev/null &
}

v2l_cue_audio() {   # 开录前把用到的提示合成好；参数是一条条提示文字。返回 2 = 本机没有中文语音（那就只放提示音）
  local text todo="" n=0 rc=0
  mkdir -p "$CUE_AUDIO_DIR" 2>/dev/null || return 1
  for text in "$@"; do
    [ -s "$(v2l_wav "$text")" ] && continue
    todo+="$text"$'\t'"$(cygpath -w "$(v2l_wav "$text")")"$'\n'
    n=$((n + 1))
  done
  [ "$n" -gt 0 ] || return 0
  # 提示文字经文件（UTF-8，每行「文字 + Tab + 目标 wav」）传给 PowerShell，免得命令行编码把中文弄坏
  printf '%s' "$todo" > "$CUE_AUDIO_DIR/.todo.txt" || return 1
  cat > "$CUE_AUDIO_DIR/tts.ps1" <<'PS1'
param([string]$Todo)
Add-Type -AssemblyName System.Speech
$s = New-Object System.Speech.Synthesis.SpeechSynthesizer
try { $s.SelectVoice("Microsoft Huihui Desktop") } catch { exit 2 }
$s.Rate = 1
foreach ($line in [IO.File]::ReadAllLines($Todo, [Text.Encoding]::UTF8)) {
  if (-not $line.Trim()) { continue }
  $p = $line.Split("`t", 2)
  if (Test-Path $p[1]) { continue }
  $s.SetOutputToWaveFile($p[1])
  $s.Speak($p[0])
  $s.SetOutputToNull()
}
$s.Dispose()
exit 0
PS1
  powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$CUE_AUDIO_DIR/tts.ps1")" -Todo "$(cygpath -w "$CUE_AUDIO_DIR/.todo.txt")" >/dev/null 2>&1
  rc=$?
  rm -f "$CUE_AUDIO_DIR/.todo.txt"
  return "$rc"
}

record_cuer() {   # 读板端输出并原样透传；遇到报时行就在本机出声（后台播放，不卡住输出）
  local line text
  while IFS= read -r line; do
    printf '%s\n' "$line"
    case "$line" in
      '[倒数] '*) v2l_beeps tick & ;;   # 屏幕倒数 3-2-1，本机同步响一声
      '[t=0s]'*) v2l_beeps start & v2l_say 开始录制 & ;;
      '[t='*'] '*) text="${line#*] }"; v2l_beeps cue & v2l_say "$text" & ;;
      'RECRC='*)  v2l_beeps end & v2l_say 录制结束 & ;;
    esac
  done
}

cmd_record() {
  local secs="${1:-}" name="${2:-}"
  case "$secs" in ''|*[!0-9]*) say "用法: bash tools/deploy.sh record <秒>（1–600）<轮名>"; exit 1 ;; esac
  { [ "$secs" -ge 1 ] && [ "$secs" -le 600 ]; } || { say "秒数请填 1–600（当前 $secs）"; exit 1; }
  case "$name" in ''|*[!A-Za-z0-9_.-]*) say "轮名只能用字母、数字和 _ . -，如 record 60 D1_empty"; exit 1 ;; esac
  case "$V2L_SET_PARM" in *[!0-9]*) say "V2L_SET_PARM 要填整数帧率，如 V2L_SET_PARM=25"; exit 1 ;; esac
  case "$V2L_WIFI" in ''|off|on) ;; *) say "V2L_WIFI 只能填 off 或 on"; exit 1 ;; esac
  local c cue_texts=()
  for c in ${V2L_CUES//;/ }; do
    case "$c" in [0-9]*:*) ;; *) say "V2L_CUES 要写成 秒:提示，多段用分号隔开，如 V2L_CUES=\"10:进来走动;30:走出画面\"（现在是 $c）"; exit 1 ;; esac
    cue_texts+=("${c#*:}")
    c=${c%%:*}
    [ "$c" -lt "$secs" ] || { say "V2L_CUES 的报时点（$c 秒）要小于录制时长 $secs 秒"; exit 1; }
  done
  header "record $secs $name"; TOTAL=4
  mkdir -p "$LOCAL_OUT" || fail "建不了 $LOCAL_OUT"
  local dev pre killed rc left ts dest recrc recbytes recframes recfps md5_local md5_board need_k fmt
  dev=$(board_video_dev)
  fmt=$(board_fmt)
  # 板上空间估算（单位 KB）: 每帧原始 MJPG 按 48 KB、帧率按摄像头声明上限 30fps，再留四分之一余量
  need_k=$((secs * 30 * 48 * 5 / 4))

  step_begin 1 "板端前提"
  pre=$(board_script "$dev" "$fmt" "$V2L_SET_PARM" "$V2L_WIFI" "$need_k" "$BOARD_REC_FILE" \
        "$BOARD_SCREEN_DIR" "$BOARD_SCREEN_FONT" "$BOARD_FB_DEV" "$V2L_NOSCREEN" <<'EOF' 2>&1
dev="$1"; fmt="$2"; parm="$3"; wifi="$4"; need="$5"; rec="$6"; scr="$7"; font="$8"; fb="$9"; noscreen="${10}"
command -v v4l2-ctl >/dev/null 2>&1 || { echo "板上没有 v4l2-ctl，录不了"; exit 3; }
v4l2-ctl --help-streaming 2>&1 | grep -q stream-to-hdr || { echo "板上的 v4l2-ctl 不支持 --stream-to-hdr"; exit 3; }
note=""
if [ ! -e "$dev" ] && ! lsmod | grep -q uvcvideo; then
  modprobe uvcvideo 2>/dev/null   # 板子启动后 uvcvideo 常不自动加载，见《03_USB摄像头节点调试记录》
  i=0; while [ "$i" -lt 10 ] && [ ! -e "$dev" ]; do sleep 0.5; i=$((i + 1)); done
  note="（$dev 原本不存在，已补载 uvcvideo）"
fi
[ -e "$dev" ] || { echo "板上没有 $dev：摄像头没插或没被识别。$(v4l2-ctl --list-devices 2>/dev/null | tr '\n' ' ')"; exit 4; }
if [ -n "$wifi" ]; then
  # 可选测量开关: 关 / 开板载 WiFi, 做完回读; 没成功就不往下录 (否则这一段的条件与预期不符)
  nmcli radio wifi "$wifi" >/dev/null 2>&1
  state=$(nmcli radio wifi 2>/dev/null | tr -d ' \r')
  wantwifi=enabled; [ "$wifi" = off ] && wantwifi=disabled
  [ "$state" = "$wantwifi" ] || { echo "nmcli radio wifi $wifi 没成功（现在读到的是 ${state:-空}）"; exit 5; }
  note="$note（板载 WiFi 已$([ "$wifi" = off ] && echo 关 || echo 开)）"
fi
# 摄像头会保留上一次被设置的格式（例如 v4l2-ctl 探测后停在 YUYV），所以每次录制前都把格式和帧率钉回启动参数的口径
v4l2-ctl -d "$dev" --set-fmt-video="$fmt" >/dev/null 2>&1 || { echo "v4l2-ctl 设不了采集格式（$fmt）"; exit 5; }
if [ -n "$parm" ]; then
  v4l2-ctl -d "$dev" --set-parm="$parm" >/dev/null 2>&1 || { echo "v4l2-ctl --set-parm=$parm 没成功"; exit 5; }
fi
free=$(df -k /tmp | awk 'NR == 2 { print $4 }')
[ "$free" -ge "$need" ] || { echo "板上 /tmp 只剩 ${free} KB，录这么长估计要 ${need} KB"; exit 5; }
echo "$dev 就绪$note；板上 /tmp 可用 ${free} KB（本次估计要 ${need} KB）"

# 屏幕提示: 录制前把几张图预渲染成裸帧, 录制期间只 cat 进 framebuffer。
# 渲染不碰摄像头、不解码; 录制期间不起 ffmpeg, 所以不影响录制帧率。
if [ -n "$noscreen" ]; then
  echo "屏幕提示: 已按 V2L_NOSCREEN 关掉（只靠声音提示）"
else
  [ -c "$fb" ] || { echo "板上没有 $fb，没法显示屏幕提示（加 V2L_NOSCREEN=1 可只靠声音）"; exit 6; }
  [ -f "$font" ] || { echo "板上没有中文字体 $font，没法显示屏幕提示（加 V2L_NOSCREEN=1 可只靠声音）"; exit 6; }
  command -v ffmpeg >/dev/null 2>&1 || { echo "板上没有 ffmpeg，没法渲染屏幕提示（加 V2L_NOSCREEN=1 可只靠声音）"; exit 6; }
  IFS=, read -r fbw fbh < /sys/class/graphics/fb0/virtual_size 2>/dev/null || { echo "读不到 framebuffer 尺寸"; exit 6; }
  mkdir -p "$scr" || { echo "建不了 $scr"; exit 6; }
  # 每张图: 黑底 + 居中大字 + 下方小字说明。渲染成 bgra 裸帧, 尺寸与 framebuffer 完全一致
  render() {   # $1 = 文件名  $2 = 大字  $3 = 小字
    ffmpeg -nostdin -hide_banner -loglevel error -y \
      -f lavfi -i "color=c=black:s=${fbw}x${fbh}:d=1" \
      -vf "drawtext=fontfile=${font}:text='${2}':fontsize=200:fontcolor=white:x=(w-text_w)/2:y=(h-text_h)/2-50,drawtext=fontfile=${font}:text='${3}':fontsize=52:fontcolor=0xCCCCCC:x=(w-text_w)/2:y=(h-text_h)/2+130" \
      -frames:v 1 -pix_fmt bgra -f rawvideo "$scr/$1.raw" < /dev/null
  }
  render c3 3 "准备录制"       || { echo "渲染倒数图失败"; exit 6; }
  render c2 2 "准备录制"       || { echo "渲染倒数图失败"; exit 6; }
  render c1 1 "准备录制"       || { echo "渲染倒数图失败"; exit 6; }
  render rec "录制中" "摄像头正在录制" || { echo "渲染录制中图失败"; exit 6; }
  render end "录制结束" "录像已保存"   || { echo "渲染结束图失败"; exit 6; }
  sz=$(stat -c %s "$scr/rec.raw" 2>/dev/null || echo 0)
  want=$((fbw * fbh * 4))
  [ "$sz" -eq "$want" ] || { echo "裸帧大小不对（$sz 字节，应为 $want）"; exit 6; }
  echo "屏幕提示就绪：5 张图已预渲染（${fbw}x${fbh}，每张 $sz 字节）"
fi
EOF
  ) || fail "$pre"
  step_done "$pre"

  step_begin 2 "杀旧进程"
  # 摄像头同一时刻只能有一个使用者：录之前确认没有 video2lcd 在采（与 run 的第 2 步相同，这里不动 run）
  killed=$(board_script <<'EOF' 2>&1
pids=$(pidof video2lcd)
[ -z "$pids" ] && { echo "板上没有旧进程"; exit 0; }
kill $pids 2>/dev/null
i=0; while [ "$i" -lt 20 ] && [ -n "$(pidof video2lcd)" ]; do sleep 0.1; i=$((i + 1)); done
[ -z "$(pidof video2lcd)" ] || kill -9 $(pidof video2lcd) 2>/dev/null
sleep 0.3
[ -z "$(pidof video2lcd)" ] && echo "已停止旧进程 PID $pids" || { echo "旧进程 $pids 停不掉"; exit 3; }
EOF
  ) || fail "$killed"
  step_done "$killed"

  if v2l_sound_ok; then
    # 开录前先把提示合成成语音。倒数由板端做（屏幕和声音同步），本机只负责在看到 [倒数] 行时响一声
    v2l_cue_audio 开始录制 录制结束 还有十秒 ${cue_texts[@]+"${cue_texts[@]}"}; v2l_arc=$?
    case "$v2l_arc" in
      0) say "    声音提示就绪：板端倒数 3-2-1 后开录，听到「开始录制」才是第 0 秒" ;;
      2) say "    本机没有中文语音（Microsoft Huihui），只放提示音；屏幕提示照常显示" ;;
      *) say "    语音提示没合成出来（退出码 $v2l_arc），只放提示音；屏幕提示照常显示" ;;
    esac
    if [ ${#cue_texts[@]} -gt 0 ]; then
      printf '    时间表:'
      for c in ${V2L_CUES//;/ }; do printf '  %ss %s' "${c%%:*}" "${c#*:}"; done
      say ""
    fi
  fi

  step_begin 3 "板上录制 $secs 秒"
  # 板端的输出直接打到终端（不收进变量）：录制过程中要在这里报时；record_cuer 一看到报时行就在本机出声
  board_script "$dev" "$fmt" "$secs" "$BOARD_REC_FILE" "$V2L_CUES" \
        "$BOARD_SCREEN_DIR" "$BOARD_FB_DEV" "$V2L_NOSCREEN" <<'EOF' 2>&1 | record_cuer | tee "$LOCAL_OUT/record.out"
dev="$1"; fmt="$2"; secs="$3"; rec="$4"; cues="$5"; scr="$6"; fb="$7"; noscreen="$8"
echo "== 媒体参数（v4l2-ctl，录制前）=="
v4l2-ctl -d "$dev" --get-fmt-video 2>&1 | sed 's/^/[v4l2-ctl] /'
v4l2-ctl -d "$dev" --get-parm 2>&1 | sed 's/^/[v4l2-ctl] /'
: > "$rec.cues"
# 屏幕提示: 只 cat 预渲染好的裸帧进 framebuffer（实测约 0.03 秒一次），不碰摄像头、不解码、不起 ffmpeg。
# 录制期间板上除了 v4l2-ctl 只有这一下 memcpy, 所以不影响录制帧率。
show() { [ -z "$noscreen" ] && [ -s "$scr/$1.raw" ] && cat "$scr/$1.raw" > "$fb" 2>/dev/null; return 0; }
# 开录前倒数 3-2-1: 屏幕和本机提示音同步（record_cuer 看到 [倒数] 行就响一声）
for n in 3 2 1; do
  show "c$n"
  echo "[倒数] $n"
  sleep 1
done
# v4l2-ctl 自己的输出留在板上的逐帧日志里（序号 / 字节数 / 驱动时间戳）, 录完随录像一起取回。
# 帧数上限给个够大的数, 实际录多久由 timeout 决定（到点被 TERM 结束, 退出码 124）
timeout "$secs" v4l2-ctl -d "$dev" --set-fmt-video="$fmt" --stream-mmap=4 \
  --stream-to-hdr="$rec" --stream-count=1000000 --verbose 2>"$rec.log" &
rec_pid=$!
# 下面是对人的报时: 从第一帧落盘起算 t=0, 每 10 秒报一次进度, 到 V2L_CUES 指定的秒数打一行提示。
# 录满前 10 秒自带一条「还有十秒」(录制不到 20 秒就不加); 提示不必按时间先后给。
# 每条提示的真实时刻都记进 cues 文件, 事后可以按帧时间戳对账。
# 循环里只用 bash 内建读 /proc/uptime（整秒）, 不起子进程: 录制期间板上除了 v4l2-ctl 没有别的负载
oldifs=$IFS; IFS=';'; set -- $cues; IFS=$oldifs
if [ "$secs" -ge 20 ]; then set -- "$@" "$((secs - 10)):还有十秒"; fi
n=$#; t0=""; tick=10; done_cues=" "
while kill -0 "$rec_pid" 2>/dev/null; do
  read -r up _ < /proc/uptime
  now=${up%.*}
  if [ -z "$t0" ] && [ -s "$rec" ]; then
    t0=$now
    show rec          # 第一帧落盘 = 真正开录，屏幕切「录制中」
    echo "[t=0s] 开录，共 $secs 秒"
    echo "$up 0 开录，共 $secs 秒" >> "$rec.cues"
  fi
  if [ -n "$t0" ]; then
    el=$((now - t0))
    k=1
    for c in "$@"; do
      case "$done_cues" in *" $k "*) ;; *)
        if [ "$el" -ge "${c%%:*}" ]; then
          echo "[t=${c%%:*}s] ${c#*:}"
          echo "$up ${c%%:*} ${c#*:}" >> "$rec.cues"
          done_cues="$done_cues$k "
        fi ;;
      esac
      k=$((k + 1))
    done
    if [ "$el" -ge "$tick" ] && [ "$tick" -lt "$secs" ]; then
      echo "    已录 $tick / $secs 秒"; tick=$((tick + 10))
    fi
  fi
  sleep 0.2
done
wait "$rec_pid"; rc=$?
read -r up _ < /proc/uptime
end=$up
frames=$(grep -c 'cap dqbuf' "$rec.log" 2>/dev/null)
show end          # 录完切「录制结束」
echo "RECRC=$rc"
echo "RECBYTES=$(wc -c < "$rec" 2>/dev/null)"
echo "RECFRAMES=$frames"
# 粗略帧率（t0 只精确到整秒, 准确值以质检脚本为准）: 摄像头自动曝光在偏暗的画面里会拉长曝光, 帧率就掉下来
echo "RECFPS=$(awk -v n="$frames" -v a="${t0:-0}" -v b="$end" 'BEGIN { printf "%.1f", (b > a) ? n / (b - a) : 0 }')"
echo "RECT0=${t0:-unknown} RECEND=$end"
if [ "$rc" -ne 124 ]; then
  echo "--- v4l2-ctl 没录满 $secs 秒（退出码 $rc），逐帧日志末尾 ---"
  tail -15 "$rec.log"
fi
exit 0
EOF
  rc=${PIPESTATUS[0]}   # 第 0 个是板端脚本自己的退出码（第 1 个是 tee 的）
  [ "$rc" -eq 0 ] || fail "ssh 会话没正常结束（退出码 $rc）：输出全文在 $LOCAL_OUT/record.out"
  recrc=$(sed -n 's/^RECRC=//p' "$LOCAL_OUT/record.out" | tail -1)
  recbytes=$(sed -n 's/^RECBYTES=//p' "$LOCAL_OUT/record.out" | tail -1)
  recframes=$(sed -n 's/^RECFRAMES=//p' "$LOCAL_OUT/record.out" | tail -1)
  recfps=$(sed -n 's/^RECFPS=//p' "$LOCAL_OUT/record.out" | tail -1)
  [ "$recrc" = "124" ] || { grep -v -E '^(REC|==|\[v4l2-ctl)' "$LOCAL_OUT/record.out" | tail -12; fail "没录满 $secs 秒（退出码 ${recrc:-未知}；124 才是录满后被 timeout 结束）。输出全文在 $LOCAL_OUT/record.out"; }
  [ "${recbytes:-0}" -gt 0 ] || fail "录像文件是空的（板上 $BOARD_REC_FILE）：看 $LOCAL_OUT/record.out"
  step_done "录满 $secs 秒，录像 ${recbytes} 字节，逐帧日志 ${recframes:-0} 行，粗略帧率 ${recfps:-?} fps"

  step_begin 4 "取回并核对"
  left=$(board 'pidof v4l2-ctl' 2>/dev/null)
  [ -z "$left" ] || fail "录制结束后板上还留着 v4l2-ctl（PID $left）"
  ts=$(date +%Y%m%d-%H%M%S)
  dest="$LOCAL_OUT/seqs/${ts}_${name}"
  mkdir -p "$dest" || fail "建不了 $dest"
  scp -q "$BOARD_HOST:$BOARD_REC_FILE" "$dest/stream.mjpg" || fail "取回录像失败（录像还在板上 $BOARD_REC_FILE）"
  scp -q "$BOARD_HOST:$BOARD_REC_FILE.log" "$dest/record.log" || say "注意：逐帧日志没取回来（板上 $BOARD_REC_FILE.log）"
  scp -q "$BOARD_HOST:$BOARD_REC_FILE.cues" "$dest/cues.txt" 2>/dev/null || say "注意：报时记录没取回来（板上 $BOARD_REC_FILE.cues）"
  md5_local=$(md5sum "$dest/stream.mjpg" | cut -d' ' -f1)
  md5_board=$(board "md5sum '$BOARD_REC_FILE' | cut -d' ' -f1" 2>&1)
  [ -n "$md5_local" ] && [ "$md5_local" = "$md5_board" ] || fail "取回的录像与板上不一致（本地 ${md5_local:0:12} / 板 ${md5_board:0:12}）：板上副本没删，可以手动重取"
  # 两边一致后才删板上的录像、逐帧日志、报时记录（只删这三个流水线自己建的临时文件）和屏幕提示裸帧目录
  board "rm -f '$BOARD_REC_FILE' '$BOARD_REC_FILE.log' '$BOARD_REC_FILE.cues'; rm -rf '$BOARD_SCREEN_DIR'" >/dev/null 2>&1 || say "注意：板上的临时文件没删掉（$BOARD_REC_FILE*、$BOARD_SCREEN_DIR）"
  cp "$LOCAL_OUT/record.out" "$dest/record.out" || say "注意：record.out 没归档进去"
  {
    echo "time=$ts"
    echo "source_head=$(git -C "$ROOT" log -1 --format=%h 2>/dev/null)"
    echo "secs=$secs"
    echo "capture_fmt=$fmt"
    echo "V2L_SET_PARM=$V2L_SET_PARM V2L_WIFI=$V2L_WIFI"
    echo "V2L_CUES=$V2L_CUES"
    echo "rec_bytes=$recbytes rec_frames_logged=${recframes:-0} rec_fps_rough=${recfps:-}"
    grep '^RECT0=' "$LOCAL_OUT/record.out" | sed 's/^REC//' | tail -1
    echo "stream_md5=$md5_local"
    echo "screen_prompt=$([ -n "$V2L_NOSCREEN" ] && echo off || echo on)"
    echo "note=录像不经过 video2lcd：v4l2-ctl 直接取摄像头原始帧，没有显示 / 上传线程，也没有服务端响应"
    echo "note2=屏幕提示只往 framebuffer 写预渲染的静态图，不碰摄像头、不解码，不影响录制帧率；板上看不到摄像头画面"
  } > "$dest/manifest.txt"
  step_done "$(wc -c < "$dest/stream.mjpg") 字节，md5 ${md5_local:0:12} 与板上一致"
  say "    逐帧日志：$(grep -c 'cap dqbuf' "$dest/record.log" 2>/dev/null) 行；报时提示：$(grep -c . "$dest/cues.txt" 2>/dev/null) 条"
  say "    取回到：$dest（stream.mjpg、record.log、cues.txt、record.out、manifest.txt）"
  ok "record 完成：录满 $secs 秒。画面内容只能人眼确认，帧数 / 解码 / 亮度用质检脚本查"
}
cmd_log() {
  local n="${1:-40}"
  case "$n" in *[!0-9]*) say "用法: bash tools/deploy.sh log [行数]"; exit 1 ;; esac
  header "log $n"; TOTAL=1
  step_begin 1 "读板上日志"
  local out
  out=$(board "tail -n '$n' '$BOARD_LOG'" 2>&1) || fail "读不到 board:$BOARD_LOG（板子重启过，或还没 run 过）：$out"
  step_done "board:$BOARD_LOG 末尾 $n 行"
  say "$out"
}

usage() {
  say "用法: bash tools/deploy.sh {check|build|deploy|run <秒>|record <秒> <轮名>|log [行数]}"
  say
  sed -n '3,12p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit 1
}

case "${1:-}" in
  check)  cmd_check ;;
  build)  cmd_build ;;
  deploy) cmd_deploy ;;
  run)    cmd_run "${2:-}" ;;
  record) cmd_record "${2:-}" "${3:-}" ;;
  log)    cmd_log "${2:-}" ;;
  *)      usage ;;
esac
