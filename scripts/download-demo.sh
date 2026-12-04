#!/usr/bin/env bash
set -euo pipefail

if (( $# > 1 )); then
    printf 'Usage: %s [output-directory]\n' "$0" >&2
    exit 2
fi

destination=${1:-data}
cell="$destination/ENC_ROOT/US5BOSCD/US5BOSCD.000"
if [[ -s "$cell" ]]; then
    printf 'Chart already present: %s\n' "$cell"
    exit 0
fi
if [[ -e "$destination/ENC_ROOT" || -L "$destination/ENC_ROOT" ]]; then
    printf 'Choose another output directory. %s already contains an ENC_ROOT.\n' "$destination" >&2
    exit 1
fi

mkdir -p -- "$destination"
staging=$(mktemp -d -- "$destination/.noaa-enc.XXXXXX")
trap 'rm -rf -- "$staging"' EXIT
curl --fail --silent --show-error --location --retry 3 --max-time 60 \
    --output "$staging/chart.zip" https://www.charts.noaa.gov/ENCs/US5BOSCD.zip
unzip -q "$staging/chart.zip" 'ENC_ROOT/*' -d "$staging"
test -s "$staging/ENC_ROOT/US5BOSCD/US5BOSCD.000"
mv --no-clobber --no-target-directory -- "$staging/ENC_ROOT" "$destination/ENC_ROOT"
test -s "$cell"
printf 'Downloaded NOAA ENC: %s\n' "$cell"
