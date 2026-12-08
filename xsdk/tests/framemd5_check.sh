#!/bin/bash
# Checks the reference writer against FFmpeg's own: each video clip's frame MD5s in <clip>.ref against the ffmpeg
# program's framemd5 of the same decode (one thread, bit-exact, the simple IDCT), so the checksums the console is held
# to are the ones `ffmpeg -f framemd5` gives.
#
#   xsdk/tests/framemd5_check.sh <ffmpeg> <folder with the clips and their .ref files>
set -euo pipefail

ffmpeg=$1
folder=$2
failures=0
# The PC build has the file protocol only, not pipe.
out=$(mktemp --suffix=.framemd5)
trap 'rm -f "$out"' EXIT
while read -r name; do
	ref="$folder/$name.ref"
	grep -q '^video ' "$ref" || continue
	ours=$(grep '^f ' "$ref" | cut -d' ' -f2)
	theirs=$("$ffmpeg" -nostdin -hide_banner -loglevel error -threads 1 -flags +bitexact -idct simple -i "$folder/$name" \
		-map 0:v:0 -fps_mode passthrough -f framemd5 -y "$out" && grep -v '^#' "$out" | awk -F', *' '{print $6}')
	if [ "$ours" = "$theirs" ]; then
		echo "framemd5: $name: $(wc -l <<< "$ours") frames match"
	else
		echo "framemd5: $name: DIFFERS ($(wc -l <<< "$ours") frames in .ref, $(wc -l <<< "$theirs") from ffmpeg)" >&2
		failures=$((failures + 1))
	fi
done < "$folder/list.txt"
exit $((failures > 0))
