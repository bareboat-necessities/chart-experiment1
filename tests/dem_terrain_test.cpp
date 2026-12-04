#include "terrain.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <tuple>
#include <vector>

#include <gdal_priv.h>
#include <ogrsf_frmts.h>

namespace {

namespace fs = std::filesystem;
using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using harbor::materialCode;
using harbor::Mesh;
using harbor::Vertex;
using harbor::VertexMaterial;

constexpr float land = materialCode(VertexMaterial::land);
constexpr float water = materialCode(VertexMaterial::water);
constexpr float fixtureHeight = 125.5F;

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        auto writable = (fs::temp_directory_path() / "harbor-dem-terrain.XXXXXX").string();
        if (::mkdtemp(writable.data()) == nullptr) {
            throw std::runtime_error("Cannot create DEM fixture directory");
        }
        path_ = writable;
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    const fs::path& path() const { return path_; }

private:
    fs::path path_;
};

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

OGRSpatialReference sceneCrs(const fs::path& path) {
    const char* drivers[]{"S57", nullptr};
    const char* options[]{"UPDATES=APPLY", nullptr};
    const Dataset chart(
        static_cast<GDALDataset*>(GDALOpenEx(path.c_str(), GDAL_OF_VECTOR, drivers, options, nullptr)),
        &GDALClose);
    require(chart != nullptr, "Cannot open ENC for fixture projection");
    auto* layer = chart->GetLayerByName("M_COVR");
    require(layer != nullptr, "Test chart lacks coverage polygons");
    OGREnvelope bounds;
    while (auto feature = Feature(layer->GetNextFeature(), &OGRFeature::DestroyFeature)) {
        if (feature->GetFieldAsInteger("CATCOV") == 1 && feature->GetGeometryRef()) {
            OGREnvelope envelope;
            feature->GetGeometryRef()->getEnvelope(&envelope);
            bounds.Merge(envelope);
        }
    }
    OGRSpatialReference scene;
    require(bounds.IsInit() && scene.SetWellKnownGeogCS("WGS84") == OGRERR_NONE &&
                scene.SetAE(std::midpoint(bounds.MinY, bounds.MaxY),
                            std::midpoint(bounds.MinX, bounds.MaxX), 0.0, 0.0) == OGRERR_NONE,
            "Cannot construct test chart's local projection");
    scene.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    return scene;
}

struct Strip {
    double west;
    double east;
};

Strip writeRaster(const fs::path& file, const OGRSpatialReference& srs, const Mesh& baseline,
                  const Vertex& summit) {
    // Cover the summit and some water, with enough uncovered land to check fallback.
    double wetX = 0.0;
    double wetDistance = std::numeric_limits<double>::infinity();
    for (const auto& v : baseline.vertices) {
        const double distance = std::abs(static_cast<double>(v.x) - summit.x);
        if (v.material == water && distance < wetDistance) {
            wetX = v.x;
            wetDistance = distance;
        }
    }
    require(std::isfinite(wetDistance), "Test chart must contain wet terrain");
    const auto [north, south] = std::ranges::minmax_element(baseline.vertices, {}, &Vertex::z);
    constexpr double pixelMetres = 20.0;
    const double west = std::min(static_cast<double>(summit.x), wetX) - 300.0;
    const double northEdge = -static_cast<double>(north->z) + pixelMetres;
    const int columns = static_cast<int>(
        std::ceil((std::max(static_cast<double>(summit.x), wetX) + 300.0 - west) / pixelMetres));
    const int rows = static_cast<int>(
        std::ceil((static_cast<double>(south->z) + northEdge + pixelMetres) / pixelMetres));
    const Strip strip{west, west + columns * pixelMetres};
    auto* driver = GetGDALDriverManager()->GetDriverByName("GTiff");
    require(driver != nullptr, "GeoTIFF driver not available");
    const Dataset dataset(driver->Create(file.c_str(), columns, rows, 1, GDT_Float32, nullptr), &GDALClose);
    double transform[]{west, pixelMetres, 0.0, northEdge, 0.0, -pixelMetres};
    require(dataset && dataset->SetSpatialRef(&srs) == CE_None &&
                dataset->SetGeoTransform(transform) == CE_None &&
                dataset->GetRasterBand(1)->Fill(123.0) == CE_None,
            "Cannot generate georeferenced DEM test strip");
    return strip;
}

bool sameVertex(const Vertex& a, const Vertex& b) {
    return std::tie(a.x, a.y, a.z, a.nx, a.ny, a.nz, a.material) ==
        std::tie(b.x, b.y, b.z, b.nx, b.ny, b.nz, b.material);
}

void verifyOtherSurfaces(const Mesh& original, const Mesh& augmented) {
    const auto nextNonLand = [](const Mesh& mesh, std::size_t index) {
        while (index < mesh.indices.size() && mesh.vertices.at(mesh.indices.at(index)).material == land) {
            index += 3;
        }
        return index;
    };
    auto a = nextNonLand(original, 0);
    auto b = nextNonLand(augmented, 0);
    while (a < original.indices.size() && b < augmented.indices.size()) {
        for (std::size_t i = 0; i < 3; ++i) {
            require(sameVertex(original.vertices.at(original.indices.at(a + i)),
                               augmented.vertices.at(augmented.indices.at(b + i))),
                    "A land DEM changed a seabed triangle or charted feature");
        }
        a = nextNonLand(original, a + 3);
        b = nextNonLand(augmented, b + 3);
    }
    require(a == original.indices.size() && b == augmented.indices.size(),
            "Adding a land DEM changed the number of seabed or feature triangles");
}

using Location = std::array<float, 3>;

std::vector<Location> fallbackLand(const Mesh& mesh, const Strip& strip) {
    std::vector<Location> points;
    for (const auto& v : mesh.vertices) {
        if (v.material == land && (v.x < strip.west - 24.0 || v.x > strip.east + 24.0)) {
            points.push_back({v.x, v.y, v.z});
        }
    }
    std::ranges::sort(points);
    return points;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        require(argc == 2, "Usage: harbor-dem-terrain-test <NOAA US5NYCLG.000>");
        GDALAllRegister();
        const auto baseline = harbor::buildTerrain(argv[1], 12.0);
        const auto summit = std::ranges::max_element(baseline.vertices, {}, [](const Vertex& vertex) {
            return vertex.material == land ? vertex.y : -std::numeric_limits<float>::infinity();
        });
        require(summit != baseline.vertices.end() && summit->y > 300.0f,
                "Test ENC must contain a surveyed land summit");

        const TemporaryDirectory temporary;
        const auto file = temporary.path() / "synthetic-dem.tif";
        const auto strip = writeRaster(file, sceneCrs(argv[1]), baseline, *summit);
        const std::array rasters{harbor::ElevationRaster{file, 2.5}};
        const auto augmented = harbor::buildTerrain(argv[1], 12.0, 0.0, rasters);
        const auto filled = std::ranges::count_if(augmented.vertices, [&](const Vertex& v) {
            return v.material == land && v.x > strip.west + 24.0 && v.x < strip.east - 24.0 &&
                std::abs(v.y - fixtureHeight) < 0.001f;
        });
        require(filled > 100, "A valid DEM did not augment land with its per-source offset");
        require(std::ranges::any_of(augmented.vertices, [&](const Vertex& v) {
            return v.material == land && v.x == summit->x && v.z == summit->z && v.y == summit->y;
        }), "The DEM removed a charted land height");
        const auto fallback = fallbackLand(baseline, strip);
        require(fallback.size() > 100 && fallback == fallbackLand(augmented, strip),
                "Land outside raster coverage did not retain the ENC fallback");
        verifyOtherSurfaces(baseline, augmented);
        std::cout << "DEM filled " << filled << " land vertices using the supplied datum offset"
                  << " and retained ENC anchors, fallback land, bathymetry, and chart features\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
