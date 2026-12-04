#!/usr/bin/env bash
set -euo pipefail

usage() {
    printf 'Usage: %s [--cell NOAA-cell-id] [output-directory]\n' "$0"
}

if [[ ${1:-} == --help || ${1:-} == -h ]]; then
    usage
    exit 0
fi

chart=US5BOSCD
if [[ ${1:-} == --cell ]]; then
    if (( $# < 2 )); then
        usage >&2
        exit 2
    fi
    chart=${2^^}
    shift 2
fi
if [[ ${1:-} == -- ]]; then
    shift
fi
if (( $# > 1 )); then
    usage >&2
    exit 2
fi
if [[ ! "$chart" =~ ^US[1-6][A-Z0-9]{5}$ ]]; then
    printf 'Invalid NOAA ENC cell ID: %s\n' "$chart" >&2
    exit 2
fi

destination=${1:-data}
root="$destination/ENC_ROOT"
cell_directory="$root/$chart"
cell="$cell_directory/$chart.000"
if [[ -s "$cell" ]]; then
    printf 'Chart already present: %s\n' "$cell"
    exit 0
fi
if [[ -L "$root" || ( -e "$root" && ! -d "$root" ) || -e "$cell_directory" || -L "$cell_directory" ]]; then
    printf 'Choose another output directory. Cannot install %s under %s.\n' "$chart" "$root" >&2
    exit 1
fi

mkdir -p -- "$destination"
staging=$(mktemp -d -- "$destination/.noaa-enc.XXXXXX")
trap 'rm -rf -- "$staging"' EXIT
curl --fail --silent --show-error --location --retry 3 --max-time 60 \
    --output "$staging/chart.zip" "https://www.charts.noaa.gov/ENCs/$chart.zip"
unzip -q "$staging/chart.zip" 'ENC_ROOT/*' -d "$staging"
test -s "$staging/ENC_ROOT/$chart/$chart.000"
if [[ ! -d "$root" ]]; then
    mv --no-clobber --no-target-directory -- "$staging/ENC_ROOT" "$root"
fi
if [[ -d "$staging/ENC_ROOT/$chart" ]]; then
    mv --no-clobber --no-target-directory -- "$staging/ENC_ROOT/$chart" "$cell_directory"
fi
test -s "$cell"
printf 'Downloaded NOAA ENC: %s\n' "$cell"
