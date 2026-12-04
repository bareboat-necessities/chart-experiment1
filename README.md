# Harbor Flyover

A C++20 Linux viewer that turns one NOAA S-57 Electronic Navigational Chart
(ENC) into a 3D seafloor. The demo covers President Roads and Boston Inner
Harbor using NOAA cell [US5BOSCD](https://www.charts.noaa.gov/ENCs/US5BOSCD.zip).
The viewer starts on a looping flyover. Take over with the keyboard and mouse.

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

To use another local harbor cell, pass its `.000` file and leave any numbered
updates beside it. GDAL applies those updates when reading the cell.

```sh
./build/harbor-flyover --grid-m 20 --exaggeration 4 /path/to/cell.000
./build/harbor-flyover --prepare
```

The default grid spacing is 12 m and the viewer starts at 5× vertical relief.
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
| − / = | Decrease or increase vertical relief |
| Esc | Quit |

## From ENC to Vulkan

GDAL reads the cell into a local metre-based azimuthal equidistant projection.
The terrain builder uses charted soundings (`SOUNDG`) and depth contours
(`DEPCNT`) to estimate elevations inside depth and dredged areas
(`DEPARE` and `DRGARE`). Land polygons and chart coverage define the domain.
A spatial index limits interpolation to nearby soundings and contour samples.
The grid masks block samples across land or uncharted areas and constrain
estimates to charted depth bands. Land is a flat reference surface and the
shader shows depth by colour, lighting, and contour lines.

The cache stores validated vertices, normals, materials, and triangle indices
in a versioned binary file under
`${XDG_CACHE_HOME:-$HOME/.cache}/chart-experiment1`. The key includes the source
cell and its numeric updates, the grid spacing, and the cache version. A cache
hit skips GDAL and terrain reconstruction. The renderer uploads the cached
mesh to device-local Vulkan buffers once and draws it with an indexed draw
each frame. The camera and relief multiplier are shader parameters.

The seafloor is interpolated between sparse, cartographically selected ENC
features. Grid spacing controls rendering detail. The derived surface can
miss obstructions, shoals, and other depth changes. **Do not use this
visualization for navigation.**

Chart source: NOAA Office of Coast Survey. The download script retrieves the
original archive directly from NOAA. See the [NOAA ENC user agreement](https://charts.noaa.gov/ENCs/Agreement.shtml).
