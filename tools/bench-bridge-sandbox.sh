B=/home/claude/x/xanother-x12-full-gpu/build
cd /tmp/dnd; pkill -9 -f x12-server; pkill -9 Xx12; pkill -9 xfwm4; pkill -9 thunar; sleep 0.5
rm -f s in /tmp/.X77-lock /tmp/.X11-unix/X77; mkfifo in
$B/x12-server /tmp/dnd/s --width 1280 --height 720 --ppm /tmp/dnd/f.ppm --input /tmp/dnd/in >srv.log 2>&1 &
sleep 1
X12_BRIDGE_SOCKET=/tmp/dnd/s X12_DESKTOP_COORDS=1 X12_BRIDGE_FULLSCREEN=1 X12_BRIDGE_WIDTH=1280 X12_BRIDGE_HEIGHT=720 $B/vendor/xserver/build/hw/x12/Xx12 :77 -ac -noreset >x.log 2>&1 &
sleep 2; export DISPLAY=:77 NO_AT_BRIDGE=1
dbus-run-session -- xfwm4 --compositor=off >wm.log 2>&1 & sleep 3
python3 app.py src >src.log 2>&1 & sleep 1; python3 app.py dst >dst.log 2>&1 & sleep 3
exec 3>in
PID=$(pgrep -n -x Xx12); echo pid=$PID
a=$(awk '{print $14+$15}' /proc/$PID/stat); t=$(date +%s.%N)
echo "motion 190 250" >&3; echo "button 1 press" >&3; for i in $(seq 1 300); do
  echo "motion $((RANDOM%1280)) $((RANDOM%720))" >&3 2>/dev/null
  sleep 0.01
done
echo "button 1 release" >&3; b=$(awk '{print $14+$15}' /proc/$PID/stat); t2=$(date +%s.%N)
echo "cpu_ticks=$((b-a)) wall=$(echo "$t2-$t"|bc) rss_kb=$(awk '/VmRSS/{print $2}' /proc/$PID/status) threads=$(ls /proc/$PID/task|wc -l)"
exec 3>&-; pkill -9 -f x12-server; pkill -9 Xx12; pkill -9 xfwm4; pkill -9 -f app.py
