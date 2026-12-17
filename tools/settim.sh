#!/bin/sh
# usage: settim.sh dev width height fps -- select enumerated DV timings by size and rate
dev=$1; w=$2; h=$3; fps=$4
i=0
while v4l2-ctl -d $dev --list-dv-timings 2>/dev/null | grep -q "Index: $i\$"; do
	t=$(v4l2-ctl -d $dev --list-dv-timings | sed -n "/Index: $i\$/,/Index: $((i+1))\$/p")
	if echo "$t" | grep -q "Active width: $w\$" && echo "$t" | grep -q "Active height: $h\$" && echo "$t" | grep -q "($fps.00 frames"; then
		v4l2-ctl -d $dev --set-dv-bt-timings index=$i
		exit 0
	fi
	i=$((i+1))
done
exit 1
