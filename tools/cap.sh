#!/bin/sh
# usage: cap.sh dev fourcc frames out
v4l2-ctl -d $1 --set-dv-bt-timings query >/dev/null && v4l2-ctl -d $1 --set-fmt-video pixelformat=$2 && timeout 20 v4l2-ctl -d $1 --stream-mmap=4 --stream-count=$3 --stream-to=$4 2>&1 | tail -1
