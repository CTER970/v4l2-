#!/usr/bin/env bash
# 一次性引导：让 Windows 免密 SSH 进交叉编译 VM（别名 vmbuild），并把 VM 固定到 192.168.222.50。
# 何时重跑：VM 从压缩包重新解压、或重新「复制」过之后（那时 VM_MAC 会变，按下面注释改）。
# 怎么用：Windows 上双击同目录的 vm_bootstrap.cmd，按提示输入 VM 里 book 用户的密码（最多两次）。
#        密码只在本窗口里输给 ssh / sudo，脚本不保存、不外传。
#   --check     只做前两步检查，不需要输密码
#   --key-only  做到「公钥 + 源码目录」为止，不改网络（已能免密进 VM 时不需要密码）

set -u

VM_MAC="00:0c:29:dd:51:87"   # VM 的 NAT 网卡 MAC；查法: grep hardware /c/ProgramData/VMware/vmnetdhcp.leases
FIXED_IP="192.168.222.50"
LEASES="/c/ProgramData/VMware/vmnetdhcp.leases"
PUBKEY="$HOME/.ssh/id_ed25519.pub"
SSH_OPTS=(-o BatchMode=yes -o ConnectTimeout=5 -o StrictHostKeyChecking=accept-new -o WarnWeakCrypto=no)
MODE="${1:-}"

step() { printf '\n== %s ==\n' "$*"; }
ok()   { printf '[ OK ] %s\n' "$*"; }
fail() { printf '\n[失败] %s\n' "$*"; exit 1; }

# 走固定地址进 VM：通了说明公钥已放好、IP 已固定
vm_ok() { ssh "${SSH_OPTS[@]}" vmbuild true 2>/dev/null; }
# 走指定地址进 VM：只覆盖地址，别名里的用户、密钥等配置照用
vm_at() { ssh "${SSH_OPTS[@]}" -o "HostName=$1" vmbuild "$2"; }

[ -r "$PUBKEY" ] || fail "找不到公钥 $PUBKEY"
[ -r "$LEASES" ] || fail "找不到 $LEASES"

step "0/4 检查当前状态"
if vm_ok; then
  ok "ssh vmbuild 已经免密可用，不需要引导"
  exit 0
fi
ok "固定地址 $FIXED_IP 还连不上，开始引导"

step "1/4 查找 VM 当前地址"
IP=$(awk -v mac="$VM_MAC" '/^lease /{ip=$2} /hardware ethernet /{ if (substr($3,1,17)==mac) print ip }' "$LEASES" | tail -n 1)
[ -n "$IP" ] || fail "租约文件里没有 MAC=$VM_MAC 的记录。VM 开机了吗？若重新复制过 VM，MAC 会变，请改本脚本的 VM_MAC"
ssh-keyscan -T 5 -t ed25519 "$IP" >/dev/null 2>&1 || fail "VM 的 sshd 连不上（$IP）。请确认 VM 已开机并进到桌面后重试"
ok "VM 当前地址 $IP，sshd 可达"

if [ "$MODE" = "--check" ]; then
  ok "--check 到此为止（后面需要输密码）"
  exit 0
fi

step "2/4 放公钥"
if vm_at "$IP" true 2>/dev/null; then
  ok "公钥已经在 VM 里，免密可进，跳过"
else
  echo "接下来会提示 book@$IP's password: ——输入 VM 里 book 用户的密码（屏幕不回显），输完回车"
  read -r -p "准备好后按回车开始..." _
  ssh-copy-id -i "$PUBKEY" -o StrictHostKeyChecking=accept-new -o ConnectTimeout=5 -o WarnWeakCrypto=no "book@$IP" \
    || fail "放公钥失败：多半是密码不对。确认后重新双击 vm_bootstrap.cmd"
  vm_at "$IP" true 2>/dev/null || fail "公钥已写入但免密仍不通。别关窗口，把这整屏内容发给 AI"
  ok "公钥已放好，免密可进 VM"
fi

step "3/4 建源码目录"
vm_at "$IP" 'mkdir -p ~/src/video2lcd' || fail "建目录失败。别关窗口，把这整屏内容发给 AI"
ok "~/src/video2lcd 已就绪"

if [ "$MODE" = "--key-only" ]; then
  ok "--key-only 到此为止（没改网络）"
  exit 0
fi

step "4/4 设固定 IP $FIXED_IP（在 VM 内执行，需要管理员权限）"
REMOTE=$(cat <<'EOF'
set -u
D=$(ip -4 -o addr show | awk '$4 ~ /^192\.168\.222\./ {print $2; exit}')
[ -n "$D" ] || { echo "VM内失败: 没找到 192.168.222.x 的网卡"; exit 1; }
C=$(nmcli -g GENERAL.CONNECTION device show "$D" 2>/dev/null)
[ -n "$C" ] || { echo "VM内失败: $D 不归 NetworkManager 管理"; exit 1; }
echo "VM内: NAT 网卡=$D 连接名=$C"
nmcli connection modify "$C" ipv4.method manual ipv4.addresses 192.168.222.50/24 ipv4.gateway 192.168.222.2 ipv4.dns 192.168.222.2 \
  || { echo "VM内失败: 修改网络连接"; exit 1; }
# 立刻让新配置生效。地址一变这条 SSH 就会断，属正常：切换由 NetworkManager 执行，不受会话中断影响。
# 不能放到后台：带 tty 的 SSH 会话结束时，里面启动的后台任务会被一并清掉（2026-12-08 实测）。
echo "VM内: 开始切换"
nmcli device reapply "$D" || nmcli connection up "$C"
EOF
)
B64=$(printf '%s' "$REMOTE" | base64 -w0)
echo "切换地址会掐断这条连接，属正常现象，之后自动验证"
if vm_at "$IP" 'sudo -n true' 2>/dev/null; then
  ok "book 用户可免密切到 root，这一步不用密码"
  vm_at "$IP" "echo $B64 | base64 -d | sudo bash"; rc=$?
else
  echo "会提示 [sudo] password for book: ——输入 VM 密码（屏幕不回显），输完回车"
  read -r -p "准备好后按回车开始..." _
  ssh -tt "${SSH_OPTS[@]}" -o "HostName=$IP" -o ServerAliveInterval=5 -o ServerAliveCountMax=1 vmbuild \
    "echo $B64 | base64 -d | sudo bash"; rc=$?
fi
# 0 = 正常结束；255 = 连接被掐断（预期）；1 = VM 内命令或 sudo 失败
[ "$rc" -ne 1 ] || fail "VM 内命令失败，原因见上方提示（若出现 incorrect password attempts 是 sudo 密码输错）。确认后重新双击 vm_bootstrap.cmd"

printf '等待网络切换'
n=0
until vm_ok; do
  n=$((n+1))
  if [ "$n" -gt 30 ]; then
    printf '\n'
    fail "60 秒内 $FIXED_IP 没连上。别关窗口，把这整屏内容发给 AI"
  fi
  printf '.'; sleep 2
done
printf '\n'
ok "ssh vmbuild 免密可用：$(ssh "${SSH_OPTS[@]}" vmbuild 'echo "$(whoami)@$(hostname)，地址: $(hostname -I)"' 2>/dev/null)"
echo
echo "引导完成，可以关闭本窗口。回到对话告诉 AI「好了」。"
