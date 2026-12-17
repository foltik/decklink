#!/bin/sh
# usage: watch.sh SECONDS -- print per-input status lines whenever they change
end=$(( $(date +%s) + $1 ))
last=""
while [ $(date +%s) -lt $end ]; do
	for d in 0 1 2 3; do v4l2-ctl -d /dev/video$d --log-status >/dev/null; done
	cur=$(dmesg | grep -E "input [1-4]: detect" | tail -4 | sed 's/^\[[^]]*\] //')
	if [ "$cur" != "$last" ]; then date +%T; echo "$cur"; last=$cur; fi
	sleep 0.5
done
