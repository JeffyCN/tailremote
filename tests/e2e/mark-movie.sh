#!/bin/sh
# Copyright (c) 2026 Jeffy Chen <jeffy.chen@rock-chips.com>
# Add a 10-bit frame number to a benchmark clip. Sample the twelve cell centers
# at (22 + 12*i, 24) in source pixels. White and black guards bracket the bits.
set -eu
input=${1:?input movie path required}
output=${2:?output movie path required}

filter='drawbox=x=16:y=16:w=144:h=16:color=black:t=fill,drawbox=x=16:y=16:w=12:h=16:color=white:t=fill'
for bit in 0 1 2 3 4 5 6 7 8 9; do
    x=$((28 + 12 * bit))
    mask=$((1 << bit))
    filter="$filter,drawbox=x=$x:y=16:w=12:h=16:color=white:t=fill:enable='bitand(n,$mask)'"
done

ffmpeg -hide_banner -loglevel error -n -i "$input" -map 0:v:0 -map '0:a?' \
    -vf "$filter" -c:v libx264 -preset ultrafast -crf 14 -threads 2 -pix_fmt yuv420p \
    -fps_mode passthrough -c:a copy -movflags +faststart "$output"
