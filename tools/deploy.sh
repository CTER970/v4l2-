#!/usr/bin/env bash
# tools/deploy.sh — video2lcd 的 SSH 一键流水线（薄脚本）。在 Windows 的 Git Bash 里运行。
#
#   check        自检：Windows 侧工具与密钥、VM 连通、交叉工具链能否链接 -ljpeg -lcurl。不碰板。
#   build        同步源码 → VM 全量编译 → 取回可执行文件并核对。不碰板。
#   deploy       build + 推到板子并核对。只覆盖板上一个文件：<部署目录>/video2lcd。
#   run <秒>     板上杀旧进程、运行 N 秒、收回输出（STAT 行）。LCD 画面只能人眼确认。
#   log [行数]   读板上最近一次运行的输出，默认 40 行。只读，不改板子。
#
# 约定：输出简洁；每一步检查结果，失败即停并指明第几步；成功结论必须来自命令实测。
# 主机别名在 ~/.ssh/config 里配置（BatchMode、超时、密钥都在那边，这里不重复）。

set -u

VM_HOST=vmbuild                    # 交叉编译 VM
BOARD_HOST=board                   # 100ask i.MX6ULL 板（root@192.168.250.2）
VM_SRC_PATH=src/video2lcd          # VM 上的源码目录（相对家目录）
BOARD_DEPLOY_DIR=root/video_test/video2lcd   # 板上的部署目录（相对根目录，不带前导斜杠）
# 板上的启动参数：与《板端验证数据记录》的 640×480 MJPG 口径一致；临时换参数用环境变量 V2L_RUN_ARGS
BOARD_RUN_ARGS=${V2L_RUN_ARGS-"--device /dev/video1 --width 640 --height 480 --format MJPG"}
BOARD_LOG=/tmp/video2lcd.log       # run 在板上留下的输出副本（tmpfs，板子重启即清）
CROSS_COMPILE=arm-buildroot-linux-gnueabihf-                 # 与 SDK 的库、板子 rootfs 同源
VM_TOOLCHAIN_BIN='$HOME/100ask_imx6ull-sdk/ToolChain/arm-buildroot-linux-gnueabihf_sdk-buildroot/bin'  # 在 VM 上展开
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC="$ROOT/video2lcd"              # Windows 上的源码真身
LOCAL_OUT="$ROOT/tools/build"      # 取回的产物与日志（.gitignore 已忽略 build/）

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
  header "run $secs"; TOTAL=4
  mkdir -p "$LOCAL_OUT" || fail "建不了 $LOCAL_OUT"
  local dev pre killed out rc exit_code nstat left k md5_local=""
  dev=$(board_video_dev)
  [ -f "$LOCAL_OUT/video2lcd" ] && md5_local=$(md5sum "$LOCAL_OUT/video2lcd" | cut -c1-12)

  step_begin 1 "板端前提"
  pre=$(board_script "$BOARD_DEPLOY_DIR" "$dev" "$md5_local" <<'EOF' 2>&1
d="/$1"; dev="$2"; want="$3"
[ -x "$d/video2lcd" ] || { echo "板上没有可执行文件 $d/video2lcd，先 deploy"; exit 3; }
for f in /usr/lib/libjpeg.so.8 /usr/lib/libcurl.so.4; do [ -e "$f" ] || { echo "板上缺 $f"; exit 3; }; done
note=""
if [ ! -e "$dev" ] && ! lsmod | grep -q uvcvideo; then
  modprobe uvcvideo 2>/dev/null   # 板子启动后 uvcvideo 常不自动加载，见《03_USB摄像头节点调试记录》
  i=0; while [ "$i" -lt 10 ] && [ ! -e "$dev" ]; do sleep 0.5; i=$((i + 1)); done
  note="（$dev 原本不存在，已补载 uvcvideo）"
fi
[ -e "$dev" ] || { echo "板上没有 $dev：摄像头没插或没被识别。$(v4l2-ctl --list-devices 2>/dev/null | tr '\n' ' ')"; exit 4; }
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
  out=$(board_script "$BOARD_DEPLOY_DIR" "$BOARD_RUN_ARGS" "$secs" "$BOARD_LOG" <<'EOF' 2>&1
cd "/$1" || { echo "进不了部署目录"; exit 3; }
stdbuf -oL timeout "$3" ./video2lcd $2 2>&1 | tee "$4"
echo "EXIT=${PIPESTATUS[0]}"
EOF
  ); rc=$?
  [ "$rc" -eq 0 ] || fail "ssh 会话没正常结束（退出码 $rc）：${out:-无输出}"
  exit_code=$(printf '%s\n' "$out" | sed -n 's/^EXIT=//p' | tail -1)
  printf '%s\n' "$out" | sed '$d' > "$LOCAL_OUT/run.log"
  [ "$exit_code" = "124" ] || { printf '%s\n' "$out" | grep -v '^STAT ' | tail -12; fail "程序没跑满 $secs 秒（退出码 ${exit_code:-未知}；124 才是跑满后被 timeout 结束）。上面是输出末尾，全文在 $LOCAL_OUT/run.log"; }
  step_done "跑满 $secs 秒，输出 $(wc -l < "$LOCAL_OUT/run.log") 行"

  step_begin 4 "收回输出并核对"
  left=$(board 'pidof video2lcd' 2>/dev/null)
  [ -z "$left" ] || fail "运行结束后板上还留着 video2lcd 进程（PID $left）"
  nstat=$(grep -c '^STAT ' "$LOCAL_OUT/run.log")
  [ "$nstat" -gt 0 ] || fail "一行 STAT 都没收到（程序起来了但没出数），看 $LOCAL_OUT/run.log"
  step_done "$nstat 行 STAT，板上无残留进程"
  say "    非 STAT 输出 $(grep -vc '^STAT ' "$LOCAL_OUT/run.log") 行；各线程 STAT："
  for k in capture display upload; do
    say "      $k: $(grep -c "^STAT $k:" "$LOCAL_OUT/run.log") 行 | 最后一行: $(grep "^STAT $k:" "$LOCAL_OUT/run.log" | tail -1)"
  done
  say "    全文：$LOCAL_OUT/run.log；板上副本：board:$BOARD_LOG"
  ok "run 完成：跑满 $secs 秒。LCD 画面只能人眼确认"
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
  say "用法: bash tools/deploy.sh {check|build|deploy|run <秒>|log [行数]}"
  say
  sed -n '3,8p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  exit 1
}

case "${1:-}" in
  check)  cmd_check ;;
  build)  cmd_build ;;
  deploy) cmd_deploy ;;
  run)    cmd_run "${2:-}" ;;
  log)    cmd_log "${2:-}" ;;
  *)      usage ;;
esac
