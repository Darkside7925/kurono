#!/bin/sh
exec >/dev/console 2>&1
sleep 12
echo "[AT] phase1 idle-guest tone start $(cut -d' ' -f1 /proc/uptime)"
paplay /root/tone20.wav
echo "[AT] phase1 end $(cut -d' ' -f1 /proc/uptime)"
sleep 4
echo "[AT] phase2 loaded tone start $(cut -d' ' -f1 /proc/uptime)"
for i in 1 2 3 4; do ( while :; do :; done ) & done
paplay /root/tone20.wav
kill $(jobs -p) 2>/dev/null
echo "[AT] phase2 end $(cut -d' ' -f1 /proc/uptime)"
sleep 3
echo "[AT] ALLDONE"
