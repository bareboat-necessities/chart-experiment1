# Harbor Flyover

A C++20 Linux viewer that turns an S-57 Electronic Navigational Chart
(ENC) cell into a 3D seafloor. The default NOAA demo covers President Roads
and Boston Inner Harbor using cell [US5BOSCD](https://www.charts.noaa.gov/ENCs/US5BOSCD.zip).
New York Harbor examples are listed below.
The viewer starts on a submerged flyover with the water surface overhead.
Take over with the keyboard and mouse, or switch to a view from above.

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
./build/harbor-flyover --grid-m 20 --exaggeration 4 /path/to/cell.000
./build/harbor-flyover --style relief
./build/harbor-flyover --prepare
```

The default grid spacing is 12 m and the viewer starts at 8× vertical relief.
Use `--exaggeration 1` for true vertical scale. The Hudson Highlands cell
`US5NYCLG` and Bar Harbor cell `US5ME2GM` make good land-elevation examples.
Increase `--grid-m` for larger cells or a smaller mesh. The regular grid is
limited to 750,000 sample sites. `--prepare` builds or verifies the cache
without opening a window. `--help` lists all options.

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
| − / = | Decrease or increase vertical relief |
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

Land terrain uses charted ground elevations (`ELEVAT`), including `LNDELV`
spot heights and elevation contours. Interpolation stays on dry land and
fades toward the flat reference surface where the chart has sparse ground data.

| Marker in the color views | Chart value |
| --- | --- |
| Orange | Feature least depth (`VALSOU`) or a charted depth limit (`DRVAL1` or `DRVAL2`) |
| Violet | Object elevation (`HEIGHT`), height above a known base (`VERLEN` plus `ELEVAT`), or a charted spot elevation |
| Cyan | Bridge, cable, or other charted vertical clearance |

Markers show the location and vertical value of a chart feature. A marker
on a line or area uses a representative location on that geometry.
The mark depicts the chart value as a symbol, with no inferred object dimensions.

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
cell and its numeric updates, grid spacing, elevation offset, and cache version. A cache
hit skips GDAL and terrain reconstruction. The renderer uploads the cached
mesh to device-local Vulkan buffers once and draws it with an indexed draw
each frame. The camera and relief multiplier are shader parameters.

The seafloor is interpolated between sparse, cartographically selected ENC
features. Grid spacing controls rendering detail. The derived surface can
miss obstructions, shoals, and other depth changes. **Do not use this
visualization for navigation.**

Chart source: NOAA Office of Coast Survey. The download script retrieves the
original archive directly from NOAA. See the [NOAA ENC user agreement](https://charts.noaa.gov/ENCs/Agreement.shtml).
