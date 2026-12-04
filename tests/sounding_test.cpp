#include "terrain.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <gdal_priv.h>
#include <ogrsf_frmts.h>

namespace {

using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;

OGRLayer& requireLayer(GDALDataset& chart, const char* name) {
    auto* layer = chart.GetLayerByName(name);
    if (!layer) {
        throw std::runtime_error(std::string("Test chart is missing the ") + name + " layer");
    }
    return *layer;
}

Transform chartProjection(GDALDataset& chart) {
    // Determine the origin from NOAA's positive-coverage features, rather than
    // from the generated mesh or from a fixed version of the Boston cell.
    auto& coverage = requireLayer(chart, "M_COVR");
    OGREnvelope bounds;
    while (auto feature = Feature(coverage.GetNextFeature(), &OGRFeature::DestroyFeature)) {
        const auto* geometry = feature->GetGeometryRef();
        if (geometry && !geometry->IsEmpty() && feature->GetFieldAsInteger("CATCOV") == 1) {
            OGREnvelope extent;
            geometry->getEnvelope(&extent);
            bounds.Merge(extent);
        }
    }
    if (!bounds.IsInit()) {
        throw std::runtime_error("Test chart does not provide a coverage footprint");
    }

    OGRSpatialReference geodetic;
    OGRSpatialReference local;
    const double latitude = std::midpoint(bounds.MinY, bounds.MaxY);
    const double longitude = std::midpoint(bounds.MinX, bounds.MaxX);
    if (geodetic.importFromEPSG(4326) != OGRERR_NONE ||
        local.importFromEPSG(4326) != OGRERR_NONE ||
        local.SetAE(latitude, longitude, 0.0, 0.0) != OGRERR_NONE) {
        throw std::runtime_error("Cannot construct the test chart projection");
    }
    geodetic.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    local.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    Transform projection(OGRCreateCoordinateTransformation(&geodetic, &local),
                         &OCTDestroyCoordinateTransformation);
    if (!projection) {
        throw std::runtime_error("Cannot project the test chart soundings");
    }
    return projection;
}

struct Sounding {
    double x, z, depth;
    bool outsideAreaRange;
};

std::vector<Sounding> readChartSoundings(const char* path) {
    GDALAllRegister();
    const char* drivers[] = {"S57", nullptr};
    const char* options[] = {"UPDATES=APPLY", "SPLIT_MULTIPOINT=OFF", nullptr};
    Dataset chart(static_cast<GDALDataset*>(GDALOpenEx(path, GDAL_OF_VECTOR, drivers, options, nullptr)),
                  &GDALClose);
    if (!chart) {
        throw std::runtime_error("Cannot open the test chart");
    }
    const auto projection = chartProjection(*chart);
    auto& layer = requireLayer(*chart, "SOUNDG");
    std::vector<Sounding> points;
    const auto readPoint = [&](const OGRPoint& point, bool outsideAreaRange) {
        if (point.IsEmpty() || !point.Is3D()) {
            return;
        }
        double east = point.getX();
        double north = point.getY();
        const double depth = point.getZ();
        if (!projection->Transform(1, &east, &north)) {
            throw std::runtime_error("A test sounding could not be projected");
        }
        if (std::isfinite(east) && std::isfinite(north) && std::isfinite(depth)) {
            points.push_back({east, -north, depth, outsideAreaRange});
        }
    };
    while (auto feature = Feature(layer.GetNextFeature(), &OGRFeature::DestroyFeature)) {
        const auto exposition = feature->GetFieldAsInteger("EXPSOU");
        const bool outsideAreaRange = exposition == 2 || exposition == 3;
        if (const auto* geometry = feature->GetGeometryRef()) {
            if (wkbFlatten(geometry->getGeometryType()) == wkbMultiPoint) {
                for (const auto* point : *geometry->toMultiPoint()) {
                    readPoint(*point, outsideAreaRange);
                }
            } else if (wkbFlatten(geometry->getGeometryType()) == wkbPoint) {
                readPoint(*geometry->toPoint(), outsideAreaRange);
            }
        }
    }
    std::ranges::sort(points, {}, [](const Sounding& sample) {
        return std::tuple(sample.x, sample.z, sample.depth, !sample.outsideAreaRange);
    });
    // Count coincident soundings once and require the shallowest value.
    const auto duplicates = std::ranges::unique(points, [](const Sounding& a, const Sounding& b) {
        return a.x == b.x && a.z == b.z;
    });
    points.erase(duplicates.begin(), duplicates.end());
    return points;
}

std::vector<const harbor::Vertex*> indexedWaterVertices(const harbor::Mesh& mesh) {
    if (mesh.indices.empty() || mesh.indices.size() % 3 != 0) {
        throw std::runtime_error("The terrain index buffer does not describe whole triangles");
    }
    std::vector<bool> referenced(mesh.vertices.size());
    for (std::size_t i = 0; i < mesh.indices.size(); i += 3) {
        const auto a = mesh.indices[i];
        const auto b = mesh.indices[i + 1];
        const auto c = mesh.indices[i + 2];
        for (const auto index : {a, b, c}) {
            if (index >= mesh.vertices.size()) {
                throw std::runtime_error("A terrain triangle references a nonexistent vertex");
            }
            referenced[index] = true;
        }
        const auto& p = mesh.vertices[a];
        const auto& q = mesh.vertices[b];
        const auto& r = mesh.vertices[c];
        if (p.material != q.material || p.material != r.material) {
            throw std::runtime_error("The mesh contains a mixed-material triangle");
        }
        if (!harbor::isTerrainMaterial(p.material)) {
            continue;
        }
        const double area = (static_cast<double>(q.z) - p.z) * (static_cast<double>(r.x) - p.x) -
                            (static_cast<double>(q.x) - p.x) * (static_cast<double>(r.z) - p.z);
        if (!(area > 0.0)) {
            throw std::runtime_error("The terrain contains a degenerate or inverted triangle");
        }
    }
    std::vector<const harbor::Vertex*> water;
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto& vertex = mesh.vertices[i];
        if (referenced[i] && vertex.material == harbor::materialCode(harbor::VertexMaterial::water)) {
            water.push_back(&vertex);
        }
    }
    std::ranges::sort(water, {}, &harbor::Vertex::x);
    return water;
}

bool hasAnchor(const std::vector<const harbor::Vertex*>& water, const Sounding& sounding) {
    constexpr double positionTolerance = 0.025;
    constexpr double depthTolerance = 0.005;
    auto candidate = std::ranges::lower_bound(water, sounding.x - positionTolerance, {}, &harbor::Vertex::x);
    while (candidate != water.end() && (*candidate)->x < sounding.x + positionTolerance) {
        const auto& vertex = **candidate;
        if (std::hypot(vertex.x - sounding.x, vertex.z - sounding.z) < positionTolerance &&
            std::abs(vertex.y + sounding.depth) < depthTolerance) {
            return true;
        }
        ++candidate;
    }
    return false;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc != 2) {
            throw std::runtime_error("Usage: harbor-sounding-test <NOAA US5BOSCD.000>");
        }
        const auto soundings = readChartSoundings(argv[1]);
        const auto mesh = harbor::buildTerrain(argv[1], 12.0);
        const auto water = indexedWaterVertices(mesh);
        std::size_t count = 0;
        std::size_t outOfRange = 0;
        std::size_t outOfRangeAnchored = 0;
        for (const auto& sounding : soundings) {
            const bool anchored = hasAnchor(water, sounding);
            count += anchored;
            outOfRange += sounding.outsideAreaRange;
            outOfRangeAnchored += sounding.outsideAreaRange && anchored;
        }
        std::cout << "Preserved " << count << " / " << soundings.size()
                  << " distinct chart soundings as drawn terrain vertices, including "
                  << outOfRangeAnchored << " / " << outOfRange << " outside charted depth bands\n";
        // Soundings near coverage or land boundaries may fall outside the
        // rendered water. A regular interpolated grid alone matches very few.
        if (soundings.size() < 100 || count * 100 < soundings.size() * 98) {
            throw std::runtime_error("Expected to preserve at least 98% of the Boston demo soundings");
        }
        if (outOfRangeAnchored != outOfRange) {
            throw std::runtime_error("A chart sounding outside its surrounding depth band lost its exact depth");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
