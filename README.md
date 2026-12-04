# Harbor Flyover

A C++20 Linux viewer that turns an S-57 Electronic Navigational Chart
(ENC) cell into a 3D seafloor. The default NOAA demo covers President Roads
and Boston Inner Harbor using cell [US5BOSCD](https://www.charts.noaa.gov/ENCs/US5BOSCD.zip).
The viewer starts on a submerged flyover with the water surface overhead.
Take over with the keyboard and mouse, or switch to a view from above.

## Screenshots

These Vulkan captures use the default 1× land elevation and 12× seabed
relief. Download each NOAA cell with `bash scripts/download-demo.sh --cell CELL_ID`.

### New York Harbor overview

![Shaded seabed channels and shoals alongside the yellow shoreline of New York Harbor](docs/screenshots/new-york-harbor-depth.jpg)

NOAA cell `US4NY1AQ` with `--style depth --grid-m 40` and USGS 3DEP land elevations.

### New York underwater flyover

![Submerged view of a steep channel bank with the water surface overhead and an orange depth marker](docs/screenshots/new-york-underwater.jpg)

NOAA cell `US5NYCEG` with `--style underwater` at the default 12 m grid spacing.

### Boston Harbor depth contours

![Depth contours along the channel edges between the islands of Boston Harbor](docs/screenshots/boston-harbor-contours.jpg)

NOAA cell `US5BOSCD` with `--style contours` at the default 12 m grid spacing.

### Bar Harbor monochrome relief

![Monochrome shading of shoreline ridges and seabed relief near Bar Harbor](docs/screenshots/bar-harbor-relief.jpg)

NOAA cell `US5ME2GM` with `--style relief`, a 12 m grid, and USGS 3DEP land elevations.

### Hudson Highlands terrain

![Shaded hills and ridges along the Hudson River above the charted riverbed](docs/screenshots/hudson-highlands-3dep.jpg)

NOAA cell `US5NYCLG` with `--style depth --grid-m 20` and a [USGS 3DEP elevation raster](#add-a-land-elevation-raster).

## Build and run

On Debian or Ubuntu:

```sh
sudo apt-get install build-essential cmake ninja-build libgdal-dev \
  libvulkan-dev libglfw3-dev glslc curl unzip
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
bash scripts/download-demo.sh
./build/harbor-flyover
```

Use a Linux desktop session with a Vulkan-capable driver. For a software Vulkan
driver on Debian or Ubuntu, install `mesa-vulkan-drivers`. The build embeds the
compiled shaders in the executable.

### New York Harbor

The NOAA downloader accepts a cell ID. Download a cell, then pass its base
file to the viewer. The same `data/ENC_ROOT` can hold several cells.

```sh
bash scripts/download-demo.sh --cell US5NYCDG
./build/harbor-flyover --style depth data/ENC_ROOT/US5NYCDG/US5NYCDG.000

bash scripts/download-demo.sh --cell US4NY1AQ
./build/harbor-flyover --style depth --grid-m 40 data/ENC_ROOT/US4NY1AQ/US4NY1AQ.000
```

| NOAA cell | Area | Grid spacing |
| --- | --- | ---: |
| `US5NYCDG` | Eastern Upper Bay and the Hudson and East River entrances | 12 m |
| `US5NYCDF` | Western Upper Bay, Liberty Island, and the Hudson and Hackensack Rivers | 12 m |
| `US5NYCCF` | The Narrows and northern Lower Bay | 12 m |
| `US5NYCAG` | Southern Lower Bay and Sandy Hook Bay | 12 m |
| `US4NY1AQ` | Overview from Lower Bay to the Hudson River | 40 m |

### Other ENC cells

Pass one unencrypted S-57 base `.000` file with usable depth or dredged-area
polygons. Keep its matching `.001`, `.002`, and subsequent updates beside it.
GDAL applies the updates at load time. Extract downloaded ZIP archives before
passing the base file.
S-63 encrypted charts and S-101 cells require a separate importer.

```sh
./build/harbor-flyover --grid-m 20 --land-exaggeration 1 --depth-exaggeration 12 /path/to/cell.000
./build/harbor-flyover --style relief
./build/harbor-flyover --prepare
```

The default grid spacing is 12 m. The viewer shows land at 1× and exaggerates
the seabed at 12×. Control each scale through `--land-exaggeration` and
`--depth-exaggeration`. The seabed scale also applies to underwater feature
depths and the land scale applies to above-water elevation and clearance
markers. The original `--exaggeration` option sets both scales, so
`--exaggeration 1` gives true vertical scale throughout. The Hudson Highlands cell
`US5NYCLG` and Bar Harbor cell `US5ME2GM` make good land-elevation examples.
Increase `--grid-m` for larger cells or a smaller mesh. The regular grid is
limited to 750,000 sample sites. `--prepare` builds or verifies the cache
without opening a window. `--help` lists all options.

### Add a land elevation raster

Use a local georeferenced GeoTIFF with one elevation band or an unzipped
SRTM `.hgt` tile with `--dem`. List your best source first and repeat `--dem` for adjacent tiles or
lower-resolution gap coverage. The viewer resamples the first valid raster
onto the land grid, preserves surveyed ENC spot heights, and uses ENC terrain
for gaps. The chart supplies the shoreline and seabed.

For the Hudson Highlands, this example fetches a USGS 3DEP crop at a requested
10 m pixel spacing using Python 3 and then displays it at true vertical scale.

```sh
bash scripts/download-demo.sh --cell US5NYCLG
python3 scripts/download-3dep.py --bbox -74.035 41.242 -73.940 41.333 \
  --output data/hudson-highlands-3dep.tif
./build/harbor-flyover --style depth \
  --dem data/hudson-highlands-3dep.tif data/ENC_ROOT/US5NYCLG/US5NYCLG.000
```

| Source | Product |
| --- | --- |
| [USGS 3DEP / The National Map](https://www.usgs.gov/faqs/what-types-elevation-datasets-are-available-what-formats-do-they-come-and-where-can-i-download) | Bare-earth GeoTIFF, typically NAVD88 on the US mainland |
| [SRTM 1 Arc-Second Global](https://www.usgs.gov/centers/eros/science/usgs-eros-archive-digital-elevation-shuttle-radar-topography-mission-srtm) | About 30 m spacing, EGM96 heights, available as HGT or GeoTIFF |
| [NOAA Digital Coast](https://coast.noaa.gov/digitalcoast/data/coastallidar.html) | Coastal lidar terrain GeoTIFFs, with datum and resolution specified per product |
| [Copernicus GLO-30](https://dataspace.copernicus.eu/explore-data/data-collections/copernicus-contributing-missions/collections-description/COP-DEM) | About 30 m surface model that includes buildings and vegetation |

Keep the original filenames of extracted SRTM tiles. For the Hudson Highlands,
pass `--dem data/N41W074.hgt --dem data/N41W075.hgt` using the
[SRTM tiles from ESA](https://step.esa.int/auxdata/dem/SRTMGL1/).

Horizontal coordinates are reprojected automatically. DEM heights remain in
their native datum unless you supply an offset. For a known local datum
difference, put `--dem-offset-m N` immediately after the corresponding
`--dem` to add `N` metres. For a larger area with varying offsets, convert the
raster to the desired vertical datum before importing it. NOAA's
[VDatum](https://vdatum.noaa.gov/) covers many US coastal areas.

| Control | Action |
| --- | --- |
| W / A / S / D | Fly forward, left, back, or right |
| Q / E | Descend or climb |
| Shift | Fly faster |
| Right mouse drag or arrow keys | Look around |
| T | Toggle automatic flyover |
| Space | Pause or resume the flyover |
| Home | Restart the flyover |
| V | Cycle underwater, shaded depth, monochrome relief, and shaded depth with contours |
| − / = | Decrease or increase seabed relief |
| [ / ] | Decrease or increase land relief |
| Esc | Quit |

## From ENC to Vulkan

GDAL reads the cell into a local metre-based azimuthal equidistant projection.
The terrain builder uses charted soundings (`SOUNDG`) and depth contours
(`DEPCNT`) to estimate elevations inside depth and dredged areas
(`DEPARE` and `DRGARE`). Land polygons, chart coverage, and unsurveyed areas
define where the seabed is drawn.
Within the wet surface, sounding points are inserted at their charted positions
and signed depths. If several soundings occupy the same position, the shoalest
value takes priority. A spatial index limits interpolation between observations
to nearby soundings and contour samples. Grid masks block samples across land
or uncharted areas and constrain estimates to charted depth bands.

ENC land relief uses natural ground elevations (`ELEVAT`) from `LNDELV` spot
heights and contours, natural coastlines and slopes, and ground heights at
vegetation. Use a bare-earth DEM for detailed land relief. Buildings, landmarks,
and shoreline constructions remain individual chart features. Interpolation
stays on dry land and fades toward the reference surface where observations
are sparse.

| Marker in the color views | Chart value |
| --- | --- |
| Orange | Charted physical depth or drying height (`VALSOU`) of a feature |
| Red cross | Vessel-contact feature whose physical depth or height is unknown |
| Blue | Charted depth limit (`DRVAL1` or `DRVAL2`), a safe-clearance value, or an uncertain depth report |
| Violet | Object elevation (`HEIGHT`), height above a known base (`VERLEN` plus `ELEVAT`), or a charted spot elevation |
| Cyan | Bridge, cable, or other charted vertical clearance |

Contact features include wrecks, underwater rocks, obstructions, marine
structures, and floating objects. A red position-only symbol sits at chart
datum. It still identifies a feature when the cell has no usable sounding for
it. Numeric markers use the charted vertical value. A marker on a line or
area uses a representative location within the charted feature geometry.
The symbols have display dimensions and the seafloor remains an interpolation
of the chart's bathymetric observations.

Soundings and land elevations can have different vertical datums. With the
default zero offset, the scene draws values relative to their chart references.
If you know the local difference between the cell's elevation datum and its
sounding datum, pass that signed difference in metres with
`--elevation-offset-m`. It applies to observations in the cell's default
elevation datum. This is a constant offset for the cell, so it suits areas
where the local datum difference is reasonably uniform.

The shader lights the terrain normals from a low angle. Depth tinting and
contours are optional, so the monochrome mode isolates the shape of the seafloor.
Underwater mode adds a waterline at chart datum and softens distant terrain
with water haze. The automatic path follows a short submerged stretch selected
from the same terrain mesh.

The cache stores validated vertices, normals, materials, and triangle indices
in a versioned binary file under
`${XDG_CACHE_HOME:-$HOME/.cache}/chart-experiment1`. The key includes the source
cell and its numeric updates, grid spacing, raster dependencies and order,
elevation offsets, and cache version. A cache hit skips terrain reconstruction
and reuses the projected mesh. The renderer uploads the cached
mesh to device-local Vulkan buffers once and draws it with an indexed draw
each frame. The camera and both relief multipliers are shader parameters.

The seafloor is interpolated between sparse, cartographically selected ENC
features. Grid spacing controls rendering detail. The derived surface can
miss obstructions, shoals, and other depth changes. **Do not use this
visualization for navigation.**

Chart source: NOAA Office of Coast Survey. The download script retrieves the
original archive directly from NOAA. See the [NOAA ENC user agreement](https://charts.noaa.gov/ENCs/Agreement.shtml).
