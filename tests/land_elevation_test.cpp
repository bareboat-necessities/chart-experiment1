#include "terrain.hpp"
#include "enc_land_sources.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include <gdal_priv.h>
#include <ogrsf_frmts.h>

namespace {

static_assert(harbor::isNaturalLandElevation("LNDELV"));
static_assert(harbor::isNaturalLandElevation("COALNE"));
static_assert(harbor::isNaturalLandElevation("VEGATN"));
static_assert(harbor::isNaturalLandElevation("SLOTOP", 6.0));
static_assert(!harbor::isNaturalLandElevation("SLOTOP", 1.0));
static_assert(!harbor::isNaturalLandElevation("SLOTOP", 2.0));
static_assert(!harbor::isNaturalLandElevation("SLOTOP"));
static_assert(!harbor::isNaturalLandElevation("BUISGL"));
static_assert(!harbor::isNaturalLandElevation("LNDMRK"));
static_assert(!harbor::isNaturalLandElevation("SLCONS"));
static_assert(!harbor::isNaturalLandElevation("CTRPNT"));

using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;

constexpr double elevationOffsetMeters = 1.0;

struct Spot {
    double east;
    double south;
    double elevation;
};

OGRLayer& layer(GDALDataset& chart, const char* name) {
    auto* result = chart.GetLayerByName(name);
    if (!result) {
        throw std::runtime_error(std::string("Missing ENC layer ") + name);
    }
    return *result;
}

Transform chartProjection(GDALDataset& chart) {
    OGREnvelope bounds;
    auto& coverage = layer(chart, "M_COVR");
    while (auto feature = Feature(coverage.GetNextFeature(), &OGRFeature::DestroyFeature)) {
        const auto* geometry = feature->GetGeometryRef();
        if (geometry && !geometry->IsEmpty() && feature->GetFieldAsInteger("CATCOV") == 1) {
            OGREnvelope extent;
            geometry->getEnvelope(&extent);
            bounds.Merge(extent);
        }
    }
    OGRSpatialReference source;
    OGRSpatialReference local;
    if (!bounds.IsInit() || source.importFromEPSG(4326) != OGRERR_NONE ||
        local.importFromEPSG(4326) != OGRERR_NONE ||
        local.SetAE(std::midpoint(bounds.MinY, bounds.MaxY), std::midpoint(bounds.MinX, bounds.MaxX),
                    0.0, 0.0) != OGRERR_NONE) {
        throw std::runtime_error("Cannot determine the local chart projection");
    }
    source.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    local.SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
    Transform result(OGRCreateCoordinateTransformation(&source, &local), &OCTDestroyCoordinateTransformation);
    if (!result) {
        throw std::runtime_error("Cannot project chart spot heights");
    }
    return result;
}

std::vector<Spot> readSpots(const char* path) {
    GDALAllRegister();
    const char* drivers[] = {"S57", nullptr};
    const char* options[] = {"UPDATES=APPLY", "PRESERVE_EMPTY_NUMBERS=OFF", nullptr};
    Dataset chart(static_cast<GDALDataset*>(GDALOpenEx(path, GDAL_OF_VECTOR, drivers, options, nullptr)),
                  &GDALClose);
    if (!chart) {
        throw std::runtime_error("Cannot open the test ENC");
    }
    const auto projection = chartProjection(*chart);
    auto& observations = layer(*chart, "LNDELV");
    std::vector<Spot> spots;
    const int field = observations.GetLayerDefn()->GetFieldIndex("ELEVAT");
    if (field < 0) {
        throw std::runtime_error("The test ENC lacks ELEVAT data");
    }
    while (auto feature = Feature(observations.GetNextFeature(), &OGRFeature::DestroyFeature)) {
        const auto* geometry = feature->GetGeometryRef();
        if (!geometry || geometry->IsEmpty() || wkbFlatten(geometry->getGeometryType()) != wkbPoint ||
            !feature->IsFieldSetAndNotNull(field)) {
            continue;
        }
        const auto& point = *geometry->toPoint();
        double east = point.getX();
        double north = point.getY();
        if (!projection->Transform(1, &east, &north)) {
            throw std::runtime_error("Cannot project a surveyed spot height");
        }
        spots.push_back({east, -north, feature->GetFieldAsDouble(field)});
    }
    return spots;
}

std::vector<const harbor::Vertex*> indexedLand(const harbor::Mesh& mesh) {
    std::vector<bool> indexed(mesh.vertices.size());
    for (const auto index : mesh.indices) {
        if (index >= indexed.size()) {
            throw std::runtime_error("The mesh has an invalid vertex index");
        }
        indexed[index] = true;
    }
    std::vector<const harbor::Vertex*> land;
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        const auto& vertex = mesh.vertices[i];
        if (indexed[i] && vertex.material == harbor::materialCode(harbor::VertexMaterial::land)) {
            land.push_back(&vertex);
        }
    }
    return land;
}

double horizontalDistance(const harbor::Vertex& vertex, const Spot& spot) {
    return std::hypot(vertex.x - spot.east, vertex.z - spot.south);
}

bool hasAnchor(const std::vector<const harbor::Vertex*>& land, const Spot& spot) {
    return std::ranges::any_of(land, [&](const auto* vertex) {
        return horizontalDistance(*vertex, spot) < 0.025 &&
            std::abs(vertex->y - spot.elevation - elevationOffsetMeters) < 0.005;
    });
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc != 2) {
            throw std::runtime_error("Usage: harbor-land-elevation-test <NOAA US5ME2GM.000>");
        }
        const auto spots = readSpots(argv[1]);
        const auto summit = std::ranges::max_element(spots, {}, &Spot::elevation);
        if (summit == spots.end() || summit->elevation < 100.0) {
            throw std::runtime_error("The test ENC should contain a charted summit above 100 m");
        }
        const auto mesh = harbor::buildTerrain(argv[1], 12.0, elevationOffsetMeters);
        const auto land = indexedLand(mesh);
        const auto matched = std::ranges::count_if(spots, [&](const Spot& spot) { return hasAnchor(land, spot); });
        std::cout << "Matched " << matched << " / " << spots.size() << " charted spot heights on land mesh vertices\n";
        if (!hasAnchor(land, *summit)) {
            throw std::runtime_error("The charted summit lost its position or elevation with the datum offset");
        }
        const auto slope = std::ranges::count_if(land, [&](const auto* vertex) {
            const double distance = horizontalDistance(*vertex, *summit);
            return distance > 0.025 && distance < 120.0 && vertex->y > elevationOffsetMeters + 20.0 &&
                vertex->y < summit->elevation + elevationOffsetMeters - 0.01;
        });
        if (slope < 10) {
            throw std::runtime_error("The land mesh is missing interpolated relief around the charted summit");
        }
        std::cout << "Preserved " << summit->elevation << " m summit with a " << elevationOffsetMeters
                  << " m datum offset and " << slope << " nearby elevated terrain vertices\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
