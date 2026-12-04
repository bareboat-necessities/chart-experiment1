#include "enc_features.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gdal_priv.h>
#include <ogrsf_frmts.h>

namespace {

using Dataset = std::unique_ptr<GDALDataset, decltype(&GDALClose)>;
using Feature = std::unique_ptr<OGRFeature, decltype(&OGRFeature::DestroyFeature)>;
using Transform = std::unique_ptr<OGRCoordinateTransformation, decltype(&OCTDestroyCoordinateTransformation)>;
using NumericFields = std::initializer_list<std::pair<const char*, double>>;

void require(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

OGRLayer& createLayer(GDALDataset& dataset, OGRSpatialReference& srs, const char* name,
                      OGRwkbGeometryType type,
                      std::initializer_list<std::pair<const char*, OGRFieldType>> fields) {
    auto* layer = dataset.CreateLayer(name, &srs, type);
    require(layer != nullptr, "Cannot create fixture layer");
    for (const auto& [fieldName, fieldType] : fields) {
        OGRFieldDefn field(fieldName, fieldType);
        require(layer->CreateField(&field) == OGRERR_NONE, "Cannot create fixture field");
    }
    return *layer;
}

void addFeature(OGRLayer& layer, const OGRGeometry* geometry, NumericFields fields,
                const char* quality = nullptr) {
    Feature feature(OGRFeature::CreateFeature(layer.GetLayerDefn()), &OGRFeature::DestroyFeature);
    if (geometry) {
        require(feature->SetGeometry(geometry) == OGRERR_NONE, "Cannot set fixture geometry");
    }
    for (const auto& [name, value] : fields) {
        feature->SetField(name, value);
    }
    if (quality) {
        const char* const codes[]{quality, nullptr};
        feature->SetField("QUASOU", codes);
    }
    require(layer.CreateFeature(feature.get()) == OGRERR_NONE, "Cannot write fixture feature");
}

void addPoint(OGRLayer& layer, double x, double north, NumericFields fields,
              const char* quality = nullptr) {
    const OGRPoint point(x, north);
    addFeature(layer, &point, fields, quality);
}

void populate(GDALDataset& dataset, OGRSpatialReference& srs) {
    auto& dsid = createLayer(dataset, srs, "DSID", wkbNone,
                            {{"DSPM_VDAT", OFTInteger}, {"DSPM_SDAT", OFTInteger}});
    addFeature(dsid, nullptr, {{"DSPM_VDAT", 16.0}, {"DSPM_SDAT", 12.0}});

    auto& regional = createLayer(dataset, srs, "M_VDAT", wkbPolygon, {{"VERDAT", OFTInteger}});
    OGRLinearRing ring;
    ring.addPoint(1740.0, 100.0);
    ring.addPoint(1760.0, 100.0);
    ring.addPoint(1760.0, 120.0);
    ring.addPoint(1740.0, 120.0);
    ring.closeRings();
    OGRPolygon polygon;
    require(polygon.addRing(&ring) == OGRERR_NONE, "Cannot build fixture polygon");
    addFeature(regional, &polygon, {{"VERDAT", 3.0}});

    auto& wrecks = createLayer(dataset, srs, "WRECKS", wkbPoint,
                              {{"VALSOU", OFTReal}, {"QUASOU", OFTStringList}});
    addPoint(wrecks, 1000.0, 200.0, {{"VALSOU", 5.75}});
    addPoint(wrecks, 1100.0, 200.0, {{"VALSOU", -2.25}});
    addPoint(wrecks, 1200.0, 200.0, {{"VALSOU", 30.0}}, "2");
    addPoint(wrecks, 1300.0, 200.0, {{"VALSOU", 31.0}}, "5");

    auto& structures = createLayer(dataset, srs, "LNDMRK", wkbPoint,
                                    {{"ELEVAT", OFTReal}, {"VERLEN", OFTReal}, {"HEIGHT", OFTReal},
                                     {"VERDAT", OFTInteger}});
    addPoint(structures, 1500.0, 110.0, {{"ELEVAT", 3.0}, {"VERLEN", 100.0}, {"HEIGHT", 12.75}});
    addPoint(structures, 1600.0, 110.0, {{"ELEVAT", 5.0}, {"VERLEN", 7.0}});
    addPoint(structures, 1700.0, 110.0, {{"VERLEN", 14.0}});
    addPoint(structures, 1750.0, 110.0, {{"HEIGHT", 8.0}}); // M_VDAT explicitly differs.
    addPoint(structures, 1800.0, 110.0, {{"HEIGHT", 9.0}, {"VERDAT", 3.0}});

    auto& spot = createLayer(dataset, srs, "LNDELV", wkbUnknown, {{"ELEVAT", OFTReal}});
    addPoint(spot, 1600.0, 450.0, {{"ELEVAT", 0.6}});
    OGRLineString line;
    line.addPoint(2000.0, 500.0);
    line.addPoint(2400.0, 500.0);
    addFeature(spot, &line, {{"ELEVAT", 2.0}});

    auto& bridges = createLayer(dataset, srs, "BRIDGE", wkbLineString,
                              {{"VERCLR", OFTReal}, {"VERCCL", OFTReal}, {"VERCOP", OFTReal},
                               {"VERCSA", OFTReal}, {"VERDAT", OFTInteger}});
    addFeature(bridges, &line, {{"VERCLR", 20.0}, {"VERCCL", 15.0}, {"VERCOP", 44.0},
                               {"VERCSA", 20.0}, {"VERDAT", 12.0}});

    auto& tunnels = createLayer(dataset, srs, "TUNNEL", wkbLineString, {{"VERCLR", OFTReal}});
    addFeature(tunnels, &line, {{"VERCLR", 12.0}});

    auto& berth = createLayer(dataset, srs, "BERTHS", wkbPoint, {{"DRVAL1", OFTReal}});
    addPoint(berth, 1950.0, 430.0, {{"DRVAL1", 6.0}});

    auto& areas = createLayer(dataset, srs, "DEPARE", wkbPolygon, {{"DRVAL1", OFTReal}});
    addFeature(areas, &polygon, {{"DRVAL1", 12.0}});
}

struct Marker {
    float x, y, z, material;
};

std::vector<Marker> markerCenters(const harbor::Mesh& mesh) {
    constexpr std::size_t verticesPerMarker = 6;
    constexpr std::size_t indicesPerMarker = 24;
    const auto count = mesh.vertices.size() / verticesPerMarker;
    require(count * verticesPerMarker == mesh.vertices.size() &&
                count * indicesPerMarker == mesh.indices.size(), "Unexpected marker mesh topology");

    std::vector<Marker> markers;
    for (std::size_t index = 0; index < count; ++index) {
        const auto first = index * verticesPerMarker;
        const auto& top = mesh.vertices[first];
        const auto& bottom = mesh.vertices[first + 5];
        markers.push_back({top.x, (top.y + bottom.y) * 0.5F, top.z, top.material});
        for (std::size_t i = index * indicesPerMarker; i < (index + 1) * indicesPerMarker; ++i) {
            require(mesh.indices[i] >= first && mesh.indices[i] < first + verticesPerMarker,
                    "An ENC marker index refers to a different symbol");
            require(mesh.vertices[mesh.indices[i]].material == top.material,
                    "An ENC marker uses multiple materials");
        }
    }
    return markers;
}

void expectMarker(const std::vector<Marker>& markers, float x, float y, float z,
                  harbor::VertexMaterial material, const char* message) {
    require(std::ranges::any_of(markers, [&](const Marker& marker) {
        constexpr float tolerance = 0.001F;
        return marker.material == harbor::materialCode(material) &&
            std::abs(marker.x - x) < tolerance && std::abs(marker.y - y) < tolerance &&
            std::abs(marker.z - z) < tolerance;
    }), message);
}

} // namespace

int main() {
    try {
        GDALAllRegister();
        auto* driver = GetGDALDriverManager()->GetDriverByName("Memory");
        require(driver != nullptr, "GDAL Memory driver unavailable");
        const Dataset fixture(driver->Create("", 0, 0, 0, GDT_Unknown, nullptr), &GDALClose);
        require(fixture != nullptr, "Cannot create ENC fixture");

        OGRSpatialReference srs;
        require(srs.importFromEPSG(3857) == OGRERR_NONE, "Cannot set projected fixture coordinates");
        populate(*fixture, srs);
        const Transform identity(OGRCreateCoordinateTransformation(&srs, &srs),
                                 &OCTDestroyCoordinateTransformation);
        require(identity != nullptr, "Cannot create test transformation");

        harbor::Mesh mesh;
        harbor::appendChartFeatures(*fixture, *identity, mesh, 12.0, 1.5);
        const auto markers = markerCenters(mesh);
        require(markers.size() == 11, "Unexpected number of distinct ENC feature markers");

        using harbor::VertexMaterial;
        expectMarker(markers, 1000.0F, -5.75F, -200.0F, VertexMaterial::depthFeature,
                     "VALSOU must be negative elevation and independent of land offset");
        expectMarker(markers, 1100.0F, 2.25F, -200.0F, VertexMaterial::depthFeature,
                     "Negative VALSOU must place a drying object above datum");
        expectMarker(markers, 1950.0F, -6.0F, -430.0F, VertexMaterial::depthFeature,
                     "Charted berth minimum depth should remain a feature marker");
        expectMarker(markers, 1500.0F, 14.25F, -110.0F, VertexMaterial::elevationFeature,
                     "HEIGHT is already absolute and takes priority over VERLEN");
        expectMarker(markers, 1600.0F, 13.5F, -110.0F, VertexMaterial::elevationFeature,
                     "VERLEN needs a charted ELEVAT base");
        expectMarker(markers, 1750.0F, 8.0F, -110.0F, VertexMaterial::elevationFeature,
                     "M_VDAT must prevent applying the cell's default height offset");
        expectMarker(markers, 1800.0F, 9.0F, -110.0F, VertexMaterial::elevationFeature,
                     "Explicit VERDAT must prevent applying the cell's default height offset");
        expectMarker(markers, 1600.0F, 2.1F, -450.0F, VertexMaterial::elevationFeature,
                     "Land spot elevation should be shown even without a land mesh");
        for (const auto clearance : {15.0F, 20.0F, 44.0F}) {
            expectMarker(markers, 2200.0F, clearance, -500.0F, VertexMaterial::clearanceFeature,
                         "Bridge clearances belong at the line midpoint and in their declared datum");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
