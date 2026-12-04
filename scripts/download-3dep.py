#!/usr/bin/env python3
"""Download a local USGS 3DEP elevation GeoTIFF from The National Map."""

import argparse
from http.client import HTTPException
import math
import os
from pathlib import Path
import shutil
import sys
import tempfile
import time
from urllib.error import HTTPError, URLError
from urllib.parse import urlencode
from urllib.request import Request, urlopen


EXPORT_URL = (
    "https://elevation.nationalmap.gov/arcgis/rest/services/"
    "3DEPElevation/ImageServer/exportImage"
)
MAX_IMAGE_DIMENSION = 8000
METRES_PER_DEGREE = math.radians(1.0) * 6378137.0


def grid_size(bounds, spacing):
    west, south, east, north = bounds
    # Use the latitude nearest the equator, where longitude degrees are widest.
    latitude = max(0.0, south, -north)
    width = METRES_PER_DEGREE * (east - west) * math.cos(math.radians(latitude))
    height = METRES_PER_DEGREE * (north - south)
    columns = max(1, math.ceil(width / spacing))
    rows = max(1, math.ceil(height / spacing))
    if max(columns, rows) > MAX_IMAGE_DIMENSION:
        raise ValueError(
            f"USGS export exceeds {MAX_IMAGE_DIMENSION} pixels per side "
            f"({columns} × {rows}). Use a smaller bounding box or larger --resolution-m."
        )
    return columns, rows


def check_tiff(path):
    with path.open("rb") as raster:
        header = raster.read(16)
        size = os.fstat(raster.fileno()).st_size
    byte_order = {b"II": "little", b"MM": "big"}.get(header[:2])
    if byte_order and len(header) == 16:
        version = int.from_bytes(header[2:4], byte_order)
        if version == 42:
            first_ifd = int.from_bytes(header[4:8], byte_order)
            if 8 <= first_ifd <= size - 6:
                return
        elif version == 43 and int.from_bytes(header[4:6], byte_order) == 8 and header[6:8] == b"\0\0":
            first_ifd = int.from_bytes(header[8:16], byte_order)
            if 16 <= first_ifd <= size - 16:
                return
    raise ValueError(f"Invalid or incomplete TIFF at {path}")


def fetch_export(request, pending):
    for attempt in range(3):
        try:
            with urlopen(request, timeout=90) as response, pending.open("wb") as raster:
                if response.headers.get_content_type() != "image/tiff":
                    raise ValueError("USGS did not return an elevation TIFF")
                shutil.copyfileobj(response, raster, length=1024 * 1024)
                expected_size = response.headers.get("Content-Length")
                if expected_size is not None and raster.tell() != int(expected_size):
                    raise HTTPException("USGS returned an incomplete elevation TIFF")
            return
        except HTTPError as error:
            if attempt == 2 or error.code not in (429, 500, 502, 503, 504):
                raise
        except (URLError, HTTPException, TimeoutError, ConnectionError):
            if attempt == 2:
                raise
        time.sleep(2 ** attempt)


def download(bounds, dimensions, output):
    if output.exists():
        check_tiff(output)
        print(f"Elevation raster already present: {output}")
        return

    query = urlencode({
        "bbox": ",".join(map(str, bounds)),
        "bboxSR": "4326",
        "imageSR": "4326",
        "size": ",".join(map(str, dimensions)),
        "format": "tiff",
        "pixelType": "F32",
        "noData": "-9999",
        "interpolation": "RSP_BilinearInterpolation",
        "adjustAspectRatio": "false",
        "f": "image",
    })
    request = Request(f"{EXPORT_URL}?{query}", headers={"Accept": "image/tiff"})
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".download-3dep-", dir=output.parent) as directory:
        pending = Path(directory) / "elevation.tif"
        fetch_export(request, pending)
        check_tiff(pending)
        try:
            # Publish in one operation, retaining another download if it finished first.
            os.link(pending, output)
        except FileExistsError:
            check_tiff(output)
            print(f"Elevation raster already present: {output}")
            return
    print(f"Downloaded USGS 3DEP elevation: {output}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--bbox", type=float, nargs=4, required=True,
        metavar=("WEST", "SOUTH", "EAST", "NORTH"), help="crop bounds in WGS84 degrees",
    )
    parser.add_argument("--output", required=True, type=Path, help="output .tif or .tiff file")
    parser.add_argument(
        "--resolution-m", type=float, default=10.0,
        help="approximate export pixel spacing in metres (default 10)",
    )
    args = parser.parse_args()
    west, south, east, north = args.bbox
    if not (-180.0 <= west < east <= 180.0 and -90.0 <= south < north <= 90.0):
        parser.error("--bbox must be a valid WGS84 rectangle in west, south, east, north order")
    if not math.isfinite(args.resolution_m) or args.resolution_m <= 0.0:
        parser.error("--resolution-m must be positive and finite")
    if args.output.suffix.lower() not in (".tif", ".tiff"):
        parser.error("--output must end in .tif or .tiff")
    try:
        dimensions = grid_size(args.bbox, args.resolution_m)
        download(args.bbox, dimensions, args.output)
    except (OSError, HTTPException, ValueError, OverflowError) as error:
        print(f"3DEP download failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
